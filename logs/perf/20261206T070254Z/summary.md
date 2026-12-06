# M2/M3 performance attribution

Derived from 3 profiled capture(s):

- `logs/perf/20261206T070254Z/profiled/serial_r1.log`
- `logs/perf/20261206T070254Z/profiled/serial_r2.log`
- `logs/perf/20261206T070254Z/profiled/serial_r3.log`

and 3 control capture(s):

- `logs/perf/20261206T070254Z/noprofile/serial_r1.log`
- `logs/perf/20261206T070254Z/noprofile/serial_r2.log`
- `logs/perf/20261206T070254Z/noprofile/serial_r3.log`

Dense resident reference: 23.69 tok/s (675326 us per 16 tokens).

## Uninstrumented performance (profiler off)

The control build compiles `RT_SEC_PROFILE=0` and runs the same five modes. These are the headline numbers.

### pkg4k, 4096 B tiles

| Mode | tok/s | Slowdown | Wall ms | Added over read-only |
|---|---:|---:|---:|---:|
| full | 4.50 | 5.3x | 3553 | +2554 ms |
| plain_tiled | 15.33 | 1.5x | 1044 | +45 ms |
| auth_only | 6.12 | 3.9x | 2616 | +1617 ms |
| crypto_nocompute | 4.58 | 5.2x | 3495 | +2496 ms |
| read_only | 16.02 | 1.5x | 999 | +0 ms |

### pkg8k, 8192 B tiles

| Mode | tok/s | Slowdown | Wall ms | Added over read-only |
|---|---:|---:|---:|---:|
| full | 5.25 | 4.5x | 3050 | +1952 ms |
| plain_tiled | 13.98 | 1.7x | 1144 | +45 ms |
| auth_only | 7.19 | 3.3x | 2224 | +1125 ms |
| crypto_nocompute | 5.35 | 4.4x | 2991 | +1893 ms |
| read_only | 14.56 | 1.6x | 1099 | +0 ms |

## Instrumentation overhead

The profiled build adds one timestamp pair per event. The control build times the same work without it.

### pkg4k, 4096 B tiles

| Mode | Profiled tok/s | Control tok/s | Overhead ms | Overhead |
|---|---:|---:|---:|---:|
| full | 3.86 | 4.50 | +596 | 16.8% |
| plain_tiled | 14.16 | 15.33 | +86 | 8.2% |
| auth_only | 5.69 | 6.12 | +198 | 7.6% |
| crypto_nocompute | 3.92 | 4.58 | +591 | 16.9% |
| read_only | 14.87 | 16.02 | +77 | 7.7% |

### pkg8k, 8192 B tiles

| Mode | Profiled tok/s | Control tok/s | Overhead ms | Overhead |
|---|---:|---:|---:|---:|
| full | 4.71 | 5.25 | +350 | 11.5% |
| plain_tiled | 13.41 | 13.98 | +49 | 4.3% |
| auth_only | 6.77 | 7.19 | +140 | 6.3% |
| crypto_nocompute | 4.78 | 5.35 | +353 | 11.8% |
| read_only | 14.00 | 14.56 | +44 | 4.0% |

## Stage attribution (profiler on)

Absolute stage times include the instrumentation. Use the shares and the ranking, and take wall times from the control build above.

### pkg4k, 4096 B tiles

| Mode | tok/s | Wall ms | Tile ms | Tile share | Read | HMAC | AES | Wipe | Matmul |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| full | 3.86 | 4149 | 3983 | 96.0% | 10.5% | 45.5% | 24.8% | 14.7% | 1.3% |
| plain_tiled | 14.16 | 1130 | 1063 | 94.1% | 33.6% | 0.0% | 0.7% | 55.0% | 5.0% |
| auth_only | 5.69 | 2814 | 2689 | 95.6% | 13.9% | 59.9% | 0.3% | 21.8% | 2.0% |
| crypto_nocompute | 3.92 | 4086 | 3922 | 96.0% | 10.7% | 46.1% | 25.2% | 14.9% | 0.0% |
| read_only | 14.87 | 1076 | 1007 | 93.6% | 35.4% | 0.0% | 0.8% | 58.0% | 0.0% |

| Full-mode stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read | 8745 | 420 | 67 | 83 | 145 |
| hmac | 8745 | 1812 | 208 | 232 | 502 |
| aes | 8745 | 986 | 126 | 142 | 250 |
| wipe | 8745 | 585 | 86 | 88 | 93 |
| matmul | 4290 | 54 | 15 | 16 | 29 |
| tile_total | 4290 | 3983 | 1013 | 1099 | 1389 |
| router | 99 | 54 | 580 | 611 | 623 |
| expert | 99 | 3511 | 35492 | 36345 | 36402 |
| accum | 99 | 1 | 7 | 8 | 12 |

Time outside tile fetch, router and accumulation: 112 ms (attention, sampling and fixed overhead).

| Mode | Added over read-only (instrumented) |
|---|---:|
| full | +3073 ms |
| plain_tiled | +54 ms |
| auth_only | +1738 ms |
| crypto_nocompute | +3010 ms |
| read_only | +0 ms |

### pkg8k, 8192 B tiles

| Mode | tok/s | Wall ms | Tile ms | Tile share | Read | HMAC | AES | Wipe | Matmul |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| full | 4.71 | 3400 | 3212 | 94.5% | 13.8% | 37.9% | 26.0% | 19.9% | 1.6% |
| plain_tiled | 13.41 | 1193 | 1115 | 93.5% | 36.3% | 0.0% | 0.4% | 57.3% | 4.6% |
| auth_only | 6.77 | 2364 | 2224 | 94.1% | 18.9% | 49.8% | 0.2% | 28.7% | 2.3% |
| crypto_nocompute | 4.78 | 3344 | 3158 | 94.4% | 14.0% | 38.6% | 26.4% | 20.2% | 0.0% |
| read_only | 14.00 | 1143 | 1062 | 93.0% | 38.1% | 0.0% | 0.4% | 60.2% | 0.0% |

| Full-mode stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read | 5115 | 444 | 114 | 149 | 245 |
| hmac | 5115 | 1218 | 248 | 294 | 545 |
| aes | 5115 | 835 | 198 | 218 | 321 |
| wipe | 5115 | 639 | 171 | 177 | 179 |
| matmul | 2475 | 52 | 19 | 30 | 35 |
| tile_total | 2475 | 3212 | 1430 | 1630 | 1748 |
| router | 99 | 71 | 715 | 737 | 750 |
| expert | 99 | 2706 | 26901 | 29624 | 29660 |
| accum | 99 | 1 | 7 | 8 | 12 |

Time outside tile fetch, router and accumulation: 116 ms (attention, sampling and fixed overhead).

| Mode | Added over read-only (instrumented) |
|---|---:|
| full | +2257 ms |
| plain_tiled | +51 ms |
| auth_only | +1221 ms |
| crypto_nocompute | +2202 ms |
| read_only | +0 ms |

