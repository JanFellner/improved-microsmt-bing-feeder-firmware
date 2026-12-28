# Improved MicroSMT Bing feeder firmware

Improved firmware for the MicroSMT **Bing feeder** (STM32F103C8T6) used with the MicroSMT PnP V3.
Based on the original MicroSMT V3.5 sources (`bing feeder V3-8mm-1102` and `bing feeder V3-12-16-24mm-1102`) from [microsmt/Bing-feeder](https://github.com/microsmt/Bing-feeder).

Current version: **1.2**

## Download

Prebuilt `.hex` files for both variants are attached to the [releases](../../releases):

- `Feeder_8mm_v1.2.hex` – 8 mm feeder
- `Feeder_12_16_24mm_v1.2.hex` – 12/16/24 mm feeder

Flash with ST-Link.

## Building

Source: `src/bing_feeder_V3-1102.c` (one file for both variants). Plain CMSIS register access, no ST Standard Peripheral Library needed.

### Keil MDK

Open `keil/bing_feeder.uvprojx` (requires packs `Keil::STM32F1xx_DFP` and `ARM::CMSIS`, CMSIS 5 or 6). Select target *Feeder 8mm* or *Feeder 12-16-24mm*, build with F7 (or *Project → Batch Build* for both). Output: `keil/Objects/*.hex`.

### Version number

`FW_VERSION_MAJOR` / `FW_VERSION_MINOR` in the source define the version blinked at power-up. Set them to the new version before building the release `.hex` files.

### Other toolchains

Set exactly one variant as compiler preprocessor define:

| Define | Feeder | PA3 count range |
|---|---|---|
| `FEEDER_8MM` | 8 mm | 1..2 |
| `FEEDER_12_16_24MM` | 12/16/24 mm | 1..6 |

Also define `STM32F10X_MD`. The build stops with `#error` if none or both feeder defines are set.

## Main changes vs. original

- Chinese comments translated to English, MicroSMT motor naming (sprocket / worm)
- Worm motor runs together with the sprocket motor for `WORM_RUN_FACTOR_PCT` % of the measured sprocket run time (default 200 %, capped by `WORM_MAX_RUN_TIME`)
- Identical button handling, LED feedback and Flash storage on both variants
- Fixes: counting off-by-one and out-of-range Flash address (`0x08010100`) in the 12/16/24 mm firmware
- Sprocket motor stall protection: if no sprocket sensor (PA3) pulse arrives within `SPROCKET_PULSE_TIMEOUT` (2 s), both motors are braked and the feeder is locked (LED blinks permanently, all triggers ignored) until power cycle
- Firmware version shown by the LED at power-up: long blinks = major, short blinks = minor (1.2 = 1 × long, 2 × short). The step count is shown only when it is changed (long press)
- Tape is tensioned (5 s worm motor pulse) while the LED blinks at power-up
- Fix: a start trigger during the power-up sequence can no longer block the feeder, triggers are accepted only after the version has been shown
- No ST Standard Peripheral Library anymore: plain CMSIS register access, builds with CMSIS 5 and 6

Details: [CHANGES.md](CHANGES.md)

## License

MIT, see [LICENSE](LICENSE). Original firmware © 2025 microsmt (MIT).
