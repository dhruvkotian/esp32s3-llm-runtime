# M2/M3 performance attribution

Derived from 3 profiled capture(s):

- `logs/perf/20261206T090745Z/file_profiled/serial_r1.log`
- `logs/perf/20261206T090745Z/file_profiled/serial_r2.log`
- `logs/perf/20261206T090745Z/file_profiled/serial_r3.log`

Dense resident reference: 23.66 tok/s (676229 us per 16 tokens).

## Stage attribution (profiler on)

Absolute stage times include the instrumentation. Use the shares and the ranking, and take wall times from the control build above.

### pkg4k, 4096 B tiles

| Mode | tok/s | Wall ms | Tile ms | Tile share | Read | HMAC | AES | Wipe | Matmul |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| full | 0.46 | 34777 | 34037 | 97.9% | 81.7% | 11.2% | 5.5% | 1.7% | 0.2% |
| plain_tiled | 0.59 | 27186 | 26644 | 98.0% | 98.9% | 0.0% | 0.0% | 2.2% | 0.2% |
| auth_only | 0.51 | 31501 | 30843 | 97.9% | 89.3% | 9.2% | 0.0% | 1.9% | 0.2% |
| crypto_nocompute | 0.46 | 34611 | 33876 | 97.9% | 82.1% | 11.1% | 5.6% | 1.7% | 0.0% |
| read_only | 0.59 | 27138 | 26595 | 98.0% | 99.1% | 0.0% | 0.0% | 2.2% | 0.0% |

| Full-mode stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read | 8745 | 27820 | 3339 | 4941 | 6304 |
| read_seek | 8745 | 9891 | 665 | 2150 | 2187 |
| read_call | 8745 | 17683 | 2221 | 3516 | 4395 |
| hmac | 8745 | 3813 | 437 | 477 | 566 |
| hmac_aad | 8745 | 249 | 28 | 33 | 45 |
| hmac_setup | 8745 | 1869 | 213 | 238 | 297 |
| hmac_update | 8745 | 665 | 84 | 90 | 102 |
| hmac_finish | 8745 | 653 | 75 | 81 | 94 |
| hmac_free | 8745 | 164 | 18 | 21 | 32 |
| aes | 8745 | 1884 | 230 | 251 | 291 |
| aes_setup | 8745 | 52 | 6 | 7 | 15 |
| aes_process | 8745 | 1613 | 199 | 219 | 256 |
| aes_free | 8745 | 17 | 2 | 3 | 8 |
| wipe | 8745 | 585 | 86 | 88 | 92 |
| matmul | 4290 | 70 | 19 | 21 | 36 |
| tile_total | 4290 | 34037 | 8362 | 10159 | 11859 |
| router | 99 | 423 | 4145 | 4541 | 4556 |
| expert | 99 | 30823 | 310512 | 329204 | 330091 |
| accum | 99 | 1 | 8 | 8 | 14 |

Time outside tile fetch, router and accumulation: 317 ms (attention, sampling and fixed overhead).

#### Fine-grained full-mode breakdown

The sub-stages split each hot call into its setup and work parts. Medians are per event; a residual is the whole-call total minus the measured sub-stage totals.

| HMAC part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| hmac_aad | 8745 | 248.7 | 28 | 33 | 45 |
| hmac_setup | 8745 | 1869.2 | 213 | 238 | 297 |
| hmac_update | 8745 | 665.0 | 84 | 90 | 102 |
| hmac_finish | 8745 | 653.3 | 75 | 81 | 94 |
| hmac_free | 8745 | 163.8 | 18 | 21 | 32 |
| other in hmac | 8745 | 213.1 | - | - | - |

HMAC total: 3813 ms over 8745 calls. Measured sub-stages cover 3600 ms (94.4%); residual 213.1 ms (5.6%).

| AES-CTR part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| aes_setup | 8745 | 51.8 | 6 | 7 | 15 |
| aes_process | 8745 | 1613.0 | 199 | 219 | 256 |
| aes_free | 8745 | 17.1 | 2 | 3 | 8 |
| other in aes | 8745 | 202.1 | - | - | - |

AES-CTR total: 1884 ms over 8745 calls. Measured sub-stages cover 1682 ms (89.3%); residual 202.1 ms (10.7%).

| Payload read part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read_seek | 8745 | 9891.4 | 665 | 2150 | 2187 |
| read_call | 8745 | 17683.3 | 2221 | 3516 | 4395 |
| other in read | 8745 | 245.2 | - | - | - |

Payload read total: 27820 ms over 8745 calls. Measured sub-stages cover 27575 ms (99.1%); residual 245.2 ms (0.9%).

