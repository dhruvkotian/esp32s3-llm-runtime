# M2/M3 performance attribution

Derived from 3 profiled capture(s):

- `logs/perf/20261206T090745Z/profiled/serial_r1.log`
- `logs/perf/20261206T090745Z/profiled/serial_r2.log`
- `logs/perf/20261206T090745Z/profiled/serial_r3.log`

Dense resident reference: 23.66 tok/s (676133 us per 16 tokens).

## Stage attribution (profiler on)

Absolute stage times include the instrumentation. Use the shares and the ranking, and take wall times from the control build above.

### pkg4k, 4096 B tiles

| Mode | tok/s | Wall ms | Tile ms | Tile share | Read | HMAC | AES | Wipe | Matmul |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| full | 3.96 | 4045 | 3876 | 95.8% | 10.7% | 46.4% | 24.4% | 15.1% | 1.4% |
| plain_tiled | 13.84 | 1156 | 1090 | 94.3% | 35.1% | 0.0% | 0.7% | 53.6% | 4.9% |
| auth_only | 5.60 | 2859 | 2736 | 95.7% | 14.2% | 60.4% | 0.3% | 21.4% | 2.0% |
| crypto_nocompute | 4.02 | 3981 | 3813 | 95.8% | 10.9% | 47.0% | 24.8% | 15.4% | 0.0% |
| read_only | 14.53 | 1101 | 1033 | 93.8% | 37.0% | 0.0% | 0.7% | 56.6% | 0.0% |

| Full-mode stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read | 8745 | 416 | 67 | 82 | 145 |
| read_call | 8745 | 355 | 62 | 73 | 121 |
| hmac | 8745 | 1797 | 206 | 243 | 504 |
| hmac_aad | 8745 | 27 | 2 | 7 | 38 |
| hmac_setup | 8745 | 402 | 42 | 69 | 243 |
| hmac_update | 8745 | 600 | 78 | 82 | 94 |
| hmac_finish | 8745 | 548 | 62 | 68 | 84 |
| hmac_free | 8745 | 100 | 11 | 13 | 29 |
| aes | 8745 | 947 | 120 | 134 | 251 |
| aes_setup | 8745 | 13 | 1 | 4 | 10 |
| aes_process | 8745 | 863 | 111 | 124 | 219 |
| aes_free | 8745 | 16 | 2 | 2 | 9 |
| wipe | 8745 | 586 | 86 | 92 | 94 |
| matmul | 4290 | 55 | 15 | 19 | 29 |
| tile_total | 4290 | 3876 | 972 | 1065 | 1404 |
| router | 99 | 54 | 586 | 601 | 605 |
| expert | 99 | 3409 | 34457 | 35245 | 35310 |
| accum | 99 | 0 | 4 | 8 | 10 |

Time outside tile fetch, router and accumulation: 115 ms (attention, sampling and fixed overhead).

#### Fine-grained full-mode breakdown

The sub-stages split each hot call into its setup and work parts. Medians are per event; a residual is the whole-call total minus the measured sub-stage totals.

| HMAC part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| hmac_aad | 8745 | 27.0 | 2 | 7 | 38 |
| hmac_setup | 8745 | 401.6 | 42 | 69 | 243 |
| hmac_update | 8745 | 600.3 | 78 | 82 | 94 |
| hmac_finish | 8745 | 547.9 | 62 | 68 | 84 |
| hmac_free | 8745 | 99.6 | 11 | 13 | 29 |
| other in hmac | 8745 | 120.4 | - | - | - |

HMAC total: 1797 ms over 8745 calls. Measured sub-stages cover 1676 ms (93.3%); residual 120.4 ms (6.7%).

| AES-CTR part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| aes_setup | 8745 | 13.2 | 1 | 4 | 10 |
| aes_process | 8745 | 863.1 | 111 | 124 | 219 |
| aes_free | 8745 | 16.2 | 2 | 2 | 9 |
| other in aes | 8745 | 54.7 | - | - | - |

AES-CTR total: 947 ms over 8745 calls. Measured sub-stages cover 892 ms (94.2%); residual 54.7 ms (5.8%).

| Payload read part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read_call | 8745 | 355.0 | 62 | 73 | 121 |
| other in read | 8745 | 61.2 | - | - | - |

Payload read total: 416 ms over 8745 calls. Measured sub-stages cover 355 ms (85.3%); residual 61.2 ms (14.7%).

