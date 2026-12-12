# M4-I3 hardware qualification procedure

Status: **PROPOSED, NOT EXECUTED**. This procedure qualifies the M4-I3 device
package on hardware. It is separate from the accepted M4-I3 host milestones.
Compilation and host fixtures are not hardware qualification.

Authority: [`M4-PROVISIONING.md`](M4-PROVISIONING.md) is the design authority.
[`M4-I3-DEVICE-PACKAGES.md`](M4-I3-DEVICE-PACKAGES.md) fixes the interfaces.
[`M4-I3-DSIGN-SEQUENCE.md`](M4-I3-DSIGN-SEQUENCE.md) records the adopted
`D_SIGN` and `KEY3` decision. The normative order is design revision 2,
section 13 of the authority document.
[`M4-I3-REPLICA-IMAGE.md`](M4-I3-REPLICA-IMAGE.md) fixes the Option A replica
rule. The model package stays revision 2 and is not changed by this procedure.

## 1. Board and key policy

- Every burn runs on one or more **sacrificial ESP32-S3** boards, never on the
  only working board. Dedicated units are reserved for the destructive gates.
  A programmed eFuse cannot be returned to blank, so independent terminal
  failure scenarios need separate boards.
- Gate 3 uses **test** `D_ROOT`, test DS HMAC material and test Secure Boot
  digest keys. Production `D_ROOT`, production `P_MFG` and production Secure
  Boot digests are never burned or used under this procedure.
- The working board `/dev/ttyACM0` may be used read-only for Gate 1 and Gate 2.
  It must not enter Gate 3 or Gate 4.
- Read-only intake is a separate permission from a burn. It allows connecting
  and powering one named board to read chip identity, flash identity and eFuse
  fields and to capture read-only snapshots. It never allows a flash write, an
  eFuse write, key provisioning, a bootloader change or an OTA. The
  irreversible-step authorization below is required before the first write.
- Two operators authorise every irreversible step. The authorisation names the
  board serial, the field and the intended value before the burn.
- One serial tool at a time. `espefuse` and `esptool` v4.12.0 under ESP-IDF
  5.4.4.
- Every burn is logged before and after, with a raw readback.

## 2. Verdict and evidence model

| Verdict | Used when |
|---|---|
| `PASS` | The test met every expected value or behaviour on the named board. |
| `FAIL` | A present input, value or behaviour was wrong, or an irreversible step produced an unexpected field. |
| `BLOCKED` | A required board, key, tool, image, instrument or authorisation was missing. No irreversible step ran. |
| `SKIPPED` | The test does not apply to this board or profile, and the reason is recorded. Never used for a missing input. |

Every test retains:

- the serial log with timestamps;
- the full `espefuse summary` and the raw `SECURE_VERSION` field before and
  after;
- the SHA-256 of every image, package, manifest and chain;
- the manifest signature, `D_ID` and the challenge transcript;
- the operator authorisation record;
- the board serial, chip revision, flash size and MAC;
- the verdict table and any recovery action.

A `FAIL` or `BLOCKED` stops the milestone. A `SKIPPED` is allowed only with a
written reason and does not count as a pass.

## 3. Gate 1: pre-burn qualification

No burns. Read-only. The board may be the working board.

| ID | Test | `PASS` | `FAIL` | `BLOCKED` | Evidence |
|---|---|---|---|---|---|
| HQ-1.1 | Tool versions | `idf.py --version` is 5.4.4, `esptool.py version` is v4.12.0, `espefuse.py version` matches, Python is pinned | A version differs | A tool is missing | Version transcript |
| HQ-1.2 | Binary hashes | Bootloader, partition table, firmware images, model package and manifest match their recorded SHA-256 | A hash differs | An artifact is missing | Hash table |
| HQ-1.3 | Manifest and chain signatures | `P_REL` verifies over the canonical manifest, `P_ROOT` chain verifies, `D_ID` is the truncated `D_SIGN` digest | A signature, chain generation or `D_ID` is wrong | A key, chain or manifest is missing | Verify transcript |
| HQ-1.4 | Partition table | OTA slots, `m4keys`, `m4ds` and model partition match the manifest, no overlap, sizes within flash | A range overlaps or a size is wrong | The table or map is missing | Partition dump |
| HQ-1.5 | eFuse preflight | `SECURE_VERSION` is raw `0x0000`, test targets are blank, `BLK10` is zero, `RD_DIS` bit 38 is 0, `WR_DIS` bit 29 is 0, `WR_DIS` bit 18 is 0, `KEY5` is blank. `BLOCK_KEY3` is blank, `KEY_PURPOSE_3` is `USER` (0), `RD_DIS` bit 35 is 0, `WR_DIS` bit 26 is 0, `WR_DIS.KEY_PURPOSE_3` bit 11 is 0 and `WR_DIS.RD_DIS` bit 0 is 0 | A field is already burned or inconsistent, or `KEY3` is not writable and readable | A field cannot be read | eFuse summary |
| HQ-1.6 | Operator authorisation | Two named operators, board serial, field list and batch ID recorded | An authorisation is missing or names another board | No authorisation | Signed authorisation |
| HQ-1.7 | Board identity | Chip family `esp32s3`, revision inside the manifest range, flash size and MAC match | A value differs | A value cannot be read | Identity transcript |
| HQ-1.8 | No-burn proof | The log contains only read commands and no `espefuse burn` or write command | A write command appears | The log is missing | Command log |

Gate 1 exits `PASS` only when HQ-1.1 to HQ-1.8 are `PASS`.

## 4. Gate 2: cryptographic qualification (host)

No eFuse write and no eFuse key. Every test runs in software on the development
target or host with test material held in RAM. This gate proves the algorithms,
the encodings and the record logic. It does not prove the HMAC peripheral, the
DS peripheral or a burned key; those are Gate 3.

