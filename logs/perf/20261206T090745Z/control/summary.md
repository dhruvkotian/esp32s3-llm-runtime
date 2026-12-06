# M2/M3 performance attribution

Derived from 3 profiled capture(s):

- `logs/perf/20261206T090745Z/control/serial_r1.log`
- `logs/perf/20261206T090745Z/control/serial_r2.log`
- `logs/perf/20261206T090745Z/control/serial_r3.log`

Dense resident reference: 23.67 tok/s (675984 us per 16 tokens).

## Stage attribution (profiler on)

Absolute stage times include the instrumentation. Use the shares and the ranking, and take wall times from the control build above.

### pkg4k, 4096 B tiles

| Mode | tok/s | Wall ms | Tile ms | Tile share | Read | HMAC | AES | Wipe | Matmul |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| full | 6.25 | 2561 | 0 | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% |
| plain_tiled | 26.12 | 613 | 0 | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% |
| auth_only | 9.58 | 1670 | 0 | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% |
| crypto_nocompute | 6.37 | 2512 | 0 | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% |
| read_only | 28.20 | 567 | 0 | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% |

| Full-mode stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|

Time outside tile fetch, router and accumulation: 2561 ms (attention, sampling and fixed overhead).

| Mode | Added over read-only (instrumented) |
|---|---:|
| full | +1993 ms |
| plain_tiled | +45 ms |
| auth_only | +1102 ms |
| crypto_nocompute | +1945 ms |
| read_only | +0 ms |

### pkg8k, 8192 B tiles

| Mode | tok/s | Wall ms | Tile ms | Tile share | Read | HMAC | AES | Wipe | Matmul |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| full | 7.19 | 2227 | 0 | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% |
| plain_tiled | 23.91 | 669 | 0 | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% |
| auth_only | 11.12 | 1438 | 0 | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% |
| crypto_nocompute | 7.35 | 2177 | 0 | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% |
| read_only | 25.65 | 624 | 0 | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% |

| Full-mode stage | Count | Total ms | Median us | p95 us | Max us |
|---|---:|---:|---:|---:|---:|

Time outside tile fetch, router and accumulation: 2227 ms (attention, sampling and fixed overhead).

| Mode | Added over read-only (instrumented) |
|---|---:|
| full | +1603 ms |
| plain_tiled | +45 ms |
| auth_only | +815 ms |
| crypto_nocompute | +1553 ms |
| read_only | +0 ms |

