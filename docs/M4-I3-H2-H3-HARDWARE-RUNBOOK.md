# M4-I3 H2/H3 hardware qualification runbook

Status: **IMPLEMENTATION FROZEN; H2 CLOSED; H3 PARTIAL, SIGNATURE BLOCKED**.

The first H2 board run on 2026-12-12 is recorded under
`logs/m4/h2/2026-12-12-board-a/`. Steps 1-9 passed on `board-a`. Step 10, the
physical power interruption, was run separately with a bench power-supply
output switch and is recorded in `power-cut.txt`: 21 cuts, 8 inside a slot
write covering all four transitions, no torn record adopted. It is
operator-observed; no independent witness was present.

H2 is closed with disposition
`H2_HARDWARE_PASS_WITH_POWER_CUT_ATTRIBUTION_LIMITATION`. The implementation is
frozen and H2 is not repeated without a specific new failure or requirement.

The first H3 board run on the same date is recorded under
`logs/m4/h3/2026-12-12-board-a/`. Read-only observation and the metadata,
descriptor and checksum cases passed; Secure Boot signature enforcement is
`BLOCKED` on `board-a`.

The H2 and H3 adapters are frozen. H2 is at `406d495`, H3 is at `cf2ffb3`,
and the otadata-sector and ROM-CRC regressions are at `8e23ba3`. Do not expand
either adapter without a specific failing requirement found during
qualification. Such a change gets its own commit, its host gates must stay
green, and the hardware evidence recorded before the change must be re-checked
against it.

This document is the execution plan. It is not evidence and it authorises
nothing. Every hardware step needs a written operator authorisation, a
sacrificial board, a verified full-flash backup and an independent witness.

The two outstanding H3 runs have their own preparation packs:
`docs/M4-I3-H3A-RUN-PACK.md` for the six pre-boot metadata cases and
`docs/M4-I3-H3B-RUN-PACK.md` for Secure Boot v2 signature enforcement. Both
are preparation only. Neither authorises a write, a burn or a first boot.

## 1. Evidence rules

- Keep compile/host evidence and hardware acceptance in separate records. A
  passing host gate, a compile record or a host probe is never an acceptance
  result.
- Capture the serial transcript at `115200` with the board in normal boot.
  Record the build hash, the exact command, the starting state, the operator,
  the date and the witness.
- Redact the board MAC and serial from public records. The full transcript
  stays in the restricted tree.
- Record the restart result and the physical power-interruption result as two
  different results. Do not merge them.
- A result is `PASS` only when the transcript marker is present and the
  witness signs the record. A missing marker is `FAIL`, not `SKIP`.
- Do not globally erase NVS. The H2 application writes only its `m4sq*`
  namespaces and must not touch existing device state.
- Do not alter the frozen Candidate A provisioning layout. H3 uses its
  dedicated `otadata`, `ota_0`, `ota_1` layout only.

## 2. H2 real NVS hardware sequence

Target: `test_apps/m4_state_port_qualification`, dedicated 64 KiB NVS at
`0x110000`, `m4_state_port_qualification.bin` at `0x10000`, isolated `m4sq*`
namespaces. The device's existing NVS at `0x9000` is not in the test table and
is not touched.

| Step | Action | Expected marker | Notes |
|---|---|---|---|
| 1 | Initial state creation | `nvs: an empty namespace boots blank` | no pre-existing `m4sq*` data |
| 2 | First committed record | `nvs: blank to keys_ready commits` | slot 0 durable |
| 3 | Second-slot persistence | `nvs: keys_ready to provisioned commits` | slot 1 durable |
| 4 | Read-after-commit | `nvs: both slot HMACs verify` and two-slot consistency | both slots present |
| 5 | MCU restart and restoration | `durability: keys_ready survives the reset at counter 1` | `esp_restart()`, second boot |
| 6 | Corruption fallback | `nvs: a bad newest MAC falls back to the older valid slot` | test-only slot rewrite |
| 7 | Invalid HMAC rejection | `nvs: two bad MACs resolve to blank, not a trusted state` | never a trusted state |
| 8 | Failed commit handling | `nvs: a refused backend write returns FAIL` | no silent success |
| 9 | Previous valid slot retention | adoption repair and lifecycle markers | previous valid state must survive a failed update |
| 10 | Physical power interruption | `power:` markers plus the cut log | real fixture, separate result |