| ID | Test | `PASS` | `FAIL` | `BLOCKED` | Evidence |
|---|---|---|---|---|---|
| HQ-2.1 | Software HMAC KAT | A RAM `D_ROOT` test value derives `K_wrap`, `K_floor` and `K_state` through a software HMAC-SHA256 implementation that matches RFC 4231 vectors 1 to 7; the three labels are separated; a wrong key or label fails; the explicit key buffer is wiped | A derived value differs, a vector fails, the labels collide, or the explicit buffer survives | The software HMAC backend is absent | `host/m4_hq21_probe.c` transcript |
| HQ-2.2 | `D_UNWRAP` seal and unseal | Software AES-256-GCM seal then unseal returns the test key; tag tamper fails; nonce reuse is refused; `blob_sha256` covers the zero padding | A tamper is accepted, a nonce repeats, or the padding is unhashed | AES-GCM or TRNG is absent | Seal transcript |
| HQ-2.3 | RSA software profile | A software RSA-3072 key produces RSASSA-PKCS1-v1_5 SHA-256 signatures; a reference vector verifies; wrong padding, wrong digest and wrong key fail; no DS peripheral is used | A vector fails or a bad signature verifies | The software RSA backend is absent | Sign/verify transcript |
| HQ-2.4 | Package authentication | Revision 2 signed metadata verifies before any DEK unwrap; a bad signature is rejected with no unwrap; a tampered ciphertext, tag or truncated payload is rejected after unwrap and a tag check but before plaintext release; a late tamper after earlier tiles were authenticated returns no plaintext and the device loader wipes the partial buffer; a wrong device key fails; no plaintext reaches the loader on any failure | A bad package is accepted, an unauthorised DEK unwrap occurs, or unauthenticated plaintext is released | The packer, ordering probe or key is absent | `tools/m4_hq24.py` and `host/secure_probe.c` transcripts |
| HQ-2.5 | Device identity, software | `D_ID = SHA-256(D_SIGN public PEM)[:16]`; the `m4/id-challenge/v1` transcript verifies with a software key; a replay or substituted `D_ID` fails | A replay or substitution is accepted | The challenge fixture is absent | Challenge transcript |
| HQ-2.6 | State and generation records | Software HMAC verifies, replay is refused, counter and `prev_hash` behave, power-loss injection recovers | A stale record is accepted | The record fixture is absent | Record transcript |
| HQ-2.7 | Raw `SECURE_VERSION` | The 16-bit field is read and decoded; a non-prefix fixture is detected and refused | A non-prefix value is used as a count | The raw read is unavailable | Field dump |

Gate 2 exits `PASS` only when HQ-2.1 to HQ-2.7 are `PASS`. A DS-peripheral,
HMAC-peripheral or burned-key test in this gate is a procedure error, not a
pass.

The evidence runner is `tools/m4_gate2_runner.py`. It runs the seven tests,
records the commit, worktree state, toolchain versions, command lines, log
hashes and artifact hashes, and writes `run.json` under
`logs/m4/gate2/<commit>/`. The host gate `make check-m4-gate2` runs the same
runner into `build/`, checks the record structure, and proves the verifier
rejects a missing test, a changed verdict, a changed artifact hash, a changed
runner hash, a wrong schema and a changed overall verdict.

Reproduce a committed record from a clean checkout with:

```
python3 tools/m4_gate2_runner.py --from-clean \
    --verify logs/m4/gate2/<commit>/run.json
```

The runner fails when an expected test is absent, a marker is missing, a
command fails, a declared artifact cannot be hashed or a dependency such as
`cryptography` is absent (`BLOCKED`). A prose summary that seven tests passed is
not evidence.

Two limits are explicit. The HQ-2.1 wipe check proves that the explicit target
buffer of the wipe routine is cleared. It does not prove that compiler
temporaries, registers or stack copies are erased, and that stronger claim is
not made. The HQ-2.4 order is signature, then DEK unwrap, then tag check, then
plaintext release. Unwrapping the DEK before the tag is expected because the tag
key is derived from the DEK; the requirement is that no unauthenticated
plaintext reaches the loader, not that the DEK is unwrapped last.

## 5. Gate 3: disposable-board provisioning

Destructive. Sacrificial board only. Test keys only. Every burn is logged before
and after and read back raw. The station burns the test `D_ROOT` into `KEY2`.
Board A scope note, 2026-12-11: Board A already has a test HMAC root in `KEY2`
under Decision 2, so `HQ-3.2` is a read-only verification there. That root is
the public qualification KAT vector `0x00..0x1f` from `m4q_test_key.h`, not the
custody fixture `d_root.bin`; see section 7.1. A blank sacrificial board still
performs the burn. The verified provisioning firmware
burns the test DS HMAC key into `KEY3` at
HQ-3.10, after Secure Boot is enabled. The station must not burn `KEY3` or
`WR_DIS.RD_DIS` before that point.

Gate 3 does not start until the readiness review in
[`M4-I3-GATE3-READINESS.md`](M4-I3-GATE3-READINESS.md) reads `Decision: READY`.
That review records board allocation, operators, test keys, the power-cut
fixture, each starting state, the field-by-field change matrix, the failure
policy, build provenance and per-step authorization. It is a precondition, not
part of the gate result, and it does not authorise a burn by itself.
`make check-m4-gate3-readiness` checks the review and keeps the decision at
`NOT READY` until the review is actually held.

Expected eFuse state after this gate, before retirement:

| Field | Expected |
|---|---|
| `SECURE_VERSION` | raw `0x0000`, `G = 0` |
| `BLOCK_KEY2` (`D_ROOT`) | test value, read and write protected |
| `BLOCK_KEY3` (DS HMAC) | blank when the station finishes; burned, read-protected and write-protected by the verified provisioning firmware at HQ-3.10 |
| `RD_DIS.BLOCK_KEY3` | `0` before HQ-3.10; `1` after |
| `WR_DIS.BLOCK_KEY3` (bit 26) | `0` before HQ-3.10; `1` after |
| `WR_DIS.KEY_PURPOSE_3` (bit 11) | `0` before HQ-3.10; `1` after |
| `WR_DIS.RD_DIS` (bit 0) | `0` before HQ-3.10; `1` after the firmware freezes the read-disable map |
| `BLOCK_KEY0` (`P_SB_ACTIVE` digest) | test digest, write protected, read per design |
| `BLOCK_KEY4` (`P_SB_STANDBY` digest) | test digest, write protected, read per design |
| `SECURE_BOOT_EN` | `1` |
| `KEY5` / `BLOCK_KEY5` | blank |
| `EFUSE_BLK10` / `BLOCK_SYS_DATA2` | zero |
| `RD_DIS` bit 38 | `0` |
| `WR_DIS` bit 29 | `0` |
| `WR_DIS` bit 18 | `0` |
| `WR_DIS` bit 28 | `0` |

