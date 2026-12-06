# M2/M3 performance attribution

Derived from 1 profiled capture(s):

- `logs/perf/20261206T090745Z/file_opt_profiled/serial_r1.log`

Dense resident reference: 23.71 tok/s (674948 us per 16 tokens).

## Stage attribution (profiler on)

Absolute stage times include the instrumentation. Use the shares and the ranking, and take wall times from the control build above.

### pkg4k, 4096 B tiles

| Mode | tok/s | Wall ms | Tile ms | Tile share | Read | HMAC | AES | Wipe | Matmul |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| full | 0.58 | 27451 | 26757 | 97.5% | 86.3% | 8.3% | 5.1% | 0.7% | 0.3% |
| plain_tiled | 0.72 | 22130 | 21585 | 97.5% | 100.5% | 0.0% | 0.0% | 0.8% | 0.2% |
| auth_only | 0.65 | 24750 | 24132 | 97.5% | 92.6% | 7.2% | 0.0% | 0.7% | 0.3% |
| crypto_nocompute | 0.58 | 27429 | 26739 | 97.5% | 86.5% | 8.3% | 5.1% | 0.7% | 0.0% |
| read_only | 0.72 | 22186 | 21639 | 97.5% | 100.7% | 0.0% | 0.0% | 0.8% | 0.0% |

| Full-mode stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read | 8745 | 23084 | 2622 | 4365 | 5682 |
| read_seek | 5400 | 4758 | 617 | 2122 | 2474 |
| read_call | 8745 | 18043 | 2258 | 3469 | 5501 |
| hmac | 8745 | 2230 | 254 | 325 | 396 |
| hmac_aad | 8745 | 90 | 10 | 16 | 36 |
| hmac_setup | 8745 | 23 | 2 | 6 | 13 |
| hmac_update | 8745 | 1420 | 163 | 214 | 258 |
| hmac_finish | 8745 | 443 | 51 | 55 | 62 |
| aes | 8745 | 1364 | 165 | 199 | 266 |
| aes_setup | 8745 | 17 | 2 | 3 | 9 |
| aes_process | 8745 | 1258 | 155 | 184 | 245 |
| aes_free | 8745 | 14 | 2 | 2 | 8 |
| wipe | 8745 | 177 | 23 | 28 | 34 |
| matmul | 4290 | 72 | 19 | 21 | 31 |
| tile_total | 4290 | 26757 | 6236 | 8538 | 10862 |
| router | 99 | 400 | 3963 | 4442 | 4452 |
| expert | 99 | 24107 | 242245 | 279337 | 283573 |
| accum | 99 | 1 | 8 | 8 | 14 |

Time outside tile fetch, router and accumulation: 292 ms (attention, sampling and fixed overhead).

#### Fine-grained full-mode breakdown

The sub-stages split each hot call into its setup and work parts. Medians are per event; a residual is the whole-call total minus the measured sub-stage totals.

| HMAC part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| hmac_aad | 8745 | 90.3 | 10 | 16 | 36 |
| hmac_setup | 8745 | 23.1 | 2 | 6 | 13 |
| hmac_update | 8745 | 1420.1 | 163 | 214 | 258 |
| hmac_finish | 8745 | 443.2 | 51 | 55 | 62 |
| other in hmac | 8745 | 253.5 | - | - | - |

HMAC total: 2230 ms over 8745 calls. Measured sub-stages cover 1977 ms (88.6%); residual 253.5 ms (11.4%).

| AES-CTR part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| aes_setup | 8745 | 17.4 | 2 | 3 | 9 |
| aes_process | 8745 | 1257.8 | 155 | 184 | 245 |
| aes_free | 8745 | 13.6 | 2 | 2 | 8 |
| other in aes | 8745 | 75.4 | - | - | - |

AES-CTR total: 1364 ms over 8745 calls. Measured sub-stages cover 1289 ms (94.5%); residual 75.4 ms (5.5%).

| Payload read part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read_seek | 5400 | 4758.1 | 617 | 2122 | 2474 |
| read_call | 8745 | 18042.6 | 2258 | 3469 | 5501 |
| other in read | 8745 | 283.3 | - | - | - |

Payload read total: 23084 ms over 8745 calls. Measured sub-stages cover 22801 ms (98.8%); residual 283.3 ms (1.2%).

