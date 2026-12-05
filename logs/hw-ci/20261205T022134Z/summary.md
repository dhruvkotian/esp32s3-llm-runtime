## Hardware qualification: PASS

- Result: 7 PASS, 0 FAIL, 1 BLOCKED, 0 SKIPPED
- Run: `20261205T022134Z`
- Commit: `48b06ea40188607661388fc5451ac1add85287b4`
- Firmware: `0.6.3`
- Board: ESP32-S3 (QFN56) v0.2, MAC `3c:dc:75:6f:09:ac`, flash 16MB, PSRAM 8MB
- Runtime baseline: 0.6.3 at `48b06ea40188`, HEAD match yes

| Test | Kind | Required | Status | Expected | Evidence |
|---|---|---|---|---|---|
| `device` | board | yes | **PASS** | MINIMAL generated=32 | logs/hw-ci/20261205T022134Z/capture-device.log |
| `lifecycle` | board | yes | **PASS** | LIFECYCLE pass=1 fails=0 | logs/hw-ci/20261205T022134Z/capture-lifecycle.log |
| `serving` | board | yes | **PASS** | SERVE_VALIDATION pass=1 fails=0 | logs/hw-ci/20261205T022134Z/capture-serving.log |
| `placement` | board | yes | **PASS** | GEOMETRY pass=1 fails=0 | logs/hw-ci/20261205T022134Z/capture-placement.log |
| `affinity` | host | yes | **PASS** | all affinity checks passed | logs/hw-ci/20261205T022134Z/capture-affinity.log |
| `research_run` | host | no | **PASS** | t1A_vs_frozen=MATCH | logs/hw-ci/20261205T022134Z/capture-research_run.log |
| `baseline` | host | yes | **PASS** | PASS runtime baseline 0.6.3 | logs/hw-ci/20261205T022134Z/capture-baseline.log |
| `trained_moe` | artifact | no | **BLOCKED** | exact checkpoint, MOE1 sidecar, manifest and runtime revision | missing artifact: trained_moe |

Skipped and blocked tests are not passes. A required test that is not `PASS` makes the overall result `BLOCKED`. Optional blocked tests stay visible and are not counted as a pass.
