# M2/M3 performance attribution

Derived from 3 profiled capture(s):

- `logs/perf/20261206T062630Z/profiled/serial_r1.log`
- `logs/perf/20261206T062630Z/profiled/serial_r2.log`
- `logs/perf/20261206T062630Z/profiled/serial_r3.log`

and 3 control capture(s):

- `logs/perf/20261206T062630Z/noprofile/serial_r1.log`
- `logs/perf/20261206T062630Z/noprofile/serial_r2.log`
- `logs/perf/20261206T062630Z/noprofile/serial_r3.log`

Dense resident reference: 249.49 tok/s (64131 us per 16 tokens).

## Uninstrumented performance (profiler off)

The control build compiles `RT_SEC_PROFILE=0` and runs the same five modes. These are the headline numbers.

### pkg4k, 4096 B tiles

| Mode | tok/s | Slowdown | Wall ms | Added over read-only |
|---|---:|---:|---:|---:|
| full | 10.85 | 22.9x | 1475 | +1110 ms |
| plain_tiled | 42.62 | 5.8x | 375 | +11 ms |
| auth_only | 15.03 | 16.5x | 1065 | +700 ms |
| crypto_nocompute | 11.12 | 22.4x | 1439 | +1074 ms |
| read_only | 43.86 | 5.7x | 365 | +0 ms |

### pkg8k, 8192 B tiles

| Mode | tok/s | Slowdown | Wall ms | Added over read-only |
|---|---:|---:|---:|---:|
| full | 11.27 | 22.1x | 1420 | +987 ms |
| plain_tiled | 36.02 | 6.9x | 444 | +11 ms |
| auth_only | 15.69 | 15.8x | 1020 | +586 ms |
| crypto_nocompute | 11.56 | 21.5x | 1384 | +951 ms |
| read_only | 36.93 | 6.7x | 433 | +0 ms |

## Instrumentation overhead

The profiled build adds one timestamp pair per event. The control build times the same work without it.

### pkg4k, 4096 B tiles

| Mode | Profiled tok/s | Control tok/s | Overhead ms | Overhead |
|---|---:|---:|---:|---:|
| full | 9.14 | 10.85 | +275 | 18.7% |
| plain_tiled | 39.12 | 42.62 | +34 | 8.9% |
| auth_only | 13.86 | 15.03 | +90 | 8.4% |
| crypto_nocompute | 9.29 | 11.12 | +283 | 19.7% |
| read_only | 40.45 | 43.86 | +31 | 8.4% |

### pkg8k, 8192 B tiles

| Mode | Profiled tok/s | Control tok/s | Overhead ms | Overhead |
|---|---:|---:|---:|---:|
| full | 9.82 | 11.27 | +209 | 14.7% |
| plain_tiled | 33.95 | 36.02 | +27 | 6.1% |
| auth_only | 14.59 | 15.69 | +77 | 7.6% |
| crypto_nocompute | 9.99 | 11.56 | +218 | 15.7% |
| read_only | 34.97 | 36.93 | +24 | 5.6% |

## Stage attribution (profiler on)

Absolute stage times include the instrumentation. Use the shares and the ranking, and take wall times from the control build above.

### pkg4k, 4096 B tiles

| Mode | tok/s | Wall ms | Tile ms | Tile share | Read | HMAC | AES | Wipe | Matmul |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| full | 9.14 | 1750 | 1588 | 90.7% | 10.7% | 50.9% | 24.1% | 12.0% | 1.0% |
| plain_tiled | 39.12 | 409 | 367 | 89.8% | 37.5% | 0.0% | 0.9% | 51.9% | 4.2% |
| auth_only | 13.86 | 1154 | 1048 | 90.8% | 14.1% | 65.6% | 0.3% | 18.2% | 1.5% |
| crypto_nocompute | 9.29 | 1722 | 1566 | 91.0% | 10.8% | 51.5% | 24.4% | 12.2% | 0.0% |
| read_only | 40.45 | 396 | 351 | 88.7% | 39.3% | 0.0% | 0.9% | 54.3% | 0.0% |

| Full-mode stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read | 3762 | 169 | 37 | 88 | 138 |
| hmac | 3762 | 808 | 198 | 269 | 497 |
| aes | 3762 | 383 | 92 | 156 | 250 |
| wipe | 3762 | 191 | 44 | 86 | 93 |
| matmul | 1782 | 16 | 9 | 17 | 24 |
| tile_total | 1782 | 1588 | 907 | 1197 | 1396 |
| router | 132 | 57 | 432 | 452 | 460 |
| expert | 132 | 852 | 6870 | 7539 | 7565 |
| accum | 132 | 1 | 7 | 8 | 14 |

Time outside tile fetch, router and accumulation: 105 ms (attention, sampling and fixed overhead).

| Mode | Added over read-only (instrumented) |
|---|---:|
| full | +1355 ms |
| plain_tiled | +13 ms |
| auth_only | +759 ms |
| crypto_nocompute | +1326 ms |
| read_only | +0 ms |

### pkg8k, 8192 B tiles

| Mode | tok/s | Wall ms | Tile ms | Tile share | Read | HMAC | AES | Wipe | Matmul |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| full | 9.82 | 1629 | 1460 | 89.6% | 13.5% | 45.3% | 25.1% | 15.6% | 1.1% |
| plain_tiled | 33.95 | 471 | 426 | 90.4% | 40.4% | 0.0% | 0.6% | 53.4% | 3.5% |
| auth_only | 14.59 | 1097 | 985 | 89.8% | 18.4% | 57.8% | 0.3% | 23.1% | 1.6% |
| crypto_nocompute | 9.99 | 1602 | 1440 | 89.9% | 13.7% | 45.7% | 25.5% | 15.8% | 0.0% |
| read_only | 34.97 | 458 | 410 | 89.7% | 42.0% | 0.0% | 0.6% | 55.4% | 0.0% |

| Full-mode stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read | 2838 | 197 | 42 | 156 | 260 |
| hmac | 2838 | 661 | 201 | 321 | 547 |
| aes | 2838 | 366 | 94 | 233 | 320 |
| wipe | 2838 | 228 | 44 | 176 | 178 |
| matmul | 1320 | 16 | 10 | 27 | 37 |
| tile_total | 1320 | 1460 | 1188 | 1467 | 1645 |
| router | 132 | 57 | 434 | 457 | 468 |
| expert | 132 | 777 | 7247 | 7323 | 7333 |
| accum | 132 | 1 | 7 | 8 | 14 |

Time outside tile fetch, router and accumulation: 110 ms (attention, sampling and fixed overhead).

| Mode | Added over read-only (instrumented) |
|---|---:|
| full | +1172 ms |
| plain_tiled | +14 ms |
| auth_only | +639 ms |
| crypto_nocompute | +1144 ms |
| read_only | +0 ms |