| Mode | Added over read-only (instrumented) |
|---|---:|
| full | +5265 ms |
| plain_tiled | +-55 ms |
| auth_only | +2565 ms |
| crypto_nocompute | +5244 ms |
| read_only | +0 ms |

### pkg8k, 8192 B tiles

| Mode | tok/s | Wall ms | Tile ms | Tile share | Read | HMAC | AES | Wipe | Matmul |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| full | 0.67 | 23889 | 23041 | 96.5% | 90.1% | 6.4% | 4.6% | 0.8% | 0.3% |
| plain_tiled | 0.79 | 20243 | 19558 | 96.6% | 101.5% | 0.0% | 0.0% | 0.9% | 0.3% |
| auth_only | 0.73 | 21927 | 21164 | 96.5% | 95.5% | 5.6% | 0.0% | 0.8% | 0.3% |
| crypto_nocompute | 0.66 | 24146 | 23301 | 96.5% | 90.5% | 6.3% | 4.5% | 0.8% | 0.0% |
| read_only | 0.79 | 20180 | 19493 | 96.6% | 101.8% | 0.0% | 0.0% | 0.9% | 0.0% |

| Full-mode stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read | 5115 | 20765 | 4511 | 6942 | 8021 |
| read_seek | 3531 | 3287 | 659 | 2131 | 2202 |
| read_call | 5115 | 17310 | 3964 | 5833 | 6675 |
| hmac | 5115 | 1468 | 298 | 379 | 433 |
| hmac_aad | 5115 | 55 | 10 | 17 | 35 |
| hmac_setup | 5115 | 15 | 2 | 7 | 13 |
| hmac_update | 5115 | 987 | 206 | 265 | 298 |
| hmac_finish | 5115 | 259 | 51 | 54 | 60 |
| aes | 5115 | 1057 | 239 | 277 | 337 |
| aes_setup | 5115 | 11 | 2 | 3 | 10 |
| aes_process | 5115 | 994 | 227 | 261 | 314 |
| aes_free | 5115 | 8 | 2 | 2 | 8 |
| wipe | 5115 | 178 | 44 | 49 | 55 |
| matmul | 2475 | 62 | 23 | 34 | 41 |
| tile_total | 2475 | 23041 | 9664 | 13568 | 15617 |
| router | 99 | 498 | 5027 | 5044 | 5054 |
| expert | 99 | 19905 | 202662 | 234069 | 238874 |
| accum | 99 | 1 | 8 | 8 | 12 |

Time outside tile fetch, router and accumulation: 349 ms (attention, sampling and fixed overhead).

#### Fine-grained full-mode breakdown

The sub-stages split each hot call into its setup and work parts. Medians are per event; a residual is the whole-call total minus the measured sub-stage totals.

| HMAC part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| hmac_aad | 5115 | 54.7 | 10 | 17 | 35 |
| hmac_setup | 5115 | 15.5 | 2 | 7 | 13 |
| hmac_update | 5115 | 987.5 | 206 | 265 | 298 |
| hmac_finish | 5115 | 259.1 | 51 | 54 | 60 |
| other in hmac | 5115 | 151.3 | - | - | - |

HMAC total: 1468 ms over 5115 calls. Measured sub-stages cover 1317 ms (89.7%); residual 151.3 ms (10.3%).

| AES-CTR part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| aes_setup | 5115 | 11.1 | 2 | 3 | 10 |
| aes_process | 5115 | 993.6 | 227 | 261 | 314 |
| aes_free | 5115 | 8.1 | 2 | 2 | 8 |
| other in aes | 5115 | 44.2 | - | - | - |

AES-CTR total: 1057 ms over 5115 calls. Measured sub-stages cover 1013 ms (95.8%); residual 44.2 ms (4.2%).

| Payload read part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read_seek | 3531 | 3287.4 | 659 | 2131 | 2202 |
| read_call | 5115 | 17309.9 | 3964 | 5833 | 6675 |
| other in read | 5115 | 168.2 | - | - | - |

Payload read total: 20765 ms over 5115 calls. Measured sub-stages cover 20597 ms (99.2%); residual 168.2 ms (0.8%).

| Mode | Added over read-only (instrumented) |
|---|---:|
| full | +3709 ms |
| plain_tiled | +63 ms |
| auth_only | +1747 ms |
| crypto_nocompute | +3966 ms |
| read_only | +0 ms |

