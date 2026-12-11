# M4 repo-wide correction record, 2026-12-11

Status: correction record. Grants no authorisation and changes no policy.
Scope: documentation and machine-readable ledgers only. No eFuse, flash, key,
build, commit, tag, or push was performed.

This record closes the contradictions found by rechecking the whole repository
after revision 2 of the M1 to M4 status report. The controlling fact is that
Board A already has `KEY2` burned under Decision 2 at `2026-12-10T11:57:15Z`.

Publication note: the key ceremony record, its errata, the backup waiver and
the signed Phase 1 authorisation are restricted operational records. They
remain in the local record and are not reproduced in the public repository.
The corrections below state what changed without repeating custody details.

## 1. Findings and disposition

| Finding | Location | Disposition |
| --- | --- | --- |
| Status said no eFuse had been burned | `docs/M4-PROVISIONING.md` status block | Corrected by Amendment A3: one qualification-only `KEY2` burn outside the design, with the evidence path. Revision 1 stays byte-identical |
| `ALLOW_EFUSE_RD_DIS=y` was said to be rejected for all of M4 | `docs/M4-PROVISIONING.md` section 3.1.2 | Scoped by Amendment A3 to the production build; the bounded qualification exception is section 13.3 |
| Ceremony status said the rerun was pending and the document had not been run | `docs/M4-SECURE-BOOT-KEY-CEREMONY.md` header and introduction | Not edited: the document is hash-pinned by KCA-1. See `M4-SECURE-BOOT-KEY-CEREMONY-ERRATUM-1.md` |
| Ceremony checks said the board was untouched | `docs/M4-SECURE-BOOT-KEY-CEREMONY.md` sections 4.5, 8, 10 | Erratum 1: the checks mean no burn by the ceremony; the board state is the post-Decision-2 snapshot |
| Factory sequence still listed the `KEY2` burn as a station step | `docs/M4-I3-DSIGN-SEQUENCE.md` section 4 | Board A scope note: step 2 is read-only; steps 6 and 7 treat `KEY2` as already protected (no-op) |
| eFuse matrix preflight expected `KEY2` blank and purpose 0 | `docs/M4-I3-EFUSE-CHANGE-MATRIX.md` sections 1 and 4 | Board A scope note: the matrix is for a blank factory board; the live ledger is `decision-3b-delta.json` |
| Gate 3 readiness used the blank-board matrix without a Board A caveat | `docs/M4-I3-GATE3-READINESS.md` entry criteria | Board A scope note added |
| Qualification procedure said the station burns `KEY2` | `docs/M4-I3-HARDWARE-QUALIFICATION.md` section 5 | Board A scope note: `HQ-3.2` is read-only there; blank boards still burn it |
| Second backup was "outstanding" but not stated as blocking | `docs/M4-DECISION-3B-DELTA.md` sections 1 and 12; `decision-3b-delta.json` | Made a hard 3B entry criterion on 2026-12-11; the operator waived it the same day in `M4-BACKUP-WAIVER-2026-12-11.md`. `3B-BACKUP-1` is `WAIVED`, `blocking: false`, risk accepted |
| Test app README said to authorise the `KEY2` burn | `test_apps/m4_dsign_qualification/README.md` decision points | Corrected: verify `KEY2` read-only; do not burn it again |
| `efuse_modified: false` could be read as a virgin board | `logs/m4/gate3-readiness/dsign-qualification/key-ceremony/ceremony-record.json` | Not edited: signed evidence. Interpreted by erratum 1 as "not modified by this ceremony" |

## 2. What was not changed

- `docs/M4-SECURE-BOOT-KEY-CEREMONY.md`, because KCA-1 and the signed record
  pin its SHA-256 `1c69816d...`.
- `ceremony-record.json`, `kca-1.json`, and their signatures, because they are
  signed evidence.
- `logs/m4/gate3-readiness/efuse-change-matrix.json`, because it is the
  normative blank-board matrix and its checker validates that starting state.
- Any key, digest, backup archive, partition table, build artifact, or source
  file that controls an irreversible path.
- The frozen tag `m4-design-baseline-v1` and milestone `7681495`.

## 3. Evidence references

- `logs/m4/gate3-readiness/dsign-qualification/key2-burn-7ce8b1b047a4.json`
- `logs/m4/gate3-readiness/dsign-qualification/efuse-summary-post-key2.txt`
- `logs/m4/gate3-readiness/dsign-qualification/key-ceremony/kca-1.json`
- `logs/m4/gate3-readiness/dsign-qualification/key-ceremony/ceremony-record.json`
- `logs/m4/gate3-readiness/dsign-qualification/decision-3b-delta.json`
- `docs/M4-SECURE-BOOT-KEY-CEREMONY-ERRATUM-1.md`

## 4. Effect on authorisations

None. Phase 1 remains `READY FOR REVIEW (UNSIGNED)`. Decisions 3B, 3C and 3D
remain unauthorised. The second physical backup was waived by operator
direction on 2026-12-11 and is recorded in
[`M4-BACKUP-WAIVER-2026-12-11.md`](M4-BACKUP-WAIVER-2026-12-11.md); it no
longer blocks 3B. Gate 3 remains `NOT READY`.

## 5. Source-review findings after the revision 2 review

The review of the working tree, `sdkconfig.secure.defaults`, the effective
secure build inputs and the `D_SIGN` implementation found three implementation
issues. This section records the disposition. Host builds and gates were run;
no eFuse, flash, key ceremony, commit, tag or push was performed.

| Finding | Location | Disposition |
| --- | --- | --- |
| RSA keygen and DS HMAC/IV draws used `esp_fill_random()` without enabling the internal entropy source | `components/m4_dsign_qual/m4_dsign_device.c`; `test_apps/m4_dsign_qualification/main/m4q_engine.c` | Fixed: the adapter brackets `m4_dsign_run()` with `bootloader_random_enable()` / `bootloader_random_disable()`; the application brackets stage 5. Both components now require `bootloader_support`. See Amendment A4 section 16.1 |
| The secure build record checked the application `sdkconfig` but not the bootloader configuration where `ALLOW_EFUSE_RD_DIS` acts | `test_apps/m4_dsign_qualification/scripts/build_record.sh` | Fixed: the record requires `CONFIG_SECURE_BOOT`, `CONFIG_SECURE_BOOT_V2_ENABLED`, `CONFIG_SECURE_BOOT_V2_ALLOW_EFUSE_RD_DIS` and `CONFIG_SECURE_FLASH_ENC_ENABLED` in `bootloader/config/sdkconfig.h`, records their values, hashes the file, and refuses otherwise. A tampered-header test proves the refusal. See Amendment A4 section 16.2 |
| The DS signature test had a positive verification and an independent EMSA known-answer, but no negative control | `test_apps/m4_dsign_qualification/main/m4q_engine.c` | Fixed: stage 10 changes one digest bit and requires the same verifier to reject it. See Amendment A4 section 16.3 |

The design remains unchanged: `ALLOW_EFUSE_RD_DIS=y` is still a bounded
qualification exception, and 3D still freezes `WR_DIS.RD_DIS` in the same
campaign. The Phase 1 authorisation is still unsigned and still needs operator
review. Decisions 3B, 3C and 3D remain unauthorised.