| ID | Test | `PASS` | `FAIL` | `BLOCKED` | Evidence |
|---|---|---|---|---|---|
| HQ-3.1 | Pre-burn re-check | HQ-1.5 and HQ-1.7 repeat correctly on the sacrificial board | A field differs | The board or readback is missing | eFuse summary |
| HQ-3.2 | `D_ROOT` burn | The test `D_ROOT` burns into `KEY2`, reads back equal, gets purpose `HMAC_UP`, is read protected and write protected, and its plaintext never appears in a log | A readback differs or a plaintext appears | A key, purpose or tool is missing | Burn log |
| HQ-3.3 | Secure Boot digests | Test `P_SB_ACTIVE` and `P_SB_STANDBY` digests burn, are write protected, and `SECURE_BOOT_EN` sets | A digest differs or protection fails | A digest or tool is missing | Burn log |
| HQ-3.4 | Replica image gate | The inactive image is the production application, `app_desc.secure_version` is exactly `G_target`, its hash equals the active build, and a higher-SV image is refused | A different image, a higher SV or a second application is present | The image or descriptor is missing | Image hash and descriptor |
| HQ-3.5 | Flash and partition encryption | Flash encryption enables, `m4keys` and `m4ds` writes use the encrypted path, readback decrypts | A plaintext write or a bad readback | Encryption is unavailable | Partition read log |
| HQ-3.6 | Identity and state | Seal `D_UNWRAP`, complete HQ-3.10 for `D_SIGN`, `keys_ready` is durable, identity exports, the station signs, `provisioned` and `production_pending` are durable | A key is regenerated or a state is wrong | A key or NVS partition is missing | State trace |
| HQ-3.7 | First retirement | Production self-test passes, the generation record stages, `G` advances to 1 through the OTA lifecycle, the image marks valid, `production_active` is durable | `G` does not advance or a step is out of order | The image or record is missing | Transition trace |
| HQ-3.8 | eFuse readback matrix | Every field matches the table above, including `KEY3` purpose 7, `RD_DIS.BLOCK_KEY3 = 1`, `WR_DIS.BLOCK_KEY3 = 1`, `WR_DIS.KEY_PURPOSE_3 = 1` and `WR_DIS.RD_DIS = 1`, plus `SECURE_VERSION` raw `0x0001` after retirement | A field differs or a `KEY3` protection bit is 0 | A field cannot be read | Full summary |
| HQ-3.9 | HMAC peripheral KAT | With the burned test `KEY2`, `K_wrap`, `K_floor` and `K_state` match the KATs through the HMAC peripheral, not a software fallback | A derived value differs or the software path is used | The HMAC peripheral or `KEY2` is absent | Peripheral KAT |
| HQ-3.10 | Device `D_SIGN` and `KEY3` | The verified provisioning firmware generates the RSA-3072 key and DS HMAC key, encrypts the parameters, writes and verifies `m4ds` and `dsign_pending`, burns `KEY3` as purpose 7, read-disables and write-disables it, burns `WR_DIS.RD_DIS`, and signs the self-test through the DS peripheral | A plaintext key leaves the device, the durable order is reversed, a protection bit stays 0, the DS signature fails, or `keys_ready` is written before all checks | The DS peripheral, TRNG or verified firmware is absent | Burn log and DS transcript |
| HQ-3.11 | `KEY3` power-loss and partial burn | The 13.6 matrix is exercised at each named point: resets before the burn recover with a blank `KEY3`; a reset after the burn either resumes through the DS self-test or quarantines; a non-empty, partly protected `KEY3` is never shipped; `dsign_pending` and `dsign_fault` verify | A reset regenerates a committed identity, a partial `KEY3` is shipped, or a terminal state is retried | The cut fixture, readback or sacrificial board is absent | Recovery trace and raw field dump |

HQ-3.4 is the named gate from
[`M4-I3-REPLICA-IMAGE.md`](M4-I3-REPLICA-IMAGE.md). It is not satisfied by a
bootable image alone. The image must be the same production build and must not
carry a higher `SECURE_VERSION`.

HQ-3.9 is the only HMAC-peripheral qualification. HQ-3.10 is the only
DS-peripheral qualification and the only `KEY3` burn. Both are Gate 3 because
they need a burned test key on the sacrificial board. A host-only test cannot
satisfy them. HQ-3.11 is the only power-loss and partial-burn qualification for
`KEY3`. HQ-3.8 is the final readback matrix: its `KEY3` and `WR_DIS.RD_DIS`
checks are evaluated after HQ-3.10 and HQ-3.11 complete, even though HQ-3.8 has
the lower number. The `KEY3` order is fixed by design revision 2, section 13.
The gate stays `BLOCKED` until it is executed on the sacrificial board.

Expected eFuse state after HQ-3.7:

| Field | Expected |
|---|---|
| `SECURE_VERSION` | raw `0x0001`, `G = 1` |
| Key blocks and `SECURE_BOOT_EN` | as above |
| `BLOCK_KEY3`, `RD_DIS.BLOCK_KEY3` and `WR_DIS.BLOCK_KEY3` | burned and protected by HQ-3.10 |
| `WR_DIS.KEY_PURPOSE_3` | `1` after HQ-3.10 |
| `WR_DIS.RD_DIS` | `1` after HQ-3.10 |
| `KEY5` | blank |
| `EFUSE_BLK10` | zero |
| `RD_DIS` bit 38, `WR_DIS` bit 29, `WR_DIS` bit 18, `WR_DIS` bit 28 | `0` |

Gate 3 exits `PASS` only when HQ-3.1 to HQ-3.11 are `PASS`.

