# Real trained MoE hardware acceptance

Derived from 3 capture(s):

- `logs/m3-sweep/20261206T115002Z/serial_r1.log`
- `logs/m3-sweep/20261206T115002Z/serial_r2.log`
- `logs/m3-sweep/20261206T115002Z/serial_r3.log`

Model: dim 64, hidden 736, 3 layers, 8 experts.

Prompt "Once upon a time", 64 greedy tokens, top-1 and top-2, 4 KiB, 8 KiB, 16 KiB tiles.

| Package | top | tile | dense tok/s | secure tok/s | Slowdown | Distinct B | Decrypted B | Peak B | Integrated B.us | Unselected hits |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| /sdcard/real/pkg16k | 1 | 16384 | 31.40 | 12.71 | 2.47x | 3538944 | 58693248 | 25216 | 36291407168 | 0 |
| /sdcard/real/pkg16k | 2 | 16384 | 15.38 | 7.28 | 2.11x | 3538944 | 117386496 | 25216 | 72595753856 | 0 |
| /sdcard/real/pkg4k | 1 | 4096 | 31.40 | 9.70 | 3.24x | 3538944 | 60357312 | 8192 | 16289829472 | 0 |
| /sdcard/real/pkg4k | 2 | 4096 | 15.38 | 5.27 | 2.92x | 3538944 | 120714624 | 8192 | 32652053408 | 0 |
| /sdcard/real/pkg8k | 1 | 8192 | 31.40 | 11.30 | 2.78x | 3538944 | 63643968 | 16384 | 26703370144 | 0 |
| /sdcard/real/pkg8k | 2 | 8192 | 15.38 | 6.29 | 2.45x | 3538944 | 127287936 | 16384 | 53497531616 | 0 |

All captures report 64 greedy tokens matching the resident dense baseline at every tile size and both top-k settings, zero unselected expert reads, and the five fail-closed negative cases.

Qualification: **PASS**. Energy: **BLOCKED**.

The 64-token run selects every expert at least once, so `distinct_expert_bytes` reaches the full expert set for the sequence. That is a property of this prompt length, not a loss of selectivity: unselected ranges were never read and peak expert plaintext stays at the package tile.
