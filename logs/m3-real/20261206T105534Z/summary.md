# Real trained MoE hardware acceptance

Derived from 3 capture(s):

- `logs/m3-real/20261206T105534Z/serial_r1.log`
- `logs/m3-real/20261206T105534Z/serial_r2.log`
- `logs/m3-real/20261206T105534Z/serial_r3.log`

Model: dim 64, hidden 736, 3 layers, 8 experts.

Prompt "Once upon a time", 64 greedy tokens, top-1 and top-2, 8 KiB and 4 KiB tiles.

| Package | top | tile | dense tok/s | secure tok/s | Slowdown | Peak expert B | Unselected hits |
|---|---:|---:|---:|---:|---:|---:|---:|
| /sdcard/real/pkg4k | 1 | 4096 | 40.02 | 9.91 | 4.04x | 8192 | 0 |
| /sdcard/real/pkg4k | 2 | 4096 | 19.73 | 5.37 | 3.67x | 8192 | 0 |
| /sdcard/real/pkg8k | 1 | 8192 | 40.02 | 11.48 | 3.49x | 16384 | 0 |
| /sdcard/real/pkg8k | 2 | 8192 | 19.73 | 6.38 | 3.09x | 16384 | 0 |

All captures report 64 greedy tokens matching the resident dense baseline at both tile sizes and both top-k settings, zero unselected expert reads, and the five fail-closed negative cases.

Qualification: **PASS**. Energy: **BLOCKED**.

The 64-token run selects every expert at least once, so `distinct_expert_bytes` reaches the full expert set for the sequence. That is a property of this prompt length, not a loss of selectivity: unselected ranges were never read and peak expert plaintext stays at the package tile.