## 6. Gate 4: lifecycle and model-loading qualification

Destructive and time-consuming. Sacrificial board only. Each test starts from a
recorded known state and records the recovery path.

Gate 4 has three parts. Gate 4A is model loading, HQ-4.10 to HQ-4.14. Gate 4B is
the OTA and rollback lifecycle, HQ-4.1 to HQ-4.7 and HQ-4.9. Gate 4C is the
terminal `KEY5` decommission, HQ-4.8 and HQ-4.9. Gate 4A runs after Gate 3 on a
provisioned sacrificial board. Gate 4C runs last and is not a reset or recovery
mechanism.

| ID | Test | `PASS` | `FAIL` | `BLOCKED` | Evidence |
|---|---|---|---|---|---|
| HQ-4.1 | OTA rollback | A lower-SV image is rejected; a same-generation image can be selected; the bootloader logs the rejection | A lower-SV image boots | The image or bootloader log is missing | Boot log |
| HQ-4.2 | Power interruption | A cut before, during and after each record write and burn recovers per section 5.1.1 and 6.2.3 | `G` drops, the identity regenerates, or no slot boots | The cut fixture is missing | Recovery trace |
| HQ-4.3 | Generation advances | `G` advances 0 to 1 to 2 with `C(G)`, the model interval and the release-key generation in step | An advance skips, reverses or accepts a model below `C` | A staged image or record is missing | Advance matrix |
| HQ-4.4 | NVS recovery | Both state slots corrupt, the device uses `C`, refuses a model below `C`, and does not re-enable provisioning | Provisioning is re-enabled or a low model loads | The corruption fixture is missing | Recovery trace |
| HQ-4.5 | Provisioning retirement | At `G >= 1`, the SV0 image cannot run, unwrap, sign or provision; it reselects the production slot only when its SV is at least `G` | The SV0 image performs a key or provisioning operation | The image or readback is missing | Operation log |
| HQ-4.6 | Exact-generation replica boot | The inactive exact-generation image boots at `G_target`; the raw `SECURE_VERSION` readback does not rise above `G_target`; the image refuses keys, model load, signing and provisioning | `G` rises above the target or the replica performs a protected operation | The replica or readback is missing | Field dump and operation log |
| HQ-4.7 | Flash restoration | A known image restores, no eFuse rollback occurs, and the device boots only at `G` | An eFuse value drops or an image below `G` boots | The restore image is missing | Restore log |
| HQ-4.8 | `KEY5` decommission | The marker writes, `WR_DIS.BLOCK_KEY5` freezes, the terminal advance reaches `G = 16`, and `m4keys`, `m4ds`, NVS and models erase in order | The marker is partial without quarantine, or a key survives | `KEY5` is unavailable or the capability gate is false | Decommission trace |
| HQ-4.9 | Lock constraints | `WR_DIS` bit 18 stays 0, bit 28 is 1 only after decommission, `RD_DIS` bit 37 stays 0, `BLK10` stays zero | A forbidden bit is burned | A field cannot be read | Full summary |
| HQ-4.10 | Valid encrypted model load | A revision 2 package loads through `D_UNWRAP`, authenticates, decrypts and executes; every recorded hash matches | A valid package is rejected or a hash differs | The package, identity or board is missing | Load log and hash table |
| HQ-4.11 | Modified package and tag | A changed ciphertext, tag or package signature is rejected before any plaintext is released or written to SD | A modified input loads or plaintext reaches storage | The tamper fixture is missing | Load log and SD capture |
| HQ-4.12 | Wrong device or wrong key | A package copied from another device, or a wrong `D_UNWRAP` key, fails without plaintext release | A wrong key or copied package succeeds | The second device or key is missing | Load log |
| HQ-4.13 | Interrupted loading | A cut during read, authentication or decryption leaves no plaintext on SD and recovers on the next boot | Plaintext survives or the device does not recover | The cut fixture is missing | Recovery trace and SD capture |
| HQ-4.14 | Residency and cost | Peak plaintext bytes, integrated byte-us, load time, inference throughput, RAM/PSRAM use and flash/SD overhead are recorded; plaintext is never written to SD | A metric is missing or plaintext is written to SD | The exposure counters or benchmark harness is absent | Exposure report and benchmark |

HQ-4.6 is the lifecycle counterpart of HQ-3.4. It proves that an
exact-generation replica remains eligible without advancing the counter past
the target. A higher-SV replica must fail the planner before any burn.

Expected eFuse state after successful Gate 4C (the terminal decommission). Gate
4A and Gate 4B leave the device below `G = 16`, with no `KEY5` marker:

| Field | Expected |
|---|---|
| `SECURE_VERSION` | raw `0xFFFF`, `G = 16` after the terminal advance |
| `KEY5` / `BLOCK_KEY5` | `M4DECOMMISSIONED` marker, frozen |
| `WR_DIS` bit 28 | `1` after the freeze |
| `WR_DIS` bit 18 | `0` |
| `RD_DIS` bit 37 | `0` |
| `EFUSE_BLK10` | zero |
| `m4keys`, `m4ds`, NVS floor, models | erased |

Gate 4 exits `PASS` only when HQ-4.1 to HQ-4.14 are `PASS`, with any
`SKIPPED` explicitly justified.

## 7. Hardware phase sequence H1 to H7

Gate 1 to Gate 4 are the formal qualification gates. H1 to H7 are the execution
order for the device adapters. They do not replace a gate and they do not
authorise a step. Each phase maps to the gate tests that supply its verdict.

