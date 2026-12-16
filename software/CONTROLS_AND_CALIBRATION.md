# Function Generator firmware: OLED, amplitude, DC offset

This implementation targets the Pico 2 and PCB v1.1 pin map in firmware_instructions/firmware-guide.md. The latest CMake target compiles software/main.c.

## Controls
- Power-up: SINE at 1,000 Hz, **output OFF**, requested 0.0 Vpp, requested 0.0 V offset.
- WAVE1 (GP14): one press previews the next waveform after a 400 ms click window; two quick presses confirm the preview. This changes the actual DDS waveform during preview.
- ON/OFF1 (GP15): toggles output; OFF sets amplitude digital-pot channel 0 to zero, offset channel 1 to nominal zero, and asserts AD9833 RESET.
- Rotate encoder (GP10/11): adjust whichever setting is marked with > on OLED.
- Short-press encoder push (GP12): cycle FREQ -> AMP -> OFFSET.
- Hold encoder push at least 700 ms while editing FREQ: cycle frequency step 1/10/100/1000/10000 Hz.
- RESET1: Pico RUN hardware reset; no software handling.

## Interfaces
- SSD1306 128x64 OLED: GP4 SDA, GP5 SCL, I2C0 400 kHz, address 0x3C (some modules use 0x3D).
- AD9833: SPI0, mode 2, GP18 SCK/GP19 MOSI, GP17 FSYNC.
- MCP42010: SPI0, mode 0, same SCK/MOSI, GP16 chip select. Channel 0 is amplitude; channel 1 is DC offset.
- Firmware changes SPI modes before each chip's transmission.

## Adjustment ranges
- Frequency: 10 Hz to 100 kHz.
- Amplitude: 0.1 Vpp increments, with requested bound 0 to 10 Vpp (subject to offset).
- Offset: 0.1 V increments, with requested bound -5 V to +5 V (subject to amplitude).
- Requested settings are clamped to |offset| + Vpp/2 <= 5 V.

## WARNING: Calibration required
All Vpp and offset labels are calculated from **nominal estimates**, not ADC feedback. They do not guarantee that the BNC output meets the limits. The board must be checked with a scope/DMM before external equipment is connected. Start with no BNC load, output OFF.

Initial estimates in the code are sourced from firmware-guide.md:
- Sine and triangle raw DDS output ~0.6 Vpp; square ~3.3 Vpp.
- Analog gain ~19.5; square amplitude pot code capped at 40.
- Analog offset approx 5.45 - 3.19*Vpot1; nominal zero-offset pot code 133.

Test +3.3V, +12V and -12V; DDS_OUT; POT_OUT; STAGE1_OUT; POT_OFFSET; then BNC. Calibrate actual zero-offset code, gain per waveform, and response across 10 Hz-100 kHz. OFF is **not** a hardware safety disconnect and may still leave residual offset.

## Flash
With local changes safely committed/stashed and Git rebases resolved:
1. Pull newest main into your local clone.
2. From software/, build using the Pico SDK and CMake (e.g. your VS Code Pico Build command).
3. Load the newly generated build/function_generator.uf2 in BOOTSEL mode.
4. Verify buttons, encoder, OLED and waveform with an oscilloscope.

The source was updated on GitHub but has not been physically flashed, tested or calibrated through this chat.
