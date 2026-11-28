# Capture index

Every file here is an unedited raw UART capture from `/dev/ttyACM0` at 115200,
taken with `esp32s3-inference/tools/capture_until.py`. Nothing was trimmed, and
the trailing `RUNTIME_DONE` is printed by the sketch.

`runtime_probe_*` and `runtime_phase1*` match the frozen ids. `runtime_phase1b*`
through `runtime_phase1e` and `runtime_single` are the scalar-fallback
regression described in the root README: the ids still match, the throughput
halves. `runtime_fix1` and `runtime_phase1f*` are the fix.

| Capture | Bytes | SHA-256 (first 16) | Build | tok/s |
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

Full hashes are in the root README for the captures it cites, and
`sha256sum *.log` reproduces the rest.

Notes:

- The `phase1b`/`phase1c` captures predate the `esp_log_level_set` calls in the
  example, so the core's own log lines are suppressed there by Arduino's
  default log level.
- The 227,840 B internal / 32,768 B PSRAM weight split appears in every capture
  from `phase1c` on. It is the deliberate research split, not a regression.
