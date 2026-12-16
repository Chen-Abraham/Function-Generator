// BEE 425 Function Generator - Pico 2 / AD9833 control firmware
// Board pinout follows firmware-guide.md (PCB v1.1).
// This is a first interactive bring-up build; verify signals with an oscilloscope.
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include "pico/stdlib.h"
#include "hardware/spi.h"
#include "hardware/sync.h"
#include "hardware/i2c.h"
#include <math.h>
#include <string.h>

#define DDS_SPI       spi0
#define PIN_DDS_CS    17
#define PIN_SCK       18
#define PIN_MOSI      19
#define PIN_ENC_A     10
#define PIN_ENC_B     11
#define PIN_ENC_PUSH  12
#define PIN_BTN_WAVE  14
#define PIN_BTN_OUT   15
#define PIN_POT_CS    16
#define PIN_OLED_SDA  4
#define PIN_OLED_SCL  5
#define OLED_ADDR     0x3cu  // Change to 0x3d if OLED does not ACK
#define ZERO_OFFSET_CODE 133u // Nominal; calibrate on real PCB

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
typedef enum { EDIT_FREQ, EDIT_AMPLITUDE, EDIT_OFFSET } edit_mode_t;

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
// Conservative power-up: selected SINE, output OFF, amplitude zero.
static bool output_enabled = false;
static float amplitude_vpp = 0.0f, offset_volts = 0.0f;
static edit_mode_t edit_mode = EDIT_FREQ;
static bool oled_present = false, display_dirty = true;
static bool encoder_button_long_handled = false;
static uint32_t encoder_button_down_ms = 0;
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

