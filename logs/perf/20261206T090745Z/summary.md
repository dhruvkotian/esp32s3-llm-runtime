# M2/M3 performance attribution

Derived from 3 profiled capture(s):

- `logs/perf/20261206T090745Z/opt_profiled/serial_r1.log`
- `logs/perf/20261206T090745Z/opt_profiled/serial_r2.log`
- `logs/perf/20261206T090745Z/opt_profiled/serial_r3.log`

and 3 control capture(s):

- `logs/perf/20261206T090745Z/control/serial_r1.log`
- `logs/perf/20261206T090745Z/control/serial_r2.log`
- `logs/perf/20261206T090745Z/control/serial_r3.log`

Dense resident reference: 23.70 tok/s (675005 us per 16 tokens).

## Uninstrumented performance (profiler off)

The control build compiles `RT_SEC_PROFILE=0` and runs the same five modes. These are the headline numbers.

### pkg4k, 4096 B tiles

| Mode | tok/s | Slowdown | Wall ms | Added over read-only |
|---|---:|---:|---:|---:|
| full | 6.25 | 3.8x | 2561 | +1993 ms |
| plain_tiled | 26.12 | 0.9x | 613 | +45 ms |
| auth_only | 9.58 | 2.5x | 1670 | +1102 ms |
| crypto_nocompute | 6.37 | 3.7x | 2512 | +1945 ms |
| read_only | 28.20 | 0.8x | 567 | +0 ms |

### pkg8k, 8192 B tiles

| Mode | tok/s | Slowdown | Wall ms | Added over read-only |
|---|---:|---:|---:|---:|
| full | 7.19 | 3.3x | 2227 | +1603 ms |
| plain_tiled | 23.91 | 1.0x | 669 | +45 ms |
| auth_only | 11.12 | 2.1x | 1438 | +815 ms |
| crypto_nocompute | 7.35 | 3.2x | 2177 | +1553 ms |
| read_only | 25.65 | 0.9x | 624 | +0 ms |

## Instrumentation overhead

The profiled build adds one timestamp pair per event. The control build times the same work without it.

### pkg4k, 4096 B tiles

| Mode | Profiled tok/s | Control tok/s | Overhead ms | Overhead |
|---|---:|---:|---:|---:|
| full | 5.47 | 6.25 | +365 | 14.3% |
| plain_tiled | 22.08 | 26.12 | +112 | 18.3% |
| auth_only | 8.44 | 9.58 | +225 | 13.5% |
| crypto_nocompute | 5.58 | 6.37 | +353 | 14.1% |
| read_only | 23.87 | 28.20 | +103 | 18.1% |

### pkg8k, 8192 B tiles

| Mode | Profiled tok/s | Control tok/s | Overhead ms | Overhead |
|---|---:|---:|---:|---:|
| full | 6.56 | 7.19 | +213 | 9.6% |
| plain_tiled | 21.81 | 23.91 | +65 | 9.6% |
| auth_only | 10.18 | 11.12 | +134 | 9.3% |
| crypto_nocompute | 6.71 | 7.35 | +207 | 9.5% |
| read_only | 23.43 | 25.65 | +59 | 9.5% |

## Stage attribution (profiler on)

Absolute stage times include the instrumentation. Use the shares and the ranking, and take wall times from the control build above.

### pkg4k, 4096 B tiles

| Mode | tok/s | Wall ms | Tile ms | Tile share | Read | HMAC | AES | Wipe | Matmul |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| full | 5.47 | 2926 | 2792 | 95.4% | 15.1% | 42.6% | 31.6% | 5.8% | 1.9% |
| plain_tiled | 22.08 | 725 | 666 | 91.9% | 57.5% | 0.0% | 1.1% | 23.0% | 7.9% |
| auth_only | 8.44 | 1895 | 1799 | 94.9% | 21.5% | 62.7% | 0.4% | 8.5% | 2.9% |
| crypto_nocompute | 5.58 | 2866 | 2734 | 95.4% | 15.4% | 43.4% | 32.3% | 5.9% | 0.0% |
| read_only | 23.87 | 670 | 609 | 90.9% | 62.8% | 0.0% | 1.2% | 25.1% | 0.0% |

| Full-mode stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read | 8745 | 421 | 67 | 82 | 151 |
| read_call | 8745 | 353 | 62 | 72 | 121 |
| hmac | 8745 | 1189 | 142 | 153 | 364 |
| hmac_aad | 8745 | 22 | 2 | 3 | 24 |
| hmac_setup | 8745 | 12 | 1 | 2 | 8 |
| hmac_update | 8745 | 649 | 81 | 90 | 243 |
| hmac_finish | 8745 | 377 | 43 | 47 | 59 |
| aes | 8745 | 884 | 117 | 123 | 237 |
| aes_setup | 8745 | 11 | 1 | 2 | 8 |
| aes_process | 8745 | 812 | 109 | 115 | 217 |
| aes_free | 8745 | 13 | 2 | 2 | 8 |
| wipe | 8745 | 163 | 22 | 25 | 35 |
| matmul | 4290 | 53 | 15 | 16 | 24 |
| tile_total | 4290 | 2792 | 710 | 778 | 1107 |
| router | 99 | 39 | 427 | 449 | 463 |
| expert | 99 | 2461 | 24876 | 25456 | 25480 |
| accum | 99 | 1 | 6 | 8 | 10 |

Time outside tile fetch, router and accumulation: 93 ms (attention, sampling and fixed overhead).

#### Fine-grained full-mode breakdown