| Phase | Scope | Hardware and authorisation | Gate map |
|---|---|---|---|
| H1 | Entropy and HMAC | `esp_fill_random` health sampling and `esp_hmac_calculate` KAT against the qualification `KEY2`. Read-only when `KEY2` is already a test root; a blank board needs the HQ-3.2 burn. `KEY2` must carry purpose `HMAC_UP` (value 8). | HQ-2.1 software KAT first; HQ-3.2 and HQ-3.9 on silicon |
| H2 | NVS state persistence | Two-slot record writes, MAC verification, commit failure, a cut between the slot write and the commit, namespace isolation and caller callback failures. Needs NVS and flash writes, not eFuse. | HQ-3.6, HQ-4.2, HQ-4.4 |
| H3 | OTA observation | `otadata`, `ota_0` and `ota_1` with both descriptors and image verification. The single-factory Candidate A layout is not sufficient. Signature enforcement is only proved after Secure Boot is enabled. | HQ-4.1, HQ-4.6 |
| H4 | `D_UNWRAP` | Hardware `K_wrap`, AES-256-GCM open, RSA-OAEP unwrap and zeroisation on a provisioned board. | HQ-3.6, HQ-4.10 to HQ-4.13 |
| H5 | `D_SIGN` | The DS peripheral, the `m4_dsign_qual` adapter and the `KEY3` burn sequence. | HQ-3.10, HQ-3.11 |
| H6 | Secure Boot and flash encryption | Digests, `SECURE_BOOT_EN`, the encrypted boot path and the eFuse readback matrix. | HQ-3.3, HQ-3.5, HQ-3.8 |
| H7 | Lifecycle | OTA transition, anti-rollback, generation advance, model load and terminal decommission. | HQ-4.1 to HQ-4.9 |

Ordering constraints:

1. H1 and H2 follow Gate 1 and the software half of Gate 2. H1 is read-only
   only when the board already carries the qualification root.
2. H3 needs a test layout with `otadata`, `ota_0` and `ota_1`. Signed-image
   enforcement is not proved until H6 enables Secure Boot, so H3 observation
   may run earlier and the signature verdict is completed in H6.
3. H4 needs a burned test `D_ROOT` and a committed identity. On Board A the
   burned root is the public KAT vector, not `d_root.bin`, so H4 there must
   name that root explicitly or move to a different board. See section 7.1.
   H5 needs the verified provisioning firmware and the `KEY3` burn.
4. H6 is the destructive Gate 3 block. H7 starts only after H6 passes and the
   production image is signed.
5. H2 and H3 are not evidence for H4, H5 or H6. A host model or a software KAT
   never satisfies a peripheral or burn phase.

Two limits are explicit:

- `KEY2` in this procedure is the qualification test root, not the eventual
  production `D_ROOT`. Passing H1 proves the adapter's behaviour with the
  qualification root. Production qualification must use the finally approved
  root and its actual eFuse mapping.
- HMAC authentication provides integrity and authenticity, not
  confidentiality. The state records are not encrypted just because `K_state`
  authenticates them.

No phase below is executed by this repository, a host gate or CI. Execution
requires the Gate 3 readiness review to read `READY` and each irreversible step
to have named operator authorisation.

### 7.1 H1 result on Board A, 2026-12-11

Verdict: **PASS**, for the entropy health check and the HMAC peripheral
known-answer test. The permanent classification of this evidence is
**`H1_HMAC_QUALIFICATION_ROOT_PASS`**. It is **not**
`H4_PRODUCTION_D_ROOT_PASS`. The distinction must remain in every future
report and every qualification summary. The record is `logs/m4/h1/`, with the
raw transcripts `entropy-probe.txt` and `hmac-probe.txt` and the
machine-readable `results.json`. Board identifiers are redacted from the
public record.

Entropy. The first build failed with `runs_z` near -70 on every sample. The
defect was in the probe, not the silicon: it used the conditional
Wald-Wolfowitz mean `(2n-1)/3` and variance `(16n-29)/90` for a run count that
is actually `1 + Binomial(n-1, 1/2)`. The corrected mean is `(n+1)/2` and the
corrected variance is `(n-1)/4`. The early sample and three window samples then
passed. `host/check_m4_h1_probes.sh` checks the corrected statistic and the
probe entry points so the fix cannot silently regress.

HMAC. `esp_hmac_calculate` used `KEY2` in upstream `HMAC_UP` mode. The 24-byte
domain `m4/provisioning-state/v1` and the 96-byte field vector produced
`K_state = e07762ae...69ed` and tag `9be36954...4ebc`. The station recomputed
the same tag from the burned root, the tag was deterministic across three runs,
the `v2` domain separated, and `HMAC_KEY0` at purpose `USER` was refused. The
`K_state` value also matches the independent KAT written when `KEY2` was
burned.

Root identity. Board A's `KEY2` holds the public qualification KAT vector
`0x00..0x1f`, not the custody fixture `~/.m4-gate3-testkeys/d_root.bin`.
Against that custody fixture the expected tag would be `0b7ae53e...ae6c`,
which does not match the device. `KEY2` is read and write protected, so the
burned value cannot be replaced. H1 therefore qualifies the peripheral and the
derivation against the burned test root; it does not qualify a station custody
root. H4 on Board A must either use the burned KAT root as an explicitly named
test root or move to another board, and H4 stays `BLOCKED` until that choice is
recorded.

H1 does not prove production-root confidentiality or resistance to an attacker
who knows the public KAT root. It does not prove NVS durability or a state
transition (H2), and it does not unblock Gate 3.

#### 7.1.1 H4 capability on Board A

The H1 evidence is not H4 evidence. The permanent capability split is:

| H4 capability | Board A |
|---|---|
| Hardware HMAC operation | `PASS` |
| `K_state` derivation | `PASS` |
| Domain separation | `PASS` |
| Production `D_ROOT` confidentiality | `NOT DEMONSTRATED` |
| Production `K_wrap` derivation | `BLOCKED` |
| Production identity acceptance | `BLOCKED` |

H4 on Board A therefore remains `BLOCKED`. Production-root qualification needs
a different hardware target whose intended root is provisioned through the
approved process. The existing `KEY2` state is not replaced, read, or worked
around.

### 7.2 H2 NVS state persistence

Status: **CLOSED. Hardware PASS on steps 1-9; step 10 conducted and
operator-observed. Implementation frozen.**

Disposition: **`H2_HARDWARE_PASS_WITH_POWER_CUT_ATTRIBUTION_LIMITATION`**.
H2 is closed and `m4_state_port` is frozen. Do not repeat H2 qualification
without a specific new failure or requirement; H2 is no longer a primary
development workstream.