The key acceptance result is step 9: the previous valid state survives a
failed update and the next boot never accepts a partially written or invalid
record. Step 10 is a separate instrument. The in-application hook proves the
ordering rule only; it is not a physical cut.

H2 acceptance is not met until all of the following are recorded:

- actual NVS persistence;
- two-slot recovery;
- authenticated record verification;
- restart durability;
- a physical interruption result.

The public H1 qualification root means this shows HMAC integration and storage
integrity mechanics, not production authentication against an attacker.

## 3. H3 real OTA observation sequence

Target: `test_apps/m4_ota_port_qualification`, dedicated layout, read-only.

First establish actual reads, before any crafted case:

| Read | Expected marker |
|---|---|
| Both otadata sectors | `OTA-Q: OTADATA-PART` and both `SLOT0`/`SLOT1` lines |
| `ota_0` descriptor | `OTA-Q: SLOT0 ... desc=1` |
| `ota_1` descriptor | `OTA-Q: SLOT1 ... desc=1` |
| Running application partition | `OTA-Q: ACTIVE-SLOT` matching the flashed slot |

Then stage the ten crafted cases with `tools/m4_ota_qual_cases.py --write` and
record the observed classification for each:

1. empty otadata;
2. valid metadata and sequence;
3. invalid CRC;
4. two populated slots;
5. `PENDING_VERIFY`;
6. missing image;
7. invalid descriptor;
8. invalid checksum;
9. invalid signature;
10. unsupported state, fail closed.

Keep three verification results distinct:

| Verification | What it proves | Board A |
|---|---|---|
| OTA metadata CRC | metadata integrity | testable |
| Image checksum and descriptor | image structural integrity | testable |
| Secure Boot signature verification | Publisher authenticity | **BLOCKED** |

The third row cannot be demonstrated on Board A while Secure Boot is disabled.
It needs a different sacrificial board with Secure Boot v2 enabled and a test
key enrolled. A descriptor or checksum rejection is not a signature result.

H3 acceptance is not met until all of the following are recorded:

- actual OTA metadata reading;
- both image descriptors;
- CRC and integrity rejection;
- correct running-slot identification;
- signature enforcement on a Secure Boot v2-enabled target.

## 4. H4 and H5

H4 continues separately. Board A's HMAC result uses the public qualification
root and cannot establish production `D_ROOT` confidentiality. Production-root
qualification needs a different hardware target.

H5 continues separately through DS parameter conversion, RSA representation,
error handling and software verification. Hardware-backed signing still
depends on `KEY3`.

## 5. Evidence layout

```
logs/m4/h2/<date>-<board-tag>/
  README.md            status, board tag, build hash, operator, witness
  transcript.txt       full serial capture, restricted
  transcript-redacted.txt
  results.json         machine-readable step verdicts
  power-cut.txt        fixture log for step 10

logs/m4/h3/<date>-<board-tag>/
  README.md            status, board tag, build hash, operator, witness
  transcript.txt       full serial capture, restricted
  transcript-redacted.txt
  results.json         read and case verdicts
  secure-boot.txt      target state and signature result, or BLOCKED reason
```

Public evidence is the redacted transcript and the machine-readable verdicts.
It must state the board identity as redacted and must not claim a result that
the restricted record does not support.

## 6. Blockers

- No hardware step is authorised by this repository, a host gate or CI.
- H2 step 10 is operator-observed only; no independent witness attended, and
  the SoC reset reason cannot distinguish a rail cut from an EN reset.
- Board A has Secure Boot disabled, so H3 signature enforcement is `BLOCKED`.
  `docs/M4-I3-H3B-RUN-PACK.md` defines the separate sacrificial Secure Boot v2
  target and the ephemeral key lifecycle, but no burn is authorised.
- Board A has no `data/ota` partition, so the six pre-boot cases cannot run
  there. `docs/M4-I3-H3A-RUN-PACK.md` defines the sacrificial OTA-capable
  target, the verified backup and the per-case authorisation.
- Board A's `KEY2` root prevents H4 production-root qualification.
- Gate 3 remains `BLOCKED`. Do not tag M4 as complete. H2/H3 hardware
  acceptance and 3B to 3E remain outstanding.
