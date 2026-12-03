# Attention geometry validation

Evidence for the P2 attention path: head sizes 8, 16 and 32 crossed with 8, 2
and 1 KV heads, which is MHA, GQA and MQA for eight query heads. The host gate
and the board run use the same nine deterministic fixtures.

- Host gate: `make check-geometry`
- Board sketch: `examples/geometry_validation/geometry_validation.ino`
- Board runner: `tools/run_geometry_board.py`
- Raw capture: `logs/hw/geometry_2026-12-03.log`
- SHA-256: `b4098bccc2e62066474dbcfda853ec8acb41b41ae4c1ba6a03c82332643eb6b3`
- Result: 297 board checks, 0 failures, `GEOMETRY pass=1`

## Why these fixtures

A random checkpoint is a poor attention test. Its logits can have near-ties,
and beyond short contexts the float, LUT and activation-quantisation
differences between the int8 runtime and an fp32 reference are amplified by the
model dynamics. The fixtures here are built for a known answer instead.

`host/make_geometry_model.py` writes one `.m8` container per cell. Token 7 is
the key. Its embedding has a large value on the second-to-last dimension of
every KV slice; every other token is zero there. The query projection copies a
constant positive dimension into the signal dimension of every query head, and
the key projection copies the matching signal. Attention therefore selects the
key position with a wide margin, and the value projection carries the key's
embedding into the output.

The output projection reads one representative query head per KV group and
writes to a distinct output dimension with a per-group gain. Token 258 has the
matching large values at those dimensions and never appears in the prompt. A
correct run predicts token 258 at every position. A query head mapped to the
wrong KV group changes the value it reads, and the per-group gains make that
visible instead of hiding it under a symmetric permutation.

The signal dimensions sit in the last rotary pair of each head, where the
position angle is smallest, so the key stays positive across the whole 67
position sequence. The prompt is 67 tokens: it covers the 16-position hot
window and every four-at-a-time tail, including the final positions 64, 65 and
66.

| Head size | KV heads | Layers | Fixture bytes |
|---:|---:|---:|---:|
| 8 | 8 | 2 | 69,632 |
| 8 | 2 | 2 | 57,344 |
| 8 | 1 | 2 | 53,248 |
| 16 | 8 | 2 | 196,608 |
| 16 | 2 | 2 | 143,360 |
| 16 | 1 | 2 | 135,168 |
| 32 | 8 | 1 | 360,448 |
| 32 | 2 | 1 | 258,048 |
| 32 | 1 | 1 | 241,664 |

The head-size-32 cells use one layer to stay under the 512 KB `.m8` payload
cap. The fixture is quantised by `tools/pack_m8.py`, so both the runtime and
the reference read the same bytes.

## Host result

`host/geometry_probe.c` loads each fixture and checks:

1. the loaded head size, KV-head count, dimension, KV dimension and `kv_mul`
2. every projection shape, including the tied embedding and all three FFN
   matrices
3. the packed query stride and the int8 kernel selection
4. the rotary table against `cos(pos / 10000^(i / head_size))` at positions 0,
   1, 7, 17, 63 and the end of the context
5. the last query head's attention peak and weight on the key position
6. the known target token at every position
7. int8 K/V top-1 against the fp32 K/V cache on identical weights, including
   the tails

`tools/geometry_check.py` then runs the independent numpy fp32 forward pass
from `tools/ref_check.py` over the same prompt and compares the runtime dump.
The pass criteria are the established ones: top-1 equality at every position,
and the runtime token inside the reference top-3. `maxabs`, `rms`, correlation
and the reference's own logit margin are reported as supporting evidence, not
as pass thresholds.

| Head size | KV heads | Top-1 | Top-3 | Max abs | Min corr | Reference margin |
|---:|---:|---:|---:|---:|---:|---:|
| 8 | 8 | 67/67 | 67/67 | 0.5722 | 0.999999 | 318.72 |
| 8 | 2 | 67/67 | 67/67 | 0.2257 | 0.999977 | 115.28 |
| 8 | 1 | 67/67 | 67/67 | 0.4160 | 0.999910 | 77.30 |
| 16 | 8 | 67/67 | 67/67 | 1.2672 | 0.999998 | 491.05 |
| 16 | 2 | 67/67 | 67/67 | 0.4558 | 0.999949 | 172.29 |
| 16 | 1 | 67/67 | 67/67 | 0.6304 | 0.999825 | 113.44 |
| 32 | 8 | 67/67 | 67/67 | 1.1633 | 0.999995 | 702.68 |
| 32 | 2 | 67/67 | 67/67 | 0.9974 | 0.999909 | 242.77 |
| 32 | 1 | 67/67 | 67/67 | 1.2617 | 0.999614 | 156.09 |

The reference also predicts the fixture target 258 at 67/67 positions in every
cell. That is a check on the construction, independent of the runtime.

The runtime does not produce bit-identical logits to the reference. It
quantises activations per matrix multiply and uses the `rsqrt_fast`, `exp_fast`
and `silu_fast` approximations, so exact fp32 equality is not expected. On the
same weights, the int8 K/V cache and the fp32 K/V cache also differ by float
rounding in the hot window: the largest observed hot-window logit delta in this
run was `0.000122070312`. The attention peak and the target prediction are
stable across that difference.

The fixture is sensitive to the query-to-KV mapping. As a negative control,
rotating the mapping by one KV head in the reference changes the logits by
`14.32` (head size 8, GQA), `271.60` (head size 8, MHA), `19.50` (head size
16, GQA) and `25.74` (head size 32, GQA) on these fixtures. The runtime stays
within `1.27` of the correct reference in every cell. The mapping is part of
the same forward pass that produces these logits, not a separately patched
path.

## Board result

`tools/run_geometry_board.py` builds the nine fixtures, installs them under
`/sdcard/models`, flashes `examples/geometry_validation` and captures the log.
The sketch repeats the host geometry, rotary, attention, target and int8/fp32
K/V checks on the ESP32-S3, where the int8 dot product uses the Xtensa SIMD
backend. It disables the dual-core split so both K/V runs execute the same
heads in the same order.

```
GEOMETRY_TOTAL checks=297 fails=0
GEOMETRY pass=1
GEOMETRY_DONE
```

Every cell reported `fails=0`, attention peak at position 0 with weight at
least `0.995715`, and int8 K/V top-1 equal to the fp32 K/V cache at all 67
positions. The capture is raw UART from the reset through `GEOMETRY_DONE`.

## Scope

This demonstrates complete attention inference for these nine geometries:
eight query heads, head size 8, 16 or 32, and 8, 2 or 1 KV heads. It does not
make every architecture that uses one of these numbers a supported model. Model
loading, tokenizer, FFN, MoE and generation still have their own constraints,
and a different layer count, vocabulary, context or weight distribution is not
covered by these fixtures. Models with a head size other than 8, 16 or 32 keep
int8 weights and use the fp32 K/V cache.

## Reproduce

```sh
make -C host check-geometry
python3 tools/run_geometry_board.py --port /dev/ttyACM0
```

The board runner needs arduino-cli, pyserial and an SD card. Builds go under
`/var/tmp/geometry-board`.
