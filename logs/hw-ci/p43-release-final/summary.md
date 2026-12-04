## Hardware qualification: PASS

- Result: 7 PASS, 0 FAIL, 1 BLOCKED, 0 SKIPPED
- Run: `p43-release-final`
- Commit: `9ac1a864d78041615523f9f3fcf8c2dab2d5026f`
- Firmware: `0.6.3`
- Board: ESP32-S3 (QFN56) v0.2, MAC `3c:dc:75:6f:09:ac`, flash 16MB, PSRAM 8MB
- Runtime baseline: 0.6.3 at `21e0b9b1bcea`, HEAD match yes

| Test | Kind | Required | Status | Expected | Evidence |
|---|---|---|---|---|---|
| `device` | board | yes | **PASS** | MINIMAL generated=32 | logs/hw-ci/p43-release-final/capture-device.log |
| `lifecycle` | board | yes | **PASS** | LIFECYCLE pass=1 fails=0 | logs/hw-ci/p43-release-final/capture-lifecycle.log |
| `serving` | board | yes | **PASS** | SERVE_VALIDATION pass=1 fails=0 | logs/hw-ci/p43-release-final/capture-serving.log |
| `placement` | board | yes | **PASS** | GEOMETRY pass=1 fails=0 | logs/hw-ci/p43-release-final/capture-placement.log |
| `affinity` | host | yes | **PASS** | all affinity checks passed | logs/hw-ci/p43-release-final/capture-affinity.log |
| `research_run` | host | no | **PASS** | t1A_vs_frozen=MATCH | logs/hw-ci/p43-release-final/capture-research_run.log |
| `baseline` | host | yes | **PASS** | PASS runtime baseline 0.6.3 | logs/hw-ci/p43-release-final/capture-baseline.log |
| `trained_moe` | artifact | no | **BLOCKED** | exact checkpoint, MOE1 sidecar, manifest and runtime revision | missing artifact: trained_moe |

Skipped and blocked tests are not passes. A required test that is not `PASS` makes the overall result `BLOCKED`. Optional blocked tests stay visible and are not counted as a pass.