static void spi_set_dds_mode(void) {
    spi_set_format(DDS_SPI, 8, SPI_CPOL_1, SPI_CPHA_0, SPI_MSB_FIRST);
}
static void spi_set_pot_mode(void) {
    spi_set_format(DDS_SPI, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
}
static void pot_write(uint8_t channel, uint8_t code) {
    uint8_t command[2] = { (uint8_t)(0x11u + channel), code };
    spi_set_pot_mode();
    gpio_put(PIN_POT_CS, 0);
    spi_write_blocking(DDS_SPI, command, 2);
    gpio_put(PIN_POT_CS, 1);
}
static float clamp_float(float x, float lo, float hi) {
    return x < lo ? lo : x > hi ? hi : x;
}
static uint8_t amp_code(float vpp) {
    // Nominal AD9833: sine/triangle ~0.6 Vpp; square ~3.3 Vpp.
    float source = waveform == WAVE_SQUARE ? 3.3f : 0.6f;
    unsigned code = (unsigned)(clamp_float(vpp * 256.0f / (source * 19.5f), 0, 255) + 0.5f);
    // Square wave logic-level swing can saturate the analog chain.
    if (waveform == WAVE_SQUARE && code > 40u) code = 40u;
    return (uint8_t)code;
}
static uint8_t offset_code(float offset) {
    // Estimate from design guide: output offset ~5.45 - 3.19*Vpot1.
    float code = ((5.45f - offset) / 3.19f) * (256.0f / 3.3f);
    return (uint8_t)(clamp_float(code, 0, 255) + 0.5f);
}
static void update_pots(void) {
    // No output feedback exists. Values are estimates until calibrated.
    pot_write(0, output_enabled ? amp_code(amplitude_vpp) : 0u);
    pot_write(1, output_enabled ? offset_code(offset_volts) : ZERO_OFFSET_CODE);
    display_dirty = true;
}
static void dds_apply_output_state(void);
static void update_waveform(void) {
    pot_write(0, 0u); // Avoid overdriving amplifier during waveform change.
    dds_apply_output_state();
    update_pots();
}
static void dds_write_word(uint16_t word) {
    spi_set_dds_mode();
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
    display_dirty = true;
}


/* SSD1306 text-only 128x64 driver. A small built-in 5x7 font avoids
 * third-party code and lets us redraw only on user changes. */
static const uint8_t font_num[10][5] = {
 {0x3e,0x51,0x49,0x45,0x3e},{0,0x42,0x7f,0x40,0},
 {0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4b,0x31},
 {0x18,0x14,0x12,0x7f,0x10},{0x27,0x45,0x45,0x45,0x39},
 {0x3c,0x4a,0x49,0x49,0x30},{1,0x71,9,5,3},
 {0x36,0x49,0x49,0x49,0x36},{6,0x49,0x49,0x29,0x1e}
};
static const uint8_t font_alpha[26][5] = {
 {0x7e,0x11,0x11,0x11,0x7e},{0x7f,0x49,0x49,0x49,0x36},
 {0x3e,0x41,0x41,0x41,0x22},{0x7f,0x41,0x41,0x22,0x1c},
 {0x7f,0x49,0x49,0x49,0x41},{0x7f,9,9,9,1},
 {0x3e,0x41,0x49,0x49,0x7a},{0x7f,8,8,8,0x7f},
 {0,0x41,0x7f,0x41,0},{0x20,0x40,0x41,0x3f,1},
 {0x7f,8,0x14,0x22,0x41},{0x7f,0x40,0x40,0x40,0x40},
 {0x7f,2,0x0c,2,0x7f},{0x7f,4,8,0x10,0x7f},
 {0x3e,0x41,0x41,0x41,0x3e},{0x7f,9,9,9,6},
 {0x3e,0x41,0x51,0x21,0x5e},{0x7f,9,0x19,0x29,0x46},
 {0x46,0x49,0x49,0x49,0x31},{1,1,0x7f,1,1},
 {0x3f,0x40,0x40,0x40,0x3f},{0x1f,0x20,0x40,0x20,0x1f},
 {0x7f,0x20,0x18,0x20,0x7f},{0x63,0x14,8,0x14,0x63},
 {3,4,0x78,4,3},{0x61,0x51,0x49,0x45,0x43}
};
static uint8_t glyph(char c, uint8_t i) {
    if (c >= '0' && c <= '9') return font_num[c - '0'][i];
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    if (c >= 'A' && c <= 'Z') return font_alpha[c - 'A'][i];
    if (c == '.') return i == 2 ? 0x60 : 0;
    if (c == ':') return i == 2 ? 0x36 : 0;
    if (c == '-') return i == 2 ? 8 : 0;
    if (c == '+') return i == 2 ? 0x1c : ((i == 1 || i == 3) ? 8 : 0);
    if (c == '>') return i == 1 ? 0x22 : i == 2 ? 0x14 : i == 3 ? 8 : 0;
    return 0;
}
static uint8_t fb[128 * 8];
static void oled_cmd(uint8_t b) {
    uint8_t packet[2] = {0x00, b};
    i2c_write_blocking(i2c0, OLED_ADDR, packet, 2, false);
}
static bool oled_init(void) {
    i2c_init(i2c0, 400000);
    gpio_set_function(PIN_OLED_SDA, GPIO_FUNC_I2C);
    gpio_set_function(PIN_OLED_SCL, GPIO_FUNC_I2C);
    uint8_t probe[2] = {0x00, 0xae};
    if (i2c_write_blocking(i2c0, OLED_ADDR, probe, 2, false) != 2) return false;
    const uint8_t seq[] = {
      0xd5,0x80,0xa8,0x3f,0xd3,0,0x40,0x8d,0x14,
      0x20,0x02,0xa1,0xc8,0xda,0x12,0x81,0x7f,
      0xd9,0xf1,0xdb,0x40,0xa4,0xa6,0x2e,0xaf
    };
    for (uint i=0; i<sizeof seq; ++i) oled_cmd(seq[i]);
    return true;
}
static void oled_line(uint8_t page, const char *str) {
    if (page >= 8) return;
    uint8_t col=0;
    while (*str && col < 123) {
        for (uint8_t i=0; i<5; ++i) fb[page*128u+col++]=glyph(*str,i);
        fb[page*128u+col++]=0;
        ++str;
    }
}
static void oled_redraw(void) {
    if (!oled_present) return;
    char line[32];
    memset(fb,0,sizeof fb);
    snprintf(line,sizeof line,"%s %s",waveform_name(waveform),
             output_enabled ? "ON" : "OFF");
    oled_line(0,line);
    oled_line(1,waveform_preview_active ? "PREVIEW 2X SELECT" : "SELECTED");
    snprintf(line,sizeof line,"FREQ %lu HZ",(unsigned long)frequency_hz);
    oled_line(2,line);
    snprintf(line,sizeof line,"AMP %.2f VPP",(double)amplitude_vpp);
    oled_line(3,line);
    snprintf(line,sizeof line,"OFFSET %+.2f V",(double)offset_volts);
    oled_line(4,line);
    oled_line(5,edit_mode==EDIT_FREQ ? ">FREQ" :
             edit_mode==EDIT_AMPLITUDE ? ">AMP" : ">OFFSET");
    if(edit_mode==EDIT_FREQ) snprintf(line,sizeof line,"STEP %lu HZ",
                                     (unsigned long)frequency_steps[step_index]);
    else if(edit_mode==EDIT_AMPLITUDE) snprintf(line,sizeof line,"STEP 0.1 VPP");
    else snprintf(line,sizeof line,"STEP 0.1 V");
    oled_line(6,line);
    oled_line(7,"AMP/OFS ESTIMATE");
    uint8_t packet[17]; packet[0]=0x40;
    for(uint8_t page=0;page<8;++page) {
        oled_cmd((uint8_t)(0xb0u+page)); oled_cmd(0); oled_cmd(0x10);
        for(uint8_t col=0;col<128;col+=16) {
            memcpy(packet+1,fb+(uint)page*128u+col,16);
            i2c_write_blocking(i2c0,OLED_ADDR,packet,sizeof packet,false);
        }
    }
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
    gpio_init(PIN_POT_CS);
    gpio_put(PIN_POT_CS, 1);
    gpio_set_dir(PIN_POT_CS, GPIO_OUT);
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

    // Mute amplitude and use nominal zero offset before enabling DDS.
    pot_write(0, 0);
    pot_write(1, ZERO_OFFSET_CODE);
    sleep_ms(20);
    dds_write_word(DDS_B28 | DDS_RESET);
    dds_write_word(0xc000u);  // PHASE0 = 0
    dds_set_frequency(frequency_hz);
    oled_present = oled_init();
    if (!oled_present) printf("OLED did not ACK at 0x%02x\\n", OLED_ADDR);
    printf("Function generator: %lu Hz %s, output %s\n",
           (unsigned long)frequency_hz, waveform_name(waveform),
           output_enabled ? "ON" : "OFF");

    int32_t pending_quarter_steps = 0;
    bool old_encoder_down = false;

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
                display_dirty = true;
            } else {
                // Process an earlier expired single-click before starting a new one.
                if (wave_click_pending) {
                    waveform = (waveform_t)((waveform + 1) % 3);
                    waveform_preview_active = true;
                    update_waveform();
                    display_dirty = true;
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
            update_waveform();
            display_dirty = true;
            printf("Waveform PREVIEW: %s (double press to select)\n",
                   waveform_name(waveform));
        }

        if (button_pressed(&output_button, now_ms)) {
            if (output_enabled) pot_write(0, 0); // mute first
            output_enabled = !output_enabled;
            update_pots();
            dds_apply_output_state();
            display_dirty = true;
            printf("DDS waveform: %s\n", output_enabled ? "ON" : "RESET");
        }

        // Encoder click cycles editable parameter; long hold (>700ms)
        // changes the frequency step when frequency is selected.
        bool encoder_down = encoder_button.stable_pressed;
        // Poll the debouncer even when no new press arrives.
        button_pressed(&encoder_button, now_ms);
        encoder_down = encoder_button.stable_pressed;
        if (encoder_down && !old_encoder_down) {
            encoder_button_down_ms = now_ms;
        } else if (!encoder_down && old_encoder_down) {
            if ((uint32_t)(now_ms - encoder_button_down_ms) >= 700u) {
                if (edit_mode == EDIT_FREQ) step_index = (step_index + 1) % 5;
            } else {
                edit_mode = (edit_mode_t)((edit_mode + 1) % 3);
            }
            display_dirty = true;
            printf("Edit %s, frequency step %lu Hz\\n",
                   edit_mode==EDIT_FREQ ? "FREQ" :
                   edit_mode==EDIT_AMPLITUDE ? "AMP" : "OFFSET",
                   (unsigned long)frequency_steps[step_index]);
        }
        old_encoder_down = encoder_down;

        // Copy and clear interrupt-updated counter atomically.
        uint32_t irq_state = save_and_disable_interrupts();
        int32_t new_steps = encoder_quarter_steps;
        encoder_quarter_steps = 0;
        restore_interrupts(irq_state);
        pending_quarter_steps += new_steps;

        int32_t detents = pending_quarter_steps / 4;
        pending_quarter_steps -= detents * 4;
        if (detents != 0) {
            if (edit_mode == EDIT_FREQ) {
                int64_t target = (int64_t)frequency_hz +
                    (int64_t)detents * frequency_steps[step_index];
                if (target < MIN_FREQ_HZ) target = MIN_FREQ_HZ;
                if (target > MAX_FREQ_HZ) target = MAX_FREQ_HZ;
                if ((uint32_t)target != frequency_hz) dds_set_frequency((uint32_t)target);
            } else if (edit_mode == EDIT_AMPLITUDE) {
                float max_vpp = 2.0f * (5.0f - fabsf(offset_volts));
                amplitude_vpp = clamp_float(amplitude_vpp + 0.1f * detents, 0, max_vpp);
                update_pots();
            } else {
                float max_offset = 5.0f - amplitude_vpp / 2.0f;
                offset_volts = clamp_float(offset_volts + 0.1f * detents, -max_offset, max_offset);
                update_pots();
            }
            display_dirty = true;
        }

        if (display_dirty) {
            oled_redraw();
            display_dirty = false;
        }
        sleep_ms(1);
    }
}