The compile-only `test_apps/m4_state_port` proves the mapping builds. It does
not prove that NVS stores and returns the two authenticated slots. The H2
application is `test_apps/m4_state_port_qualification`. It opens the real
ESP-IDF NVS backend through `components/m4_state_port`, writes and commits both
128-byte slots, reads them back, deliberately corrupts a slot in a test-only
step, exercises a refused backend write and the caller power-loss hook, and
then reboots once. On the second boot it reopens the namespace and checks that
the record and its HMAC survived the reset.

The application writes NVS only, inside its own 64 KiB NVS partition at
`0x110000` in a dedicated test layout. The device's existing NVS at `0x9000` is
absent from that layout and is not touched. It does not write eFuse, an OTA
image or a key. It uses the HMAC peripheral read-only to derive `K_state`. On Board A that key is the qualification KAT root, so this is NVS
qualification, not an H4 production-root result. The two-slot consistency
check requires both slots to be present and both HMACs to verify before the
fallback and repair cases run.

The H1 root is public. H2 using it demonstrates HMAC integration, the
`K_state` derivation contract and storage integrity mechanics. It does not
demonstrate authentication of the production root against an attacker, and it
must never be reported as such.

Two durability results are always reported separately. The `esp_restart()`
boundary proves that the committed record and its HMAC survive a software
reset. A physical power interruption proves the flash and NVS behaviour at an
arbitrary cut point. The in-application hook only proves the ordering rule.
Both results now exist and stay separate. The first board run on 2026-12-12
recorded a PASS `esp_restart()` result on `board-a`. A separate bench image
(`test_apps/m4_power_bench`) then conducted the physical interruption with 21
supply cuts; 8 landed inside a slot write and covered all four record-write
transitions, and in every in-write case no torn record was adopted, the previous
committed state was presented at boot, and the retry committed. The run was a
single-operator observation with no independent witness.

| Test | Expected | Boot |
|---|---|---|
| Empty namespace | `BLANK`, counter 0 | first |
| Blank to `keys_ready` | committed, `slot0` durable | first |
| `keys_ready` readback | state `keys_ready`, counter 1 | first |
| `keys_ready` to `provisioned` | committed, `slot1` durable | first |
| Two-slot consistency | both slots present and both HMACs verify | first |
| Newest slot corrupted | fallback to the older valid slot | first |
| Both slots corrupted | resolve to `BLANK`, never a trusted state | first |
| Adoption after loss | repair to `keys_ready`, counter 1 | first |
| Refused backend write | `FAIL`, no silent commit, state unchanged | first |
| Full lifecycle | `production_pending`, then `production_active` at G=1 | first |
| Record ahead of eFuse | `BLOCKED` at G=0 | first |
| Cut after the slot write | staged, not committed; next boot adopts it | first |
| Namespace isolation | a write in A is invisible in B | first |
| Missing identity / bad digest | refused / `BLOCKED` | first |
| Durability across reset | `keys_ready` and its HMAC survive | second |

The serial transcript ends with `STATE-PORT-QUAL: PASS` only when every first
boot case passed and the second boot revalidated the durable record. The
compile record is `logs/m4/state-port-qual/build-check.json`, produced by
`tools/m4_state_port_qual_build.py --write`. The structural gate is
`host/check_m4_state_port_qual.sh`, run by `make check-m4-state-port-qual`.
Both are host-only and do not claim a hardware result.

To execute H2 on a sacrificial board, verify the full-flash backup, flash the
dedicated `partition-table.bin` at `0x8000` and the application at `0x10000`,
capture both boots at `115200`, and store the transcript under `logs/m4/h2/`
with the board MAC redacted. The existing NVS at `0x9000` stays in place and
unreferenced; restore the full-flash backup afterwards. The procedure is not authorised by this repository, by a host gate or
by CI.

A real power cut is not simulated by the in-application hook. The hook proves
the ordering rule and the recovery path. The physical interruption was
conducted separately on 2026-12-12 with the bench image, and its 21-cut result
is recorded in `logs/m4/h2/2026-12-12-board-a/power-cut.txt`. The hook result is
never reported as the physical cut.

### 7.3 H3 OTA observation

Status: **PARTIAL HARDWARE PASS; PRE-BOOT CASES AND SIGNATURE ENFORCEMENT
OUTSTANDING**.

Read-only observation passed on `board-a` on 2026-12-12: both otadata sectors,
both image descriptors and the running slot were read, and the metadata-CRC,
descriptor and image-checksum cases passed. The empty and lone `PENDING_VERIFY`
pre-boot states were normalised by the bootloader before the application ran,
so they are recorded as deviations, not as observed pre-boot states.
**Signature enforcement on Board A is `BLOCKED`**.

The compile-only `test_apps/m4_ota_port` proves the read-only mapping builds.
It does not prove that a real otadata pair, a real app descriptor and a real
image are classified correctly on a board. The H3 application is
`test_apps/m4_ota_port_qualification`. It uses a dedicated test layout with
`otadata`, `ota_0` and `ota_1` only, so it does not touch the frozen
Candidate A provisioning layout.

The application is strictly read-only. It reads the live partition table, both
otadata entries, both app descriptors and both images through
`components/m4_ota_port`, prints the observed bank, runs the pure
`m4_ota_model` boot decision and reports whether the observed case agrees with
the model. It never calls `esp_ota_set_boot_partition`,
`esp_ota_mark_app_valid`, `esp_ota_write`, `esp_partition_write`,
`esp_partition_erase` or `nvs_set`, and it writes no eFuse. It identifies the
running slot but does not change it.

The two otadata entries live in separate 4 KiB sectors at offsets `0x0000` and
`0x1000`, not in adjacent 32-byte records. The earlier port read them
contiguously; the H3 case probe found that defect and the port and its host
fake were corrected. The CRC covers only `ota_seq` and must use the ESP-IDF
ROM convention (`esp_rom_crc32_le(UINT32_MAX, ...)`), which is not
`zlib.crc32`; the case generator reproduces the ROM bits.

