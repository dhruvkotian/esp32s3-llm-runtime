# M4-I3 H1 hardware evidence

H1 covers the entropy source and the HMAC peripheral. Both probes are
read-only with respect to eFuse. Only the application at `0x10000` was
written; the bootloader and partition table were not touched.

Board A is the sacrificial qualification unit. Its identifiers are redacted
from this public evidence. The full-flash backup is held on the station, not in
this repository. It was restored after the capture; `post-restore.txt` shows
the qualification firmware booting again with the eFuse state unchanged.

## Classification

Board A's H1 evidence is permanently classified as
**`H1_HMAC_QUALIFICATION_ROOT_PASS`**. It is **not**
`H4_PRODUCTION_D_ROOT_PASS`. The distinction must remain in every future
report.

| H4 capability | Board A |
|---|---|
| Hardware HMAC operation | `PASS` |
| `K_state` derivation | `PASS` |
| Domain separation | `PASS` |
| Production `D_ROOT` confidentiality | `NOT DEMONSTRATED` |
| Production `K_wrap` derivation | `BLOCKED` |
| Production identity acceptance | `BLOCKED` |

Production-root qualification needs a different hardware target whose intended
root is provisioned through the approved process. The existing `KEY2` state is
not worked around.

## Result

| Test | Verdict | Record |
|---|---|---|
| H1a entropy health | `PASS` | `entropy-probe.txt`, `results.json` |
| H1b HMAC peripheral KAT | `PASS` | `hmac-probe.txt`, `results.json` |

The HMAC tag reproduces on the station from the key actually burned into
`KEY2`, and the derived `K_state` equals the independent KAT written when that
key was burned. See `results.json` for the exact values and hashes.

## The probe bug that H1a found

The first entropy run failed with `runs_z` near -70 on every sample. The
defect was in the probe, not the silicon: it used the conditional
Wald-Wolfowitz mean `(2n-1)/3` and variance `(16n-29)/90` for a run count that
is actually `1 + Binomial(n-1, 1/2)`. The correct mean is `(n+1)/2` and the
variance is `(n-1)/4`. The fixed probe passes all four samples in
`entropy-probe.txt`. The same statistic is checked by
`host/check_m4_h1_probes.sh` so it cannot silently regress.

## The root identity finding

Board A's `KEY2` holds the **public qualification KAT root** `0x00..0x1f` from
`test_apps/m4_dsign_qualification/main/m4q_test_key.h`, not the custody
fixture `~/.m4-gate3-testkeys/d_root.bin`.

- Against the burned root, the expected tag is `9be36954...4ebc` (`PASS`).
- Against `d_root.bin`, the expected tag is `0b7ae53e...ae6c` (`FAIL`).

`KEY2` is read and write protected, so the burned value cannot be replaced.
H1 therefore qualifies the HMAC peripheral and the derivation, not a station
custody root. H4 on this board cannot use `d_root.bin`; it must either use the
burned KAT root as an explicit test root or run on a different board. H4 stays
`BLOCKED` until that choice is recorded.

## Claim boundary

H1 proves:

- `esp_fill_random` health statistics pass with the corrected statistic;
- `esp_hmac_calculate` uses `KEY2` in upstream `HMAC_UP` mode;
- the exact 24-byte domain and 96-byte field vector produce a deterministic,
  domain-separated tag;
- a `USER`-purpose key is refused.

H1 does not prove production-root behaviour or confidentiality, resistance to
an attacker who knows the public KAT root, NVS durability (H2), or the
device-side wiring of the port. Gate 3 remains `BLOCKED`.

## Reproduce

```
bash -lc 'source "$IDF_PATH/export.sh" && idf.py -B build build'

esptool.py --port /dev/ttyACM0 --baud 460800 \
    write_flash 0x10000 build/m4_entropy_probe.bin

python3 /tmp/opencode/m4-h1/capture.py /dev/ttyACM0 115200 30 entropy-probe.txt
```

Use the same steps for `test_apps/m4_hmac_probe`. A normal boot needs a hard
reset with `DTR` low; a classic reset enters the ROM download mode and captures
nothing useful.