The sub-stages split each hot call into its setup and work parts. Medians are per event; a residual is the whole-call total minus the measured sub-stage totals.

| HMAC part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| hmac_aad | 8745 | 21.8 | 2 | 3 | 24 |
| hmac_setup | 8745 | 11.9 | 1 | 2 | 8 |
| hmac_update | 8745 | 649.3 | 81 | 90 | 243 |
| hmac_finish | 8745 | 377.0 | 43 | 47 | 59 |
| other in hmac | 8745 | 128.8 | - | - | - |

HMAC total: 1189 ms over 8745 calls. Measured sub-stages cover 1060 ms (89.2%); residual 128.8 ms (10.8%).

| AES-CTR part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| aes_setup | 8745 | 10.9 | 1 | 2 | 8 |
| aes_process | 8745 | 811.9 | 109 | 115 | 217 |
| aes_free | 8745 | 13.4 | 2 | 2 | 8 |
| other in aes | 8745 | 47.3 | - | - | - |

AES-CTR total: 884 ms over 8745 calls. Measured sub-stages cover 836 ms (94.6%); residual 47.3 ms (5.4%).

| Payload read part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read_call | 8745 | 353.2 | 62 | 72 | 121 |
| other in read | 8745 | 68.3 | - | - | - |

Payload read total: 421 ms over 8745 calls. Measured sub-stages cover 353 ms (83.8%); residual 68.3 ms (16.2%).

| Mode | Added over read-only (instrumented) |
|---|---:|
| full | +2255 ms |
| plain_tiled | +54 ms |
| auth_only | +1225 ms |
| crypto_nocompute | +2195 ms |
| read_only | +0 ms |

### pkg8k, 8192 B tiles

| Mode | tok/s | Wall ms | Tile ms | Tile share | Read | HMAC | AES | Wipe | Matmul |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| full | 6.56 | 2440 | 2291 | 93.9% | 19.4% | 36.9% | 33.5% | 7.4% | 2.2% |
| plain_tiled | 21.81 | 734 | 670 | 91.3% | 62.8% | 0.0% | 0.7% | 24.5% | 7.6% |
| auth_only | 10.18 | 1572 | 1467 | 93.3% | 28.9% | 54.8% | 0.3% | 11.2% | 3.5% |
| crypto_nocompute | 6.71 | 2384 | 2237 | 93.8% | 19.9% | 37.7% | 34.3% | 7.6% | 0.0% |
| read_only | 23.43 | 683 | 617 | 90.3% | 68.1% | 0.0% | 0.7% | 26.6% | 0.0% |

| Full-mode stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read | 5115 | 445 | 111 | 149 | 264 |
| read_call | 5115 | 403 | 103 | 139 | 234 |
| hmac | 5115 | 844 | 180 | 197 | 403 |
| hmac_aad | 5115 | 13 | 2 | 4 | 24 |
| hmac_setup | 5115 | 7 | 1 | 2 | 8 |
| hmac_update | 5115 | 525 | 120 | 132 | 283 |
| hmac_finish | 5115 | 222 | 43 | 48 | 61 |
| aes | 5115 | 767 | 187 | 196 | 303 |
| aes_setup | 5115 | 6 | 1 | 2 | 7 |
| aes_process | 5115 | 725 | 180 | 187 | 287 |
| aes_free | 5115 | 8 | 2 | 2 | 8 |
| wipe | 5115 | 170 | 44 | 48 | 56 |
| matmul | 2475 | 51 | 19 | 30 | 35 |
| tile_total | 2475 | 2291 | 1053 | 1185 | 1278 |
| router | 99 | 52 | 525 | 544 | 554 |
| expert | 99 | 1931 | 19184 | 21129 | 21157 |
| accum | 99 | 1 | 6 | 8 | 11 |

Time outside tile fetch, router and accumulation: 96 ms (attention, sampling and fixed overhead).

#### Fine-grained full-mode breakdown

The sub-stages split each hot call into its setup and work parts. Medians are per event; a residual is the whole-call total minus the measured sub-stage totals.

| HMAC part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| hmac_aad | 5115 | 13.4 | 2 | 4 | 24 |
| hmac_setup | 5115 | 7.1 | 1 | 2 | 8 |
| hmac_update | 5115 | 525.2 | 120 | 132 | 283 |
| hmac_finish | 5115 | 221.6 | 43 | 48 | 61 |
| other in hmac | 5115 | 76.9 | - | - | - |

HMAC total: 844 ms over 5115 calls. Measured sub-stages cover 767 ms (90.9%); residual 76.9 ms (9.1%).

| AES-CTR part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| aes_setup | 5115 | 6.4 | 1 | 2 | 7 |
| aes_process | 5115 | 725.0 | 180 | 187 | 287 |
| aes_free | 5115 | 7.9 | 2 | 2 | 8 |
| other in aes | 5115 | 28.2 | - | - | - |

AES-CTR total: 767 ms over 5115 calls. Measured sub-stages cover 739 ms (96.3%); residual 28.2 ms (3.7%).

| Payload read part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read_call | 5115 | 403.2 | 103 | 139 | 234 |
| other in read | 5115 | 41.7 | - | - | - |

Payload read total: 445 ms over 5115 calls. Measured sub-stages cover 403 ms (90.6%); residual 41.7 ms (9.4%).

| Mode | Added over read-only (instrumented) |
|---|---:|
| full | +1757 ms |
| plain_tiled | +51 ms |
| auth_only | +889 ms |
| crypto_nocompute | +1701 ms |
| read_only | +0 ms |