| Mode | Added over read-only (instrumented) |
|---|---:|
| full | +7639 ms |
| plain_tiled | +48 ms |
| auth_only | +4363 ms |
| crypto_nocompute | +7473 ms |
| read_only | +0 ms |

### pkg8k, 8192 B tiles

| Mode | tok/s | Wall ms | Tile ms | Tile share | Read | HMAC | AES | Wipe | Matmul |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| full | 0.57 | 27993 | 27102 | 96.8% | 85.5% | 8.8% | 4.9% | 2.4% | 0.2% |
| plain_tiled | 0.70 | 22789 | 22101 | 97.0% | 99.3% | 0.0% | 0.0% | 2.9% | 0.2% |
| auth_only | 0.63 | 25464 | 24659 | 96.8% | 91.8% | 7.4% | 0.0% | 2.6% | 0.2% |
| crypto_nocompute | 0.57 | 27864 | 26976 | 96.8% | 85.9% | 8.7% | 5.0% | 2.4% | 0.0% |
| read_only | 0.72 | 22338 | 21649 | 96.9% | 99.6% | 0.0% | 0.0% | 3.0% | 0.0% |

| Full-mode stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read | 5115 | 23179 | 5172 | 7337 | 8012 |
| read_seek | 5115 | 5693 | 697 | 2154 | 2199 |
| read_call | 5115 | 17336 | 3914 | 5817 | 6186 |
| hmac | 5115 | 2384 | 473 | 529 | 605 |
| hmac_aad | 5115 | 147 | 28 | 33 | 43 |
| hmac_setup | 5115 | 1106 | 214 | 245 | 303 |
| hmac_update | 5115 | 527 | 122 | 130 | 140 |
| hmac_finish | 5115 | 383 | 75 | 81 | 95 |
| hmac_free | 5115 | 96 | 18 | 22 | 32 |
| aes | 5115 | 1339 | 296 | 321 | 364 |
| aes_setup | 5115 | 29 | 6 | 7 | 15 |
| aes_process | 5115 | 1181 | 267 | 288 | 329 |
| aes_free | 5115 | 10 | 2 | 3 | 8 |
| wipe | 5115 | 639 | 171 | 177 | 178 |
| matmul | 2475 | 61 | 22 | 34 | 43 |
| tile_total | 2475 | 27102 | 10935 | 14819 | 16505 |
| router | 99 | 519 | 5237 | 5262 | 5266 |
| expert | 99 | 23435 | 235031 | 270130 | 272666 |
| accum | 99 | 1 | 8 | 8 | 14 |

Time outside tile fetch, router and accumulation: 372 ms (attention, sampling and fixed overhead).

#### Fine-grained full-mode breakdown

The sub-stages split each hot call into its setup and work parts. Medians are per event; a residual is the whole-call total minus the measured sub-stage totals.

| HMAC part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| hmac_aad | 5115 | 147.3 | 28 | 33 | 43 |
| hmac_setup | 5115 | 1106.0 | 214 | 245 | 303 |
| hmac_update | 5115 | 527.0 | 122 | 130 | 140 |
| hmac_finish | 5115 | 382.7 | 75 | 81 | 95 |
| hmac_free | 5115 | 96.0 | 18 | 22 | 32 |
| other in hmac | 5115 | 125.2 | - | - | - |

HMAC total: 2384 ms over 5115 calls. Measured sub-stages cover 2259 ms (94.7%); residual 125.2 ms (5.3%).

| AES-CTR part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| aes_setup | 5115 | 29.5 | 6 | 7 | 15 |
| aes_process | 5115 | 1181.1 | 267 | 288 | 329 |
| aes_free | 5115 | 10.1 | 2 | 3 | 8 |
| other in aes | 5115 | 118.1 | - | - | - |

AES-CTR total: 1339 ms over 5115 calls. Measured sub-stages cover 1221 ms (91.2%); residual 118.1 ms (8.8%).

| Payload read part | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|
| read_seek | 5115 | 5693.2 | 697 | 2154 | 2199 |
| read_call | 5115 | 17335.5 | 3914 | 5817 | 6186 |
| other in read | 5115 | 149.7 | - | - | - |

Payload read total: 23179 ms over 5115 calls. Measured sub-stages cover 23029 ms (99.4%); residual 149.7 ms (0.6%).

| Mode | Added over read-only (instrumented) |
|---|---:|
| full | +5655 ms |
| plain_tiled | +450 ms |
| auth_only | +3126 ms |
| crypto_nocompute | +5525 ms |
| read_only | +0 ms |

