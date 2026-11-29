# KV-cache benchmark

v0.4.0 Stage 3E. `examples/kv_bench/` measures the context, not the model. It
loads the same `.m8` at four configured contexts, replays the same synthetic
prompt ids and reports the exact KV bytes, prefill latency, decode latency,
prefix-reuse latency, reset cost and the heap low-water marks.

- Sketch: `examples/kv_bench/kv_bench.ino`
- Raw capture: `logs/hw/kv_bench_2026-11-29.log`
- SHA-256: `c6799a753a85b62155b7450451afd2786f55af196203264b3e8288b0774ff5b5`
- Capture: `python3 tools/capture_gate.py /dev/ttyACM0 921600 <out> KV_BENCH_DONE`
- Result: 40 checks, 0 failures, `KV_BENCH pass=1`

The board is the same ESP32-S3 used for the earlier stages: 16 MB flash, 8 MB
octal PSRAM, ESP-IDF 5.4.4, Arduino Core 3.3.12, `XTENSA_PIE_ASM` backend,
240 MHz. The model is `stories260k-q8.m8` (dim 64, hidden 172, 5 layers,
8 heads, 4 KV heads, vocab 512, seq 512). No MoE sidecar is bound.

The prompt is 48 synthetic token ids. Synthetic ids make the prompt exactly
the same length at every context, which keeps the latency comparison honest;
a tokenizer would produce a different length when the context changes. The
ids are replayed unchanged for the prefix tests.

## KV memory by context

The byte counts come from `LlmRuntime::kvBytes()`, which sums the manager's
buffers directly. They are exact, not derived from a free-heap delta.

| Context | fp32 K/V | int8 K/V + scales | Hot window | Rotary | Scratch | Total |
|---:|---:|---:|---:|---:|---:|---:|
| 64 | 81,920 | 30,720 | 20,480 | 16,384 | 1,120 | 150,624 |
| 128 | 163,840 | 61,440 | 20,480 | 32,768 | 1,760 | 280,288 |
| 256 | 327,680 | 122,880 | 20,480 | 65,536 | 3,040 | 539,616 |
| 512 | 655,360 | 245,760 | 20,480 | 131,072 | 5,600 | 1,058,272 |

Doubling the context from 64 to 512 costs 907,648 B, almost all of it the
fp32 K/V caches and the rotary table. The hot window is fixed at 16 positions.
The scratch grows by 10 bytes per position (`att`, `att2`, `a8`, `a8_2`) plus
480 B of fixed staging.

The 512-position total is 1,058,272 B. The Stage 1 audit reported 1,052,672 B
for the same model because it counted the caches, scales, hot window and
rotary table, but not the attention scratch. `docs/KV-CACHE.md` keeps both
numbers and names the difference.

## Prefill and decode

Prefill is the 48-token prompt with `maxTokens = 1`; the reported time is
`stats().ttftUs`, which covers only the prefill forwards. Decode is 16 tokens
from a cold cache; `stats().genUs` covers the decode forwards and the greedy
step.

| Context | Prefill us | Prefill us/token | Decode us | Decode us/token | tok/s |
|---:|---:|---:|---:|---:|---:|
| 64 | 147,273 | 3,068 | 64,194 | 4,012 | 249 |
| 128 | 145,938 | 3,040 | 64,161 | 4,010 | 249 |
| 256 | 144,258 | 3,005 | 63,259 | 3,953 | 252 |
| 512 | 142,772 | 2,974 | 62,067 | 3,879 | 257 |

The short-context runs are marginally slower, not faster: the fixed cost of
each pass dominates at 48 positions, and run-to-run noise is larger than the
attention saving. The useful result is that a smaller context does not cost
throughput; it only saves memory.

The 249 to 257 tok/s here is not a replacement for the published 211.12 tok/s.
This benchmark decodes at positions 48 to 64, where attention is cheap. The
compatibility matrix measures at its own fixed prompt and remains the
definitive throughput number.

## Prefix reuse

The identical-prompt case replays the same 48 ids. The shared-prefix case
changes the last 8 ids, so 40 tokens match. `top1_match` compares the first
generated token with a cold prefill of the same ids.

| Context | Identical reuse | TTFT us | Shared reuse | TTFT us | Top-1 match |
|---:|---:|---:|---:|---:|---:|
| 64 | 47 | 3,831 | 40 | 30,297 | yes |
| 128 | 47 | 3,832 | 40 | 30,076 | yes |
| 256 | 47 | 3,819 | 40 | 29,661 | yes |
| 512 | 47 | 3,695 | 40 | 29,033 | yes |

An identical prompt drops from about 143 ms to 3.7 ms, because only the final
token is forwarded. A shared prefix drops to about 29 ms, because the 40
matching tokens are skipped and the 8 changed tokens are prefilled. Every
reused run predicts the same first token as a cold prefill.

## Reset

`resetContext()` is O(1): it marks zero positions valid and does not zero the
buffers. Over 1,000 iterations the measured cost was below the timer's 1 us
resolution at every context. The check asserts less than 50 us per call.

## Heap low-water marks

`heap_caps_get_minimum_free_size()` is a boot-wide low-water mark, so each row
is the lowest value seen up to that point, not an isolated per-context peak.
`psram_free` is the value after the model loaded.

| Context | PSRAM min free | PSRAM free after load | Internal min free | Internal free after load |
|---:|---:|---:|---:|---:|
| 64 | 7,650,640 | 7,883,624 | 65,052 | 65,160 |
| 128 | 7,518,800 | 7,751,784 | 64,388 | 64,516 |
| 256 | 7,255,120 | 7,488,104 | 63,096 | 63,208 |
| 512 | 6,727,760 | 6,960,744 | 60,468 | 60,584 |

The PSRAM difference between contexts tracks the KV totals: 64 to 512 frees
922,880 B, against an exact KV increase of 907,648 B. The remaining difference
is the loader's staging and allocator rounding. Internal SRAM moves by only
about 4.6 KB across the range, which is why the Stage 1 conclusion still holds:
internal SRAM is the binding constraint, and a shorter context buys PSRAM,
not internal SRAM.

## What this does not measure

- Long-context attention cost. The prompt is 48 tokens at every context, so
  the benchmark does not show the O(n) attention term growing to 512.
- A real tokenizer. The ids are synthetic.
- MoE. No sidecar is bound; the expert cache and its PSRAM arena are Stage 4.
- Multi-session reuse. Stage 3D is a single retained prefix by design.

The raw capture is committed unedited. Re-running the sketch on a different
board or build will produce different timings; the byte counts should match
the formulas in `docs/KV-CACHE.md`.
