// BEE 425 Function Generator - Pico 2 / AD9833 control firmware
// Board pinout follows firmware-guide.md (PCB v1.1).
// This is a first interactive bring-up build; verify signals with an oscilloscope.
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include "pico/stdlib.h"
#include "hardware/spi.h"
#include "hardware/sync.h"

#define DDS_SPI       spi0
#define PIN_DDS_CS    17
#define PIN_SCK       18
#define PIN_MOSI      19
#define PIN_ENC_A     10
#define PIN_ENC_B     11
#define PIN_ENC_PUSH  12
#define PIN_BTN_WAVE  14
#define PIN_BTN_OUT   15

#define DDS_MCLK_HZ   25000000.0
#define MIN_FREQ_HZ   10u
#define MAX_FREQ_HZ   100000u
#define DEBOUNCE_MS   25u
#define WAVE_DOUBLE_CLICK_MS 400u // Maximum gap between presses

#define DDS_B28       0x2000u
#define DDS_RESET     0x0100u
#define DDS_OPBITEN   0x0020u
#define DDS_DIV2      0x0008u
#define DDS_MODE      0x0002u

typedef enum { WAVE_SINE = 0, WAVE_TRIANGLE, WAVE_SQUARE } waveform_t;

typedef struct {
    uint pin;
    bool stable_pressed;
    bool last_raw_pressed;
    uint32_t changed_at_ms;
} button_t;

static volatile int32_t encoder_quarter_steps = 0;
static volatile uint8_t encoder_previous = 0;

// Default selected waveform at boot: sine.
static waveform_t waveform = WAVE_SINE;
static waveform_t confirmed_waveform = WAVE_SINE;
static bool waveform_preview_active = false;
static bool wave_click_pending = false;
static uint32_t wave_first_click_ms = 0;
static uint32_t frequency_hz = 1000u;
static bool output_enabled = true;
static const uint32_t frequency_steps[] = {1u, 10u, 100u, 1000u, 10000u};
static uint step_index = 2u;  // 100 Hz per encoder detent

static const char *waveform_name(waveform_t wave) {
    switch (wave) {
        case WAVE_SINE: return "SINE";
        case WAVE_TRIANGLE: return "TRIANGLE";
        case WAVE_SQUARE: return "SQUARE";
        default: return "UNKNOWN";
    }
}

static void dds_write_word(uint16_t word) {
    uint8_t bytes[2] = {(uint8_t)(word >> 8), (uint8_t)word};
    gpio_put(PIN_DDS_CS, 0);
    sleep_us(1);
    spi_write_blocking(DDS_SPI, bytes, 2);
    sleep_us(1);
    gpio_put(PIN_DDS_CS, 1);
}

static uint16_t waveform_control_bits(waveform_t wave) {
    switch (wave) {
        case WAVE_TRIANGLE: return DDS_MODE;
        case WAVE_SQUARE: return DDS_OPBITEN | DDS_DIV2;
        case WAVE_SINE:
        default: return 0;
    }
}

static void dds_apply_output_state(void) {
    uint16_t control = DDS_B28 | waveform_control_bits(waveform);
    if (!output_enabled) control |= DDS_RESET;
    dds_write_word(control);
}

static void dds_set_frequency(uint32_t hz) {
    if (hz < MIN_FREQ_HZ) hz = MIN_FREQ_HZ;
    if (hz > MAX_FREQ_HZ) hz = MAX_FREQ_HZ;
    frequency_hz = hz;

    // AD9833 has a 28-bit frequency tuning word (assuming 25 MHz MCLK).
    uint32_t tuning = (uint32_t)((double)hz * 268435456.0 / DDS_MCLK_HZ + 0.5);
    dds_write_word(DDS_B28 | DDS_RESET | waveform_control_bits(waveform));
    dds_write_word(0x4000u | (uint16_t)(tuning & 0x3fffu)); // FREQ0 lower 14 bits
    dds_write_word(0x4000u | (uint16_t)((tuning >> 14) & 0x3fffu));
    dds_apply_output_state(); // Preserve OFF state when changing frequency.
}

static void button_init(button_t *button, uint pin) {
    gpio_init(pin);
    gpio_set_dir(pin, GPIO_IN);
    gpio_pull_up(pin);
    button->pin = pin;
    button->last_raw_pressed = (gpio_get(pin) == 0);
    button->stable_pressed = button->last_raw_pressed;
    button->changed_at_ms = to_ms_since_boot(get_absolute_time());
}

// Returns true exactly once per debounced press, not on release.
static bool button_pressed(button_t *button, uint32_t now_ms) {
    bool raw_pressed = (gpio_get(button->pin) == 0);
    if (raw_pressed != button->last_raw_pressed) {
        button->last_raw_pressed = raw_pressed;
        button->changed_at_ms = now_ms;
    }
    if ((uint32_t)(now_ms - button->changed_at_ms) >= DEBOUNCE_MS &&
        raw_pressed != button->stable_pressed) {
        button->stable_pressed = raw_pressed;
        return raw_pressed;
    }
    return false;
}

// KY-040 encoder: both A and B edges, rejecting invalid state transitions.
// One typical encoder detent is four valid quarter-step transitions.
static void encoder_irq(uint gpio, uint32_t events) {
    (void)gpio;
    (void)events;
    static const int8_t table[16] = {
         0, -1,  1,  0,
         1,  0,  0, -1,
        -1,  0,  0,  1,
         0,  1, -1,  0
    };
    uint8_t current = (uint8_t)((gpio_get(PIN_ENC_A) << 1) | gpio_get(PIN_ENC_B));
    uint8_t index = (uint8_t)((encoder_previous << 2) | current);
    encoder_quarter_steps += table[index];
    encoder_previous = current;
}