Both corrections are pinned by permanent regressions, not only by behaviour
coverage. `host/m4_ota_port_probe.c` writes a literal 32-byte entry whose CRC
is the pinned ROM known answer and checks that the port accepts it, then writes
the same entry with the ordinary `zlib.crc32` value and checks that the port
rejects it. The probe also pins four ROM CRC vectors and asserts that they
differ from the zlib values. `tools/m4_ota_qual_cases.py` pins the same vectors
in its self-test. `host/test_m4_ota_port_behaviour.sh` requires those named
checks, and `host/check_m4_ota_port.sh` requires the 4 KiB sector constant and
the `esp_rom_crc32_le(UINT32_MAX, ...)` call. A revert to contiguous entries or
to zlib fails the host gates.

The H3-A capture tool discovers the `data/ota` partition from the live table
instead of assuming the IDF default. That matters here: the verified Board A
backup has no otadata partition. Its table places `m4keys` at `0xE000` and
`m4ds` at `0xF000`, while the H3 qualification layout places otadata at
`0x15000`. A read at `0xE000` on Board A would capture the key partition, not
metadata, so staging stays on a sacrificial OTA-capable target.

| Case | Expected observation | Model | Board |
|---|---|---|---|
| Empty otadata | `EMPTY`, counter 0 | initial scan, boot `ota_0` | host-probed |
| Valid metadata / sequence | `POPULATED`, `slot0` valid, seq 1 | boot `ota_0` | host-probed |
| Invalid CRC | `slot1` CRC 0 | never select the bad-CRC entry | host-probed |
| Two populated slots | both present and verified | boot the higher sequence | host-probed |
| `PENDING_VERIFY` | `slot0` pending | entry aborts on the next boot | host-probed |
| Missing image | selected slot erased | do not select the missing image | host-probed |
| Invalid descriptor | `slot1_desc=0` | do not select the corrupt descriptor | host-probed |
| Invalid checksum | `slot1_desc=1`, `slot1_image=0` | do not select the failed image | host-probed |
| Invalid signature | image verification fails | do not select the image | **BLOCKED** |
| Unsupported state | `FAIL-CLOSED`, no selected slot | fail closed | host-probed |

The signature row only becomes a signature verdict when the running
configuration enforces Secure Boot signatures. Board A has Secure Boot
disabled and no eFuse burn is authorised, so on Board A the application prints
`SIGNATURE-ENFORCEMENT not-established` and
`SIGNATURE-VERDICT not-claimed`. The descriptor and checksum rejections are
integrity results, not signature results. Executing the signature row needs a
different sacrificial board that has Secure Boot v2 enabled and a test key
enrolled; that board and the enrolment authorisation do not exist yet.

`test_apps/m4_ota_port_qualification/sdkconfig.secure.defaults` enables Secure
Boot v2 and signed binaries for a build profile check. The signing key is
generated ephemerally at build time outside the repository and is never
committed. The secure record is
`logs/m4/ota-port-qual/build-check-secure.json`. Building the profile does not
prove that a board enforces the signature.

The serial transcript ends with `OTA-Q: PASS` only when every observation case
executed on that boot matches the pure model. The standard compile record is
`logs/m4/ota-port-qual/build-check.json`, produced by
`tools/m4_ota_port_qual_build.py --write`. The structural gate is
`host/check_m4_ota_port_qual.sh`, run by `make check-m4-ota-port-qual`. The
case matrix and otadata images are produced by `tools/m4_ota_qual_cases.py`;
`host/m4_ota_qual_cases_probe.c` lifts each crafted image through the real port
and the pure model so the matrix cannot drift from the implementation.

To execute H3 on a sacrificial board, build and flash the dedicated layout
after the full-flash backup is verified, stage each case with
`tools/m4_ota_qual_cases.py --write`, capture the boot at `115200`, and store
the transcript under `logs/m4/h3/` with the board MAC redacted. The signature
case additionally requires the Secure Boot-capable board described above. This
procedure is not authorised by this repository, by a host gate or by CI.

Host evidence is not hardware acceptance. The first board run on 2026-12-12
observed both otadata sectors, both image descriptors and the running slot on
`board-a`, and passed the metadata-CRC, descriptor and image-checksum cases. It
was a single-operator observation with no independent witness.
H3 signature enforcement remains `BLOCKED` because Secure Boot is disabled on
`board-a`. Secure Boot signature enforcement needs a different sacrificial
board.

### 7.4 H2/H3 hardware qualification milestone

Status: **H2 CLOSED; H3 PARTIAL, SIGNATURE BLOCKED; IMPLEMENTATION FROZEN**.

H2 is closed with disposition
`H2_HARDWARE_PASS_WITH_POWER_CUT_ATTRIBUTION_LIMITATION`; its implementation
stays frozen and is no longer a primary development workstream. H3 remains open
for the pre-boot cases and Secure Boot signature enforcement.

The H2 and H3 adapters are frozen. Do not expand them without a specific
failing requirement found during qualification; such a change gets its own
commit and re-runs the host gates. The execution plan, evidence rules and
acceptance checklists are in `docs/M4-I3-H2-H3-HARDWARE-RUNBOOK.md`.
H2 evidence is under `logs/m4/h2/2026-12-12-board-a/`; H3 evidence is under
`logs/m4/h3/2026-12-12-board-a/`.

H2 and H3 are complete enough to enter hardware qualification. Neither hardware
milestone is complete. The following definition of done is the exit criterion;
every item needs a board transcript recorded independently and reviewed, not a
host result.

| # | Definition of done | H2 | H3 | Current evidence |
|---|---|---|---|---|
| 1 | Real NVS persistence and recovery tested | required | - | `PASS` on board-a 2026-12-12 |
| 2 | Two-slot state integrity verified | required | - | `PASS` on board-a 2026-12-12 |
| 3 | OTA metadata read correctly from actual partitions | - | required | `PASS` on board-a 2026-12-12 |
| 4 | Both OTA image descriptors inspected | - | required | `PASS` on board-a 2026-12-12 |
| 5 | Image integrity checks pass | - | required | `PASS` on board-a 2026-12-12 |
| 6 | Signature enforcement tested on a Secure Boot-enabled target | - | required | `BLOCKED`, no such target |
| 7 | All hardware results independently recorded | required | required | H2/H3 operator-only; no witness |
| 8 | Existing host regression remains green | required | required | `PASS` |