| Mode | Added over read-only (instrumented) |
|---|---:|
| full | +2944 ms |
| plain_tiled | +55 ms |
| auth_only | +1758 ms |
| crypto_nocompute | +2880 ms |
| read_only | +0 ms |

### pkg8k, 8192 B tiles

| Mode | tok/s | Wall ms | Tile ms | Tile share | Read | HMAC | AES | Wipe | Matmul |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| full | 4.78 | 3350 | 3159 | 94.3% | 14.0% | 38.6% | 25.7% | 20.3% | 1.7% |
| plain_tiled | 13.24 | 1209 | 1131 | 93.6% | 37.1% | 0.0% | 0.4% | 56.5% | 4.5% |
| auth_only | 6.76 | 2368 | 2231 | 94.2% | 19.0% | 50.2% | 0.2% | 28.6% | 2.4% |
| crypto_nocompute | 4.87 | 3286 | 3096 | 94.2% | 14.3% | 39.2% | 26.2% | 20.6% | 0.0% |
| read_only | 13.83 | 1157 | 1078 | 93.2% | 38.9% | 0.0% | 0.4% | 59.3% | 0.0% |

| Full-mode stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read | 5115 | 443 | 111 | 148 | 252 |
| read_call | 5115 | 404 | 103 | 139 | 229 |
| hmac | 5115 | 1219 | 248 | 306 | 544 |
| hmac_aad | 5115 | 19 | 2 | 10 | 38 |
| hmac_setup | 5115 | 253 | 43 | 86 | 243 |
| hmac_update | 5115 | 489 | 117 | 121 | 134 |
| hmac_finish | 5115 | 324 | 62 | 69 | 89 |
| hmac_free | 5115 | 60 | 12 | 14 | 24 |
| aes | 5115 | 812 | 192 | 217 | 319 |
| aes_setup | 5115 | 8 | 1 | 5 | 10 |
| aes_process | 5115 | 761 | 182 | 204 | 287 |
| aes_free | 5115 | 9 | 2 | 2 | 9 |
| wipe | 5115 | 640 | 171 | 177 | 179 |
| matmul | 2475 | 52 | 21 | 30 | 35 |
| tile_total | 2475 | 3159 | 1448 | 1592 | 1796 |
| router | 99 | 70 | 713 | 725 | 731 |
| expert | 99 | 2657 | 26371 | 29100 | 29124 |
| accum | 99 | 0 | 4 | 8 | 9 |

Time outside tile fetch, router and accumulation: 120 ms (attention, sampling and fixed overhead).

#### Fine-grained full-mode breakdown

The sub-stages split each hot call into its setup and work parts. Medians are per event; a residual is the whole-call total minus the measured sub-stage totals.

| HMAC part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| hmac_aad | 5115 | 18.5 | 2 | 10 | 38 |
| hmac_setup | 5115 | 253.2 | 43 | 86 | 243 |
| hmac_update | 5115 | 489.5 | 117 | 121 | 134 |
| hmac_finish | 5115 | 323.7 | 62 | 69 | 89 |
| hmac_free | 5115 | 60.4 | 12 | 14 | 24 |
| other in hmac | 5115 | 73.4 | - | - | - |

HMAC total: 1219 ms over 5115 calls. Measured sub-stages cover 1145 ms (94.0%); residual 73.4 ms (6.0%).

| AES-CTR part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| aes_setup | 5115 | 8.3 | 1 | 5 | 10 |
| aes_process | 5115 | 761.5 | 182 | 204 | 287 |
| aes_free | 5115 | 9.5 | 2 | 2 | 9 |
| other in aes | 5115 | 33.0 | - | - | - |

AES-CTR total: 812 ms over 5115 calls. Measured sub-stages cover 779 ms (95.9%); residual 33.0 ms (4.1%).

| Payload read part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read_call | 5115 | 404.2 | 103 | 139 | 229 |
| other in read | 5115 | 38.3 | - | - | - |

Payload read total: 443 ms over 5115 calls. Measured sub-stages cover 404 ms (91.3%); residual 38.3 ms (8.7%).

| Mode | Added over read-only (instrumented) |
|---|---:|
| full | +2193 ms |
| plain_tiled | +52 ms |
| auth_only | +1212 ms |
| crypto_nocompute | +2129 ms |
| read_only | +0 ms |

