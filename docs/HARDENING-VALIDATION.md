# Hardening validation

Board evidence for the hardening pass that precedes the geometry work. The
sketch `examples/hardening_validation/` drives the paths that host gates cannot
prove: the attention split on two real cores, the bounded timeout fallback,
recovery cycles, a failed MoE replacement, a long cancelled generation and
repeated generate calls without a PSRAM leak.

- Sketch: `examples/hardening_validation/hardening_validation.ino`
- Raw capture: `logs/hw/hardening_2026-12-03.log`
- SHA-256: `700a08350013b811407eaf1305b6d2f8db0308a31190e8cbfdadb7d72336da7e`
- Result: 50 checks, 0 failures, `HARDENING pass=1`

The sketch is built with `RT_TEST_ATTN`, which adds a deterministic busy-wait
to the attention worker. The production build does not define it and the delay
code compiles out.

```sh
arduino-cli compile --fqbn "$FQBN" --library . \
  --build-property 'compiler.cpp.extra_flags=-DRT_TEST_ATTN' \
  --build-property 'compiler.c.extra_flags=-DRT_TEST_ATTN' \
  examples/hardening_validation --output-dir build
```

## Board and software

| Item | Value |
|---|---|
| Board | ESP32-S3, 16 MB flash, 8 MB octal PSRAM |
| Serial | `/dev/ttyACM0` |
| ESP-IDF | 5.4.4 (pinned by Arduino Core 3.3.12) |
| Arduino Core | 3.3.12 |
| arduino-cli | 1.5.1 |
| CPU | 240 MHz, dot-product backend `XTENSA_PIE_ASM` |
| Model | `/sdcard/models/default.m8` (dim 64, hidden 172, 5 layers, 8 heads, 4 KV heads, vocab 512, ctx 512) |
| MoE sidecar | `/sdcard/models/moe.bin`, top-1, access mode 1 |

## What was checked

1. Dense load, four frozen ids, worker created and no timeout.
2. Dense decode throughput on the normal split.
3. MoE bind, four frozen top-1 ids.
4. A 256-byte junk sidecar is refused while the live sidecar keeps generating
   its own ids, keeps its worker and does not add a timeout. A valid rebind
   then succeeds.
5. A forced 2.5 s worker delay makes the 2 s wait expire. The caller joins the
   worker, recomputes all heads, returns the frozen ids and counts one timeout.
   The whole request completes in 2.52 s, inside the 8 s bound.
6. Re-applying the worker policy recreates the split; the next generation is
   back on two cores and matches the frozen ids.
7. Three more forced-timeout and re-arm cycles repeat the same result, so the
   recovery path is not a one-shot.
8. With the split retired, decode still matches. Fallback throughput is
   192.48 tok/s against 204.65 tok/s for the same MoE configuration on the
   normal split, a 6% difference on this 4-token-per-layer model.
9. A 128-token request cancelled after 8 tokens returns in 132 ms with the KV
   cache and prefix cleared.
10. Five 16-token generations leave PSRAM at 5,593,248 B before and after, a
    delta of 0. `end()` returns the heap to 8,384,788 B.

## Host evidence

The same changes are covered by the host gates:

- `check-dualcore`: 23 checks covering the normal split, a deadline sweep,
  cancellation before the worker starts and while it writes, stale
  notifications, five repeated timeout and re-arm cycles, and logits equal to
  the single-core path.
- `check-task`: 8 checks showing an uncancellable task returns -1 within the
  join deadline and a later join reclaims it.
- `check-tokenizer`: 39 checks over vocabularies 259, 4096 and 16384,
  including the sorted index, cancellation and a mid-encode cancel.
- `check-moe-transaction`: 22 checks. A corrupt sidecar and a missing path are
  refused while the live sidecar keeps generating. Every allocation point in a
  replacement is then made to fail one at a time: 5 binds failed, 19 succeeded,
  and every refusal left the previous sidecar generating its original ids.
  The probe is clean under ASan and UBSan.
- `check-geometry`: the nine-cell matrix (head size 8, 16 and 32 by 8, 2 and 1
  KV heads), 15 checks per cell, including the four-at-a-time tail positions.
- The full host gate list passes with no failures, and `make atomicity` passes
  11 of 11.

## Limits

The forced delay is synthetic: it proves the deadline, cancellation, join and
recompute path, not how often a real board would miss 2 s. On the ESP-IDF
backend `vTaskDelete` is not a true join, so a worker that never acknowledges
the quit marks the model unusable and retains its storage instead of freeing
memory underneath a running task. Recovery is a model reload, which the sketch
does not need because the delayed worker acknowledges inside the join window.