H2 step 10, the physical power interruption, is `CONDUCTED`, operator-observed.
A separate bench image (`test_apps/m4_power_bench`) ran 21 supply cuts on the
bench PSU output switch: 8 landed inside a slot write and covered all four
record-write transitions, and in every in-write case no torn record was adopted,
the previous committed state was presented at boot, and the retry committed.
The H2 `esp_restart()` result is `PASS` and is reported separately in
`logs/m4/h2/2026-12-12-board-a/power-cut.txt`. The rail-cut attribution is
operator-described because the SoC reset reason cannot distinguish a rail cut
from an EN reset, and no witness was present. The H2 run used the public
qualification root, so it does not establish production-root authentication.

H3 observed both otadata sectors, both image descriptors and the running slot,
and passed the metadata-CRC, descriptor and image-checksum cases. Item 6 is
`BLOCKED`, not passed. The empty and `PENDING_VERIFY` pre-boot states were
normalised by the bootloader before the application ran; that is recorded as a
deviation, not as an observed pre-boot state.

Host-side verification of the H4/H5 software increments is green and runs in
public CI. Counts from the committed gates on 2026-12-12:

| Gate | Checks | Scope |
|---|---|---|
| D_UNWRAP | 94 checks, 7 groups | layout, tamper, zeroisation, full-record AES-256-GCM KAT, K_wrap KAT |
| D_SIGN | 84 checks, 6 groups | EMSA encoding, real RSA-3072 verification, durable order, refusals, resume |
| DS parameter | 51 checks | RSA-3072/4096 conversion, boundary, digest, zeroisation |
| H3-A otadata capture | 15 checks | CRC, six pre-boot cases, partition discovery |
| H3-B matrix preparation | 17 checks | four-image transformations, key-path refusal |
| H3 evidence validation | 33 checks | schema, claim guards, sanitisation, legacy pack is INCOMPLETE |

These are Class A functional results on public test material. They do not
satisfy item 6 or item 7, do not change H4.8 or H5.8, and do not grant Gate 3.

The two outstanding H3 runs are prepared but not executed. H3-A has
`docs/M4-I3-H3A-RUN-PACK.md`: authorisation checklist, verified full-flash
backup and restore, six-case staging at the discovered otadata offset, a
pre-boot capture and a post-boot comparison template. H3-B has
`docs/M4-I3-H3B-RUN-PACK.md`: ephemeral key lifecycle, read-only eFuse checks,
the four-variant matrix, a ROM boot transcript template and a key-destruction
attestation. Both packs are preparation only; neither authorises a write, a
burn or a first boot.

The H2 public-root caveat in section 7.2 and the separate reset/power-cut
reporting rule apply to every item. Item 6 needs a different sacrificial board
with Secure Boot v2 enabled and a test key enrolled; Board A cannot satisfy it
and no burn is authorised. Items 1 to 5 need explicit per-step authorisation, a
verified full-flash backup and a sacrificial board.

No M4 completion tag is created by this milestone. Gate 3 remains `BLOCKED`
until the readiness review grants it separately.

## 8. Recovery instructions

| Failure class | Action |
|---|---|
| Gate 1 or Gate 2 `FAIL` | Stop. No burn ran. Fix the artifact or fixture and repeat the whole gate. |
| Partial secret key burn | Do not continue on that board. A partially burned key block is a scrapped board. Record the raw field and quarantine the unit. |
| Partial Secure Boot digest burn | Do not continue. Treat the board as scrapped. Do not attempt a second digest on the same block. |
| Unexpected `SECURE_VERSION` after a burn | Stop. Record the raw 16-bit field. Use the section 5.1 partial-burn rule only if the field is a prefix or the documented non-prefix case. Never lower `G`. |
| Power loss after the burn before the record commit | Follow section 5.1.1. The target firmware completes the commit; do not burn again. |
| Power loss after `production_active` before mark-valid | Follow section 6.2.3 rule 8. The fallback reselects the production image; do not regenerate the identity. |
| NVS loss | Use `C` as the floor. Do not load a model below `C`. Do not re-enable provisioning. |
| Wrong replica SV | Do not advance. Rewrite the inactive slot with the production image stamped exactly `G_target`, then repeat HQ-3.4. |
| `KEY5` partial marker | Follow the WP6 retry-once and quarantine model. Do not attempt a second marker after quarantine. |
| Plaintext found on SD after a load failure | `FAIL`. Wipe the file, record the capture, quarantine the board and repeat HQ-4.11 before any further model test. |
| Copied package fails on the second device | Expected rejection. Verify the `D_UNWRAP` key and manifest; do not copy key material to make it pass. |
| Reset during the `KEY3` burn | Apply the design section 13.6 matrix. If `KEY3` is still unused, clear `dsign_fault` with a signed station command and retry once. If `KEY3` is non-empty and the DS self-test fails, quarantine and scrap. |
| Lost identity after `keys_ready` | `FAIL`. Do not regenerate. `D_SIGN` is permanent under design revision 2; the device is replaced and the ledger records the replacement. |

## 9. Exit criteria

M4-I3 hardware qualification is complete only when:

1. Gate 1, Gate 2, Gate 3 and Gate 4 all report `PASS`.
2. HQ-3.9, HQ-3.10 and HQ-3.11 are `PASS`; no host gate is accepted as HMAC-,
   DS-peripheral or partial-burn qualification.
3. Every irreversible step has a before and after readback.
4. The full eFuse matrix matches section 5 and section 6.
5. No production `D_ROOT`, production `P_MFG`, production Secure Boot digest or
   production board was used.
6. The tag `m4-design-baseline-v1` is unchanged and design revision 2, section
   13 is present.
7. The evidence bundle is retained with the board serial.

Until then, every physical eFuse advance, the `KEY3` burn, the device OTA
transition, the `D_UNWRAP` sealing backend, the `D_SIGN` sealing backend and
every `KEY5` write stay `BLOCKED`.
