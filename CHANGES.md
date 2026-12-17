# Changelog

## Unreleased

### Sprocket motor stall protection

- Previously the sprocket motor (and the worm motor with it) ran without any time limit until the configured number of PA3 sprocket sensor pulses arrived. A jammed tape or a faulty sensor could therefore keep the motor running in stall indefinitely.
- New: the time since start / since the last counted PA3 pulse is monitored. If no pulse arrives within `SPROCKET_PULSE_TIMEOUT` (default 2000 ms), both motors are braked and the feeder goes into the BLOCKED state.
- BLOCKED: LED blinks permanently (`BLOCKED_BLINK_TIME` 250 ms on / off), PA5 triggers, short press and long press are ignored. Only a power cycle clears it.
- Build fails with `#error` if `SPROCKET_PULSE_TIMEOUT` is not larger than `BLANKING_TIME`.
- Motor start is now fully atomic against the stall check.

### No Standard Peripheral Library anymore

- All ST Standard Peripheral Library calls (GPIO, RCC, EXTI, NVIC, Flash) replaced by direct register access via the CMSIS device header `stm32f10x.h`. Same behavior: same pins/modes, rising-edge EXTI on PA3/PA5, EXTI priority above SysTick, Flash page erase + half-word programming at `0x0800FC00`.
- Reason: the SPL `misc.c` in `Keil.STM32F1xx_DFP` 2.4.1 does not compile with CMSIS-Core 6 (`NVIC->IP` was renamed to `IPR`). The firmware now builds with the current CMSIS pack (tested against CMSIS 6.4.0 headers) and still with CMSIS 5.
- Only the RTE components **CMSIS:CORE** and **Device:Startup** are required.

### Keil MDK project

- `keil/bing_feeder.uvprojx` with targets *Feeder 8mm* and *Feeder 12-16-24mm* (defines `FEEDER_8MM` / `FEEDER_12_16_24MM`, `STM32F10X_MD`), output `keil/Objects/Feeder_8mm.hex` / `Feeder_12_16_24mm.hex`.

## 1.0

Changes vs. original MicroSMT V3.5 sources.

Compared to the original files `bing feeder V3-8mm-1102.txt` and `bing feeder V3-12-16-24mm-1102.txt`.

### General

- **Single source file for both feeders** (`bing_feeder_V3-1102.c`). Variant is selected via compiler define `FEEDER_8MM` or `FEEDER_12_16_24MM`. The only difference between variants is `PA3_COUNT_MAX` (2 / 6). Build fails with `#error` if none or both are defined.
- **Comments:** all Chinese comments translated to English, comments unified across the file, incorrect comments fixed (e.g. PA4 debounce is 50 ms, not 300 ms).
- **Naming:** motors renamed according to MicroSMT terminology: `Sprocket_Start/Stop` (PA6/PA7) and `Worm_Run/Brake` (PA8/PA12).

### New feature: worm motor run time follows sprocket motor

- Both motors start together. The sprocket motor run time X is measured (1 ms SysTick counter).
- The worm motor runs for a total of X × `WORM_RUN_FACTOR_PCT` / 100 (default 200 = 2 × X, i.e. it runs on for X after the sprocket motor stops).
- Total worm run time is capped by `WORM_MAX_RUN_TIME` (20 s). With a factor ≤ 100 the worm motor stops together with the sprocket motor.
- A new feed during worm run-on cancels the pending stop and starts a new cycle.
- Shared state between ISRs and main loop is protected by briefly masking interrupts.
- Previously: 8mm worm motor ran exactly as long as the sprocket motor; 12/16/24mm worm motor ran permanently from power-up.

### User interface (now identical on both feeders)

| Action | Function |
|---|---|
| Short press (< 1 s) | Manual feed |
| Long press (3 s) | Step configured count (8mm: 1 ↔ 2, 12/16/24mm: 1 → … → 6 → 1), saved to Flash |
| Button held | LED off; after 3 s (still held) LED blinks the new value n times (400 ms on / 400 ms off) |
| Power-up | LED blinks the stored value, then 5 s worm motor pulse with fast LED flashing (100 ms) |

### Changes specific to the 8mm feeder

- Long press confirmation: LED blinks the value instead of 3 fast flashes; power-up blink timing 500 ms → 400 ms.
- Long press stops the motor only if the sprocket motor is actually running (was `encoderMute == 0`, which only meant "not in blanking period").
- Worm motor is no longer briefly braked before each start.

### Changes specific to the 12/16/24mm feeder (now based on the 8mm code)

- **PA4 button:** polled every 5 ms with 50 ms debounce, instead of an unfiltered EXTI rising edge that stepped the value on every press (bounce could cause multiple steps).
- **New:** short press triggers a manual feed; configuration change requires a long press.
- **New:** LED indication of the configured value (previously none; LED was simply on for 1.5 s at power-up).
- **Flash storage:** moved to `0x0800FC00` (last page of 64 KB) with magic number, range check and default value 1. Previously at `0x08010100` – beyond the official 64 KB of the STM32F103C8T6 – without validation: on a blank chip it read `0xFFFFFFFF` and the sprocket motor never stopped. Flash write now runs in the main loop instead of inside the ISR. **The previously stored value is lost after updating.**
- **Counting bug fixed:** sprocket motor stops on the n-th PA3 pulse in every cycle; the counter is reset at each start. Previously it stopped after n pulses in the first cycle and after n+1 in all following cycles. **Check the configured step count after updating.**
- **PA5 trigger:** start is ignored during the 120 ms blanking period (as on the 8mm feeder); previously every pulse restarted the motor.
- **Worm motor:** no longer runs permanently; 5 s start pulse at power-up, then runs only together with the sprocket motor (see new feature).

### Known limitations

- A start trigger during the 5 s power-up pulse is cut short: the worm motor is braked when the pulse ends.
- Compile-checked only (syntax check against stub headers); not yet tested on hardware.
