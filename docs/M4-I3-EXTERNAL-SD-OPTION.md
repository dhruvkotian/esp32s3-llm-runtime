# External SD option for the development module

Status: **PROPOSED, NOT WIRED**. The deployment target stays the development
module, MAC `7c:e8:b1:b0:47:a4`. This note checks whether an external SD
interface can be added without conflicting with the pins the module already
needs.

Camera support is not required for M4. Nothing here depends on the S3-CAM or
on its camera.

## 1. What the runtime needs

The runtime uses SDMMC in 1-bit mode, which needs three signals:

| Signal | Role |
|---|---|
| CMD | command and response |
| CLK | clock |
| D0 | data |

The pins and frequency are runtime configuration, not compile-time constants:

- `LlmRuntimeConfig::sdCmd`, default `38`
- `LlmRuntimeConfig::sdClk`, default `39`
- `LlmRuntimeConfig::sdD0`, default `40`
- `LlmRuntimeConfig::sdFreqKhz`, default `40000`
- `LlmRuntimeConfig::mountSd` is optional and defaults to `true`

So an external socket can use any three free GPIOs. The documented 38/39/40
profile is a default, not a requirement.

## 2. Pin budget on an ESP32-S3 dev module

This assumes the confirmed module, **ESP32-S3-WROOM-1-N16R8**: 16 MB quad SPI
flash and 8 MB octal PSRAM. The module fixes which pins are unavailable. The
dev kit header map still has to be confirmed before wiring.

| Pins | Use | Usable for SD |
|---|---|---|
| 26 to 32 | SPI flash | no |
| 33 to 37 | octal PSRAM, used on the N16R8 | no |
| 19, 20 | USB D-, D+ | no if USB is used |
| 43, 44 | UART0 console | no |
| 0, 3, 45, 46 | strapping pins | avoid |
| 39 to 42 | JTAG | only if JTAG is not needed |
| 38 or 48 | RGB LED on some dev kits | avoid, cosmetic conflict |
| 1, 2, 4 to 18, 21 | general GPIO, subject to the header | yes |

A 1-bit interface needs only three of the general GPIOs. Four-bit mode would
need six, and is not required.

The default 38/39/40 profile is workable on many dev kits, but 38 may drive the
RGB LED and 39/40 are JTAG pins. On the N16R8 the clean set is `1`, `2`, `4` to
`18` and `21`. A reasonable choice is CMD 5, CLK 6, D0 7; four-bit mode would
add D1 8, D2 9 and D3 10. Confirm those are broken out on the dev kit before
wiring.

## 3. Electrical notes

- Power the breakout from the module's 3.3 V pin, never 5 V.
- Common ground is mandatory.
- Keep the three signal leads short, under about 10 cm, and away from the
  flash and PSRAM lines.
- The driver enables internal pull-ups, but they are weak. Add 10 kOhm
  pull-ups on CMD and D0 if the breakout does not already have them.
- Add 100 nF decoupling at the socket. Card current peaks can reach a few
  hundred milliamps.
- Start at 20 MHz, then raise to 40 MHz only after a clean init and read.

## 4. Conflicts to avoid

- Never use the flash or PSRAM pins.
- Never drive a strapping pin at boot.
- Do not take the USB pins if USB CDC or the USB-JTAG console is used.
- Do not take UART0 if the console stays on UART0.
- Leave JTAG free if debugging is planned.
- The RGB LED pin is cosmetic but will flicker if used for CMD.

## 5. Test plan

1. Record the exact dev module model and header map. A photo or part number is
   enough. This is already an intake item.
2. Rebuild the probe with the chosen CMD, CLK and D0 values and confirm card
   init, MBR and FAT reads. The probe source is in
   `logs/m4/gate3-readiness/boards/hardware-probe/`.
3. Only then set the same pins in `LlmRuntimeConfig` and mount through the
   runtime.
4. Record the wiring, pin numbers and observed frequency in the board record.

## 6. Confirmed and still to verify

Confirmed: the module is ESP32-S3-WROOM-1-N16R8. That reserves 26 to 37 for the
flash and the octal PSRAM, and leaves `1`, `2`, `4` to `18` and `21` as general
GPIO.

Still to verify before wiring:

- which of those GPIOs the dev kit actually breaks out on headers;
- whether the RGB LED is fitted and on which pin;
- whether JTAG or USB CDC must stay available;
- the card socket's pull-ups and decoupling.

The 38/39/40 profile was validated on the S3-CAM, not on this module. This is a
feasible option, not a validated wiring.
