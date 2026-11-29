# Capture index

Every file here is an unedited raw UART capture from `/dev/ttyACM0`. The
early captures used 115200 with `esp32s3-inference/tools/capture_until.py`.
Captures from v0.4.0 on use 921600 with `tools/capture_gate.py`. Nothing was
trimmed, and the trailing `RUNTIME_DONE` is printed by the sketch.

`runtime_probe_*` and `runtime_phase1*` match the frozen ids. `runtime_phase1b*`
through `runtime_phase1e` and `runtime_single` are the scalar-fallback
regression described in the root README: the ids still match, the throughput
halves. `runtime_fix1` and `runtime_phase1f*` are the fix.
`runtime_phase2a_affinity*` sweep the worker affinity; `runtime_phase2c_lifecycle`
exercises the Layer 2 API, including failure paths.

| Capture | Bytes | SHA-256 (first 16) | Build | tok/s (trailing `stats:`) |
|---|---:|---|---|---:|
| `runtime_probe_1.log` | 1,538 | `aca9f042d0b09813` | first skeleton | 117.84 |
| `runtime_probe_2.log` | 1,538 | `65e8408f56f540d1` | final skeleton | 117.73 |
| `runtime_phase1.log` | 1,538 | `acc90f4758fc5b2a` | platform extraction | 117.27 |
| `runtime_phase1_replay.log` | 1,538 | `11beb7fa6e13085a` | re-flash of `runtime_phase1` | 117.27 |
| `runtime_phase1b.log` | 1,537 | `b7cee2b6b7f96b67` | + host-portability edits | 63.15 |
| `runtime_phase1b_2.log` | 1,537 | `cfbafcbedc00164f` | repeat of `phase1b` | 63.15 |
| `runtime_phase1c.log` | 2,305 | `41058a5b6c19ad22` | + core log levels | 63.16 |
| `runtime_phase1d.log` | 2,454 | `18a6a7c030f02f0a` | + worker on opposite core | 64.77 |
| `runtime_phase1e.log` | 2,476 | `9b7021747c54ca7d` | + log the real cores | 64.77 |
| `runtime_single.log` | 2,437 | `37d7ededb46c9b74` | same tree, `DUAL_CORE=0` | 63.67 |
| `runtime_diag1.log` | 2,567 | `cdb1fa279c3e3d68` | + arena/heap diagnostics | 64.77 |
| `runtime_diag2.log` | 2,567 | `72d55d8d02d36451` | + worker core forced to 1 | 63.18 |
| `runtime_fix1.log` | 2,536 | `9cc33ac3916e66e3` | `dot_s8_i` guard fixed | 123.06 |
| `runtime_phase1f.log` | 2,477 | `0a10e23deaabd5c7` | final, diagnostic removed | 123.01 |
| `runtime_phase1f_2.log` | 2,478 | `03874bbd77b80350` | repeat of `phase1f` | 123.02 |
| `runtime_phase2a_affinity.log` | 2,982 | `8e65a7aab5c72e62` | first affinity sweep; `t2A` left topK=2 | n/a |
| `runtime_phase2a_affinity_2.log` | 2,985 | `0c09c3466c2c0af8` | sweep forces topK=1, rate from `stats` | 194.64 |
| `runtime_phase2a_affinity_3.log` | 2,985 | `0db56cf1056b6d23` | repeat of `_2` | 194.59 |
| `runtime_phase2a_affinity_4.log` | 2,902 | `78ffb9547540648c` | + `cpu_mhz`, idempotent worker set | 194.90 |
| `runtime_phase2a_affinity_5.log` | 2,968 | `2df7a36192834aaa` | per-arm rates, definitive sweep | 194.94 |
| `runtime_phase2c_lifecycle.log` | 5,705 | `f4893d128a9cb6c9` | Layer 2 lifecycle, 38 checks | n/a |

Notes:

- The `tok/s` column is whatever the sketch printed on its last `stats:` line,
  so it is **top-2** for every capture through `phase1f_2` (the last arm was
  `t2A`). `phase2a_affinity_5` prints each arm's rate explicitly:
  `t1A topK=1 tok_s=211.25`, `t2A topK=2 tok_s=123.02`. See
  `docs/COMPATIBILITY.md`.
- `runtime_phase2a_affinity.log` is kept as-is: its sweep ran with topK still
  at 2 from the `t2A` arm, which is why its `match=0`. The later captures fix
  the harness, not the engine.
- `runtime_phase2c_lifecycle.log` ends with `LIFECYCLE pass=1 fails=0`.
- The `phase1b`/`phase1c` captures predate the `esp_log_level_set` calls in the
  example, so the core's own log lines are suppressed there by Arduino's
  default log level.
- The 227,840 B internal / 32,768 B PSRAM weight split appears in every capture
  from `phase1c` on. It is the deliberate research split, not a regression.

Full hashes are in the root README for the captures it cites, and
`sha256sum *.log` reproduces the rest.