int main(void) {
    stdio_init_all();

    // Keep chip-select high before switching to output mode.
    gpio_init(PIN_DDS_CS);
    gpio_put(PIN_DDS_CS, 1);
    gpio_set_dir(PIN_DDS_CS, GPIO_OUT);

    spi_init(DDS_SPI, 1000 * 1000);
    gpio_set_function(PIN_SCK, GPIO_FUNC_SPI);
    gpio_set_function(PIN_MOSI, GPIO_FUNC_SPI);
    // AD9833 SPI mode 2: clock idle high; sample on falling edge.
    spi_set_format(DDS_SPI, 8, SPI_CPOL_1, SPI_CPHA_0, SPI_MSB_FIRST);

    button_t wave_button, output_button, encoder_button;
    button_init(&wave_button, PIN_BTN_WAVE);
    button_init(&output_button, PIN_BTN_OUT);
    button_init(&encoder_button, PIN_ENC_PUSH);

    gpio_init(PIN_ENC_A);
    gpio_set_dir(PIN_ENC_A, GPIO_IN);
    gpio_pull_up(PIN_ENC_A);
    gpio_init(PIN_ENC_B);
    gpio_set_dir(PIN_ENC_B, GPIO_IN);
    gpio_pull_up(PIN_ENC_B);
    encoder_previous = (uint8_t)((gpio_get(PIN_ENC_A) << 1) | gpio_get(PIN_ENC_B));
    gpio_set_irq_enabled_with_callback(
        PIN_ENC_A, GPIO_IRQ_EDGE_RISE | GPIO_IRQ_EDGE_FALL, true, &encoder_irq);
    gpio_set_irq_enabled(
        PIN_ENC_B, GPIO_IRQ_EDGE_RISE | GPIO_IRQ_EDGE_FALL, true);

    sleep_ms(20);
    dds_write_word(DDS_B28 | DDS_RESET);
    dds_write_word(0xc000u);  // PHASE0 = 0
    dds_set_frequency(frequency_hz);
    printf("Function generator: %lu Hz %s, output %s\n",
           (unsigned long)frequency_hz, waveform_name(waveform),
           output_enabled ? "ON" : "OFF");

    int32_t pending_quarter_steps = 0;

    while (true) {
        uint32_t now_ms = to_ms_since_boot(get_absolute_time());

        // Single WAVE press: advance the preview (after double-click timeout).
        // Double WAVE press within 400 ms: select current preview.
        // Delay single-press action so confirming does not advance again.
        if (button_pressed(&wave_button, now_ms)) {
            if (wave_click_pending &&
                (uint32_t)(now_ms - wave_first_click_ms) <= WAVE_DOUBLE_CLICK_MS) {
                wave_click_pending = false;
                if (waveform_preview_active) {
                    confirmed_waveform = waveform;
                    waveform_preview_active = false;
                }
                printf("Waveform SELECTED: %s\n", waveform_name(confirmed_waveform));
            } else {
                // Process an earlier expired single-click before starting a new one.
                if (wave_click_pending) {
                    waveform = (waveform_t)((waveform + 1) % 3);
                    waveform_preview_active = true;
                    dds_apply_output_state();
                    printf("Waveform PREVIEW: %s (double press to select)\n",
                           waveform_name(waveform));
                }
                wave_click_pending = true;
                wave_first_click_ms = now_ms;
            }
        }

        if (wave_click_pending &&
            (uint32_t)(now_ms - wave_first_click_ms) > WAVE_DOUBLE_CLICK_MS) {
            wave_click_pending = false;
            waveform = (waveform_t)((waveform + 1) % 3);
            waveform_preview_active = true;
            dds_apply_output_state();
            printf("Waveform PREVIEW: %s (double press to select)\n",
                   waveform_name(waveform));
        }

        if (button_pressed(&output_button, now_ms)) {
            output_enabled = !output_enabled;
            dds_apply_output_state();
            printf("DDS waveform: %s\n", output_enabled ? "ON" : "RESET");
        }

        if (button_pressed(&encoder_button, now_ms)) {
            step_index = (step_index + 1) % 5;
            printf("Frequency step: %lu Hz\n",
                   (unsigned long)frequency_steps[step_index]);
        }

        // Copy and clear interrupt-updated counter atomically.
        uint32_t irq_state = save_and_disable_interrupts();
        int32_t new_steps = encoder_quarter_steps;
        encoder_quarter_steps = 0;
        restore_interrupts(irq_state);
        pending_quarter_steps += new_steps;

        int32_t detents = pending_quarter_steps / 4;
        pending_quarter_steps -= detents * 4;
        if (detents != 0) {
            int64_t target = (int64_t)frequency_hz +
                (int64_t)detents * frequency_steps[step_index];
            if (target < MIN_FREQ_HZ) target = MIN_FREQ_HZ;
            if (target > MAX_FREQ_HZ) target = MAX_FREQ_HZ;
            if ((uint32_t)target != frequency_hz) {
                dds_set_frequency((uint32_t)target);
                printf("Frequency: %lu Hz\n", (unsigned long)frequency_hz);
            }
        }

        sleep_ms(1);
    }
}
