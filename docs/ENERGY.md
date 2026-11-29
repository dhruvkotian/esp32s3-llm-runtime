# Energy per token

v0.4.0 Stage 6. This document defines how the runtime's energy is measured,
records the timing half of the measurement on the reference board, and states
why the power half is not recorded here.

## Status

The timing capture is committed. The power and energy columns are **not
measured**: this environment has no current-sense instrument on the board.
There is no INA219, no shunt resistor, no USB power meter and no programmable
supply, and the ESP32-S3-DevKitC-1 does not expose supply current to software.
`lsusb` shows only the USB serial bridge. A number derived from a datasheet or
from a host run would not be an energy measurement, so none is reported.

The acceptance criterion allows this: energy per token is recorded, or the
missing instrumentation is stated as the blocker. The harness below is the
part that can be reproduced now. Filling the power columns needs one external
meter and about five minutes.

## Configuration

| Item | Value |
|---|---|
| Board | ESP32-S3, Xtensa, 2 cores at 240 MHz, 8 MB OPI PSRAM, 16 MB flash |
| Arduino core | 3.3.12 |
| Flash mode | DIO, `app3M_fat9M_16MB` partition table |
| CPU frequency | 240 MHz, fixed by the build |
| Radio | not initialized |
| SD interface | SDMMC 1-bit, 40 MHz, FAT, card left mounted |
| Model | `default.m8`, 290,816 B, 5 layers, ctx 512 |
| Prompt | 128 token ids, built directly to exclude the text tokenizer |
| Generated | 128 greedy tokens |
| Idle window | 5.000 s with no serial traffic |
| Capture | `logs/hw/energy_2026-11-29.log`, 12 lines, SHA-256 `43a8c00920fae43c50343548824405bc151842b78e43c323ea9a4e9da7d6d388` |
| Sketch | `examples/energy_bench/energy_bench.ino` |

The prompt ids are `1` followed by 127 copies of the byte-fallback token for
`a`. Building the ids directly keeps the BPE merge loop out of the prefill
window. That loop is CPU work, but it is a tokenizer cost, not a transformer
cost, and it was 8.9 s for a 511-character prompt on this board. Mixing it into
the prefill would hide the model's own energy.

## Timing capture

`ENERGY` lines from the committed capture:

| Window | Start (us) | End (us) | Duration |
|---|---:|---:|---:|
| Idle | 4,785,269 | 9,785,269 | 5.000000 s |
| Generation | 9,785,318 | 11,172,386 | 1.387068 s |
| Prefill | 9,785,318 | 10,291,550 | 0.506232 s |
| Decode | 10,291,550 | 11,172,386 | 0.880836 s |

The runtime reports 506,142 us to first token, 880,879 us of decode and
145.31 tok/s. The callback timestamps differ from the runtime's counters by
tens of microseconds, which is the callback and bookkeeping path, not model
work.

The prefill rate is 128 prompt tokens in 0.506 s, or 253 tok/s. The decode
rate is 128 tokens in 0.881 s, or 145 tok/s. Prefill is faster per token
because the prompt forward pass has no sampling, no callback and no KV append
for a generated token.

## What a meter adds

Attach the meter at the 5 V input or at the 3.3 V rail and record voltage and
current at 10 Hz or faster. The sketch prints `idle_begin`, `idle_end`,
`gen_begin`, `gen_end`, `prefill_end` and `decode_begin` as absolute
`esp_timer_get_time()` values, so the meter trace can be cut at the same
points. If the meter has its own clock, note the meter time at `idle_begin`
and at `gen_begin` and shift the trace by the difference.

For each window, average power is the mean of `V(t) * I(t)` over the window,
not the product of the mean voltage and the mean current unless the load is
resistive. Then:

```
E_idle    = P_idle    * 5.000000 s
E_gen     = P_gen     * 1.387068 s
E_prefill = P_prefill * 0.506232 s
E_decode  = P_decode  * 0.880836 s
E_token   = (E_gen - P_idle * 1.387068 s) / 128
P_active  = (P_gen - P_idle)
```

`E_token` subtracts the idle power over the same wall time, so it counts only
the energy that the generation added. If the meter cannot resolve the 0.5 s
prefill window, use `P_gen` for both `P_prefill` and `P_decode` and report the
split as an estimate; the total `E_gen` and `E_token` do not depend on that
split.

Record the meter model, its sample rate, the measurement point (5 V input
including the USB bridge, or 3.3 V rail), the supply voltage and the ambient
temperature. Energy from a different board, supply or peripheral set is not
comparable.

## Why the idle window is part of the method

The board draws current with the CPU idle, the card mounted and the radio off.
That baseline is not zero and it is not constant across boards. Reporting
`P_gen` alone would make a slow board look efficient. The subtraction above
uses the same board and the same peripheral state, so the result is the
marginal energy of the generation work.

## Limitations

- No power measurement. The timing capture is real; the energy columns are
  empty by design.
- One model, one prompt length and one decode length. Energy per token changes
  with context length because attention grows with position.
- The USB serial bridge and the board's LEDs are inside the 5 V measurement.
  A 3.3 V rail measurement excludes the bridge but needs a shunt.
- The card is mounted and idle during the run. Card writes or a hot-set fetch
  would add energy that this capture does not include.
- The meter's own accuracy and sample rate are part of the result. A 1 Hz
  meter cannot resolve the prefill window.

## Reproduction

```bash
FQBN="esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,FlashMode=dio,PartitionScheme=app3M_fat9M_16MB,CPUFreq=240,UploadSpeed=921600"
arduino-cli compile --fqbn "$FQBN" --library . --warnings all \
  --output-dir /tmp/energy-out examples/energy_bench
arduino-cli upload -p /dev/ttyACM0 --fqbn "$FQBN" \
  --input-dir /tmp/energy-out examples/energy_bench
python3 tools/capture_gate.py /dev/ttyACM0 921600 \
  logs/hw/energy_$(date +%F).log ENERGY_DONE 300
```

The sketch waits for one host byte before it starts, so the capture tool can
open the port first. It prints `ENERGY note=current_not_measured` in every run
until a meter is joined to the trace.
