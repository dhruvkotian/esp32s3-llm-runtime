# Multi-prompt routing coverage

Derived from 3 capture(s):

- `logs/m3-sweep/20261206T115002Z/serial_r1.log`
- `logs/m3-sweep/20261206T115002Z/serial_r2.log`
- `logs/m3-sweep/20261206T115002Z/serial_r3.log`

Top-1 routing, 32 greedy tokens per prompt, six prompts through one context per package. Counters are cumulative, so the end of a prompt is the exact union across all prompts so far.

| Package | tile | Study endpoint | Unique experts | Distinct expert B | Fraction of full | Peak B |
|---|---:|---:|---:|---:|---:|---:|
| /sdcard/real/pkg16k | 16384 | 192 tokens | 8/8 | 3538944 | 100.0% | 25216 |
| /sdcard/real/pkg4k | 4096 | 192 tokens | 8/8 | 3538944 | 100.0% | 8192 |
| /sdcard/real/pkg8k | 8192 | 192 tokens | 8/8 | 3538944 | 100.0% | 16384 |

## Cumulative curve, 8 KiB package

| Phase | Forward passes | Generated tokens | Unique experts | Cumulative distinct B | Fraction of full | New B |
|---|---:|---:|---:|---:|---:|---:|
| prompt 0 prefill | 17 | 0 | 8/8 | 3285088 | 92.8% | 3285088 |
| prompt 0 +1 | 18 | 1 | 8/8 | 3285088 | 92.8% | 0 |
| prompt 0 +2 | 19 | 2 | 8/8 | 3407488 | 96.3% | 122400 |
| prompt 0 +4 | 21 | 4 | 8/8 | 3407488 | 96.3% | 0 |
| prompt 0 +8 | 25 | 8 | 8/8 | 3407488 | 96.3% | 0 |
| prompt 0 +16 | 33 | 16 | 8/8 | 3538944 | 100.0% | 131456 |
| prompt 0 +32 | 49 | 32 | 8/8 | 3538944 | 100.0% | 0 |
| prompt 1 end | 115 | 64 | 8/8 | 3538944 | 100.0% | 0 |
| prompt 2 end | 175 | 96 | 8/8 | 3538944 | 100.0% | 0 |
| prompt 3 end | 237 | 128 | 8/8 | 3538944 | 100.0% | 0 |
| prompt 4 end | 291 | 160 | 8/8 | 3538944 | 100.0% | 0 |
| prompt 5 end | 352 | 192 | 8/8 | 3538944 | 100.0% | 0 |

The first prompt's prefill already touches every expert and most of the expert plaintext. The generated tokens and later prompts mostly re-read tiles that are already in the union.

## Per-prompt selection, 8 KiB package

| Prompt | Selected experts | Selections by expert e0..e7 | New distinct B |
|---:|---|---|---:|
| 0 | e0,e1,e2,e3,e4,e5,e6,e7 | 15,12,9,9,10,18,6,17 | 253856 |
| 1 | e0,e1,e2,e3,e4,e5,e6,e7 | 9,9,11,17,10,13,7,20 | 0 |
| 2 | e0,e1,e2,e3,e4,e5,e6,e7 | 9,13,9,18,10,10,9,18 | 0 |
| 3 | e0,e1,e2,e3,e4,e5,e6,e7 | 9,13,8,23,11,9,8,15 | 0 |
| 4 | e0,e1,e2,e3,e4,e5,e6,e7 | 18,10,7,11,12,16,6,16 | 0 |
| 5 | e0,e1,e2,e3,e4,e5,e6,e7 | 14,12,7,16,13,9,9,16 | 0 |

Prompt 0's prefill alone added 3285088 B (92.8% of the full expert plaintext) before the 32 generated tokens; the prompt-0 row above counts only the generated part, and later rows add no new bytes.

Qualification: **PASS**. Energy: **BLOCKED**.

The study endpoint is the union across prompts, not a sum of per-prompt totals. The per-prompt column is the delta between the two cumulative snapshots, so repeated experts are not counted twice in the endpoint.
