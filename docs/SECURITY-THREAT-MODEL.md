# Confidential model execution: threat model (M0)

Status: design. This document freezes the threat model, the trust boundaries,
the shared-DEK decision and the claims-to-evidence table for the confidential
model execution track. It does not describe shipped behaviour. Nothing here is
a qualification result.

The format that implements this model is in
[`docs/MODEL-PACKAGE-FORMAT.md`](MODEL-PACKAGE-FORMAT.md). The host packer
skeleton is `tools/model_package.py`.

## Research claim

An authenticated model-execution architecture for resource-constrained
microcontrollers that bounds simultaneous plaintext model residency through
internal-memory tile execution under a defined threat model, while quantifying
the resulting inference-performance, memory and energy costs. The architecture
is extended to selective decryption of sparse MoE experts.

The claim is about residency, integrity and distribution. It is not a claim of
confidentiality against arbitrary code execution, physical probing or
unrestricted fault injection.

## Assets

| Asset | Where it lives | Why it matters |
|---|---|---|
| Dense model weights | Package payload, PSRAM, internal SRAM tiles | Publisher IP; the primary protected asset |
| MoE expert weights | Per-expert package ranges, PSRAM, SRAM tiles | Publisher IP and licensing unit |
| Model manifest and roots | `manifest.bin`, flash or SD | Binds identity, version and completeness |
| Package DEK | Wrapped in the envelope, unwrapped in RAM | Decrypts the whole package |
| Device root key | eFuse, read-protected | Derives or protects the device key |
| Firmware-signing keys | Offline HSM, eFuse digest | Authenticate the bootloader and application |
| Model release key (`P_REL`) | Offline release station | Authenticates model packages and release records |
| Prompts, activations, KV cache | PSRAM and internal SRAM | User data, secondary in this track |
| Generated output | Serial, network | User data, secondary in this track |
| Firmware and boot chain | Flash, eFuse digest | Root of trust for the measurement report |

## Trust boundaries

1. **Publisher build and signing environment.** Trusted to build firmware and
   packages. The firmware-signing HSM and the release-key HSM are separate.
   Compromise of one does not grant the other, but compromise of the relevant
   key defeats that role's authenticity for every device.
2. **Provisioning channel.** Trusted to deliver the wrapped DEK to an
   authorised device. The channel is out of scope for this track.
3. **Device boot chain.** Secure Boot v2 and flash encryption are assumed for
   the production configuration. M1 and M2 run with secure boot off, so their
   measured protection is lower than production.
4. **Device runtime.** The application is trusted while it runs. A compromised
   application is outside the residency claim, because it can copy the active
   tile.
5. **Memory.** Internal SRAM is not cached. PSRAM is cached and, with flash
   encryption enabled, is transparently encrypted at rest by hardware. Neither
   is a TEE.

## Adversary capabilities

| Capability | In scope | Notes |
|---|---|---|
| Read external flash or SD offline | Yes | Package ciphertext and envelope must not reveal weights or the DEK |
| Read mapped PSRAM from software after load | Yes | The conventional loader exposes the whole model; the tiled loader exposes one tile |
| Read internal SRAM from software after load | Yes | Bounded residency limits the window, not the access |
| Execute arbitrary code in the application | No | A compromised app can copy tiles and reconstruct the model over time |
| Probe the external memory bus | No | Out of scope; state it in the paper |
| Fault injection or glitching | Partial | Authentication before use and redundant checks raise the bar; unrestricted glitching is out of scope |
| Replay, reorder or substitute blocks | Yes | Bound by AAD, per-tile tags and hierarchical roots |
| Downgrade to an older model | Yes | Enforced by a signed version and a version floor |
| Clone the package to another device | Yes | The envelope restricts who can unwrap the DEK |
| Recover the DEK from a compromised device | Accepted | See the shared-DEK decision |

## Security properties

- **P1 Confidentiality at rest.** An offline reader of the package cannot
  recover weights without the DEK.
- **P2 Bounded residency.** The loader never keeps the complete plaintext model
  in accessible memory at once, and reports the exposure curve.
- **P3 Integrity.** A modified, reordered, substituted or truncated package is
  rejected before plaintext reaches the inference engine.
- **P4 Authenticity.** The package and manifest are signed by the publisher.
- **P5 Device-bound distribution.** Only a device holding the matching private
  key can unwrap the DEK.
- **P6 Version enforcement.** A model below the device's anchored version floor
  is rejected without burning an eFuse per revision. Rollback between anchor
  advances is a documented residual risk, not a claim of continuous freshness.
- **P7 Measurement reporting.** The device can sign a report containing
  firmware hash, manifest hash, model ID, model version and a verifier nonce.

M4 design revision 2 adds P16 in section 13.8 of
[`docs/M4-PROVISIONING.md`](M4-PROVISIONING.md): the `D_SIGN` private key and
its temporary DS HMAC key are generated and sealed by Secure Boot verified
firmware, and the station never holds either.

## Non-properties

- **N1** No protection against arbitrary code execution in the application.
- **N2** No protection against physical bus probing or unrestricted fault
  injection.
- **N3** No guarantee that plaintext is never exposed. The claim is bounded
  simultaneous residency.
- **N4** No per-device confidentiality after provisioning under the baseline
  shared-DEK model.
- **N5** No protection for prompts, activations or outputs beyond the
  transport layer.
- **N6** No hardware TEE, no secure enclave, no fully homomorphic inference.

M4 design revision 2 adds N14 in section 13.8 of
[`docs/M4-PROVISIONING.md`](M4-PROVISIONING.md). There is no in-field `D_SIGN`
rotation and no recovery from lost or corrupt DS parameters, because the burned
`KEY3` cannot be read. A lost or compromised `D_SIGN` means device replacement.
The M4 non-property list continues from N7 to N14 in that document.

## Shared-DEK decision

Baseline: one package generation uses one fresh DEK and one fresh 128-bit
package nonce. Every authorised device receives the same ciphertext and the
same DEK, wrapped per device.

Consequence: a device that extracts its DEK can decrypt the entire package
offline. The envelope is a distribution control, not per-device
confidentiality. This is accepted for the baseline and stated in the paper.

Lifecycle rules:

| Event | DEK | Package nonce | Ciphertext |
|---|---|---|---|
| New package generation | fresh | fresh | new |
| Re-wrap for another authorised device | unchanged | unchanged | unchanged |
| Modified model content | fresh | fresh | new |
| Key rotation after compromise | fresh | fresh | new |

The host packer keeps a persistent ledger of `(dek_sha256, package_nonce)` and
refuses to emit a duplicate. The ledger is a safeguard against operator error,
not a cryptographic control.

M3 extension: selective decryption under the shared DEK. The signed
per-expert entries and the authenticated `MOE1` header form the expert
directory, so the device authenticates one expert without reading the others.
Normal inference decrypts only the routed experts and never holds every
expert in plaintext at once. That is a per-decision property: it does not bound
the cumulative set of experts exposed over a long session. The multi-prompt
study shows the union saturating during the first prompt for the 8-expert,
3-layer checkpoint. This is not cryptographic isolation either: all experts
still share the package DEK, so a compromised running device can reach any
expert the package authorises. Per-expert envelopes, which would isolate
experts cryptographically and support per-expert licensing, were evaluated
and deferred. The synthetic M3 evidence is in
[`docs/ENCRYPTED-MOE.md`](ENCRYPTED-MOE.md).

M4 design: production provisioning and device trust. The design is frozen in
[`docs/M4-PROVISIONING.md`](M4-PROVISIONING.md). It adds an eFuse-backed device
root, at-rest protection for the device unwrap key, an anchored model version
floor and a device-signed measurement report. None of it is implemented yet.

The M4 design also fixes the limit that the earlier sections imply. eFuse read
protection stops offline key extraction. It does not stop firmware from asking
the HMAC or DS peripheral to use the key. Flash encryption protects flash and
PSRAM at rest; while the device runs, the cache decrypts transparently. M4 is
therefore a key-extraction and device-identity milestone, not a runtime
confidentiality or hardware-attestation milestone.

## Key hierarchy

```
firmware-signing key (offline, digest in eFuse)
        |
        +-- signs bootloader and application images

model release key P_REL (offline, certified by P_ROOT)
        |
        +-- signs manifest.bin and release records

package DEK (random per generation)
        |
        +-- HKDF("model-encryption")  --> K_enc_package
        +-- HKDF("model-authentication") --> K_mac_package

device key pair (private key protected by the device)
        |
        +-- wraps the DEK in the envelope
```

The firmware-signing key and `P_REL` are separate keys. Firmware signing is
rooted in eFuse and cannot be delegated by `P_ROOT`. `P_REL` is rooted in
`P_ROOT` and cannot sign a bootable image. A compromise of one does not imply
the other.

`K_enc_package` and `K_mac_package` are derived per package with the package
nonce as salt and the model identity in the info string. The root eFuse key is
not used directly by the AES engine. A derived device key can exist in software
briefly during unwrap, and must be zeroised after the crypto operation.

The M4 design makes this hierarchy concrete: `D_ROOT` in eFuse derives
`K_wrap`, which protects the device unwrap private key at rest, and a separate
DS key signs device reports. The derived key is still visible to running
firmware, which is why the M4 claim stops at key extraction resistance. See
[`docs/M4-PROVISIONING.md`](M4-PROVISIONING.md).

### Device identity lifecycle (M4 revision 2)

M4 revision 2 generates `D_SIGN` on the device. The verified provisioning
firmware creates the RSA-3072 key, draws a temporary 32-byte DS HMAC key,
encrypts its own `esp_ds_p_data_t`, and burns the HMAC key into `KEY3`. The
station and the publisher never hold either secret. There is no per-device DS
HMAC escrow.

This makes `D_ID` permanent for the device lifetime. `D_SIGN` cannot be rotated
and lost or corrupt DS parameters cannot be re-encrypted under the same `KEY3`,
because the HMAC key is read-protected and unrecoverable. A lost or compromised
`D_SIGN` is handled by device replacement and by revoking the old `D_ID` in the
publisher ledger. `D_UNWRAP` rotation remains possible because it uses `K_wrap`
and `device_key_generation`, not `KEY3`. This is a stated device-identity
limitation, not an implementation gap. See design revision 2, section 13, and
[`docs/M4-I3-DSIGN-SEQUENCE.md`](M4-I3-DSIGN-SEQUENCE.md).

## Attack, mitigation and residual risk

| Attack | Mitigation | Residual |
|---|---|---|
| Offline flash or SD read | AES-256-CTR package payload | None if the DEK is not on the device in plaintext |
| Software dump of mapped PSRAM | Tiled execution, plaintext only in internal SRAM | Active tile can be copied by code |
| Block substitution or reorder | AAD binds identity, position and length; per-tile HMAC | None within the format |
| Truncation | Entry and package roots plus declared counts | None within the format |
| Replay of an old package | Signed model version, HMAC-authenticated NVS floor, and the eFuse `SECURE_VERSION` generation `G` with floor `C = G * 1024` | Rollback within the current generation interval is accepted, bounded at 1023 versions while `C <= V_nvs < C + 1024`; a stale floor fails closed; a full device clone is out of scope |
| Restored flash snapshot after decommission | One-way `KEY5` (`BLOCK_KEY5`) marker plus `WR_DIS.BLOCK_KEY5` bit 28 outside flash, and `G=16` so no lower-generation image boots | A marker set early by a physical attacker causes denial of service but exposes no keys or models; physical destruction remains the high-assurance path |
| Tampered manifest | `P_REL` signature | Compromise of `P_REL` |
| Tampered firmware | Secure Boot signature with a `P_SB_ACTIVE` or `P_SB_STANDBY` digest in eFuse | Compromise of both firmware-signing keys |
| Clone to another device | Device-bound envelope | A device with the DEK can re-wrap it |
| AES/RSA_DS contention | Single AES owner; signing outside decode | Attestation can still stall if scheduled badly |
| Reset or partial burn during the `KEY3` write | Durable `m4ds` and `dsign_pending`, DS self-test, one-way protection completion, quarantine | A partly burned block cannot be reused; the unit is scrapped |
| Lost or compromised `D_SIGN` | Device replacement and ledger revocation of the old `D_ID` | No in-field rotation or recovery under the burned `KEY3` |
| Fault injection | Authenticate before use, constant-time compare, redundant check | Unrestricted glitching is out of scope |

## Exposure measurement model

Sampling only at tile boundaries can miss temporary copies. The runtime
instruments these events and timestamps them:

```
buffer_allocated
  -> authentication_started
  -> authentication_passed
  -> decryption_started
  -> decryption_completed
  -> kernel_consumed
  -> wipe_completed
```

Two quantities are reported separately:

- **Logical plaintext exposure:** distinct model bytes currently accessible.
  This is the security metric and is capped at the model size.
- **Physical plaintext footprint:** all bytes occupied by plaintext copies,
  including duplicates, padding and temporary buffers. This is the memory
  metric and can exceed the model size.

Derived metrics:

| Metric | Definition |
|---|---|
| `P_peak` | Maximum logical bytes resident at any instant |
| `E` | Integral of logical bytes over time, in byte-milliseconds |
| `E_token` | `E` normalized per generated token |
| Tile residency | Maximum and mean time a tile stays accessible. Median and p95 need per-tile sample storage and are not instrumented in M2 |
| Distinct bytes | Union of model bytes ever exposed, capped at model size |
| Total decrypted bytes | Sum of every decryption, including repeats |

Tiled execution decrypts the same bytes many times per token. Total decrypted
bytes measures crypto work; distinct bytes measures exposure. Conflating them
hides the trade-off.

The M2 implementation and the measured 4/8/16/32 KiB curve are in
[`docs/BOUNDED-TILE-EXECUTION.md`](BOUNDED-TILE-EXECUTION.md).

## Claims-to-evidence table

| Claim | Mechanism | Evidence | Milestone |
|---|---|---|---|
| P1 Confidentiality at rest | AES-256-CTR, per-package key | Offline package analysis and test vectors | M1 |
| P2 Bounded residency | Internal-SRAM tile pipeline | Exposure curve across full, cache and tiled strategies | M2 |
| P3 Integrity | AAD, per-tile HMAC, hierarchical roots | Tamper, reorder, substitute and truncate tests | M1b |
| P4 Authenticity | `P_REL` RSA-3072 signature | Signature verification and rejection tests | M1b |
| P5 Device binding | RSA-OAEP envelope | Unwrap with the matching key only | M1c |
| P6 Version enforcement | Signed version, HMAC-authenticated NVS floor, eFuse `SECURE_VERSION` generation `G` and floor `C = G * 1024` | M4 design: downgrade rejection below `C`; the accepted rollback window is stated and bounded at 1023 versions under the maintained invariant, with a 16384 model-version cap. A stale floor fails closed, a record ahead of `G` is rejected, the minimum release generation is `G`, and a staged generation advance completes after power loss. Implementation and hardware evidence pending | M4 |
| P7 Measurement report | RSA_DS signature over measured fields | M4 design: verifier checks a fresh nonce and a pinned device key. Implementation pending; this is a device-signed report, not vendor attestation | M4 |
| MoE selectivity | Signed per-expert ranges and roots, selective decryption under the shared DEK | Only routed experts are read and decrypted per routing decision; the cumulative union can saturate; synthetic and real hardware proof | M3 |

## Out of scope

- Arbitrary code execution in the application.
- Physical bus probing, decapsulation and unrestricted fault injection.
- Per-device confidentiality under the baseline shared-DEK model.
- Prompt, activation and output confidentiality beyond transport encryption.
- Fully homomorphic or multi-party inference.
- Training, fine-tuning and model conversion changes.

## Version freshness policy

Integrity and freshness are different properties. An HMAC over an NVS record
proves that the record was written by a holder of the key and has not been
modified. It does not prove that the record is the newest one. An attacker who
captures an older record together with its valid HMAC can restore both, and
verification will still succeed.

The version policy therefore uses three mechanisms with different jobs:

| Mechanism | Proves | Does not prove |
|---|---|---|
| NVS floor plus HMAC | The record was written by the device and not modified | The record is the newest one |
| eFuse `SECURE_VERSION` generation `G` | A non-rollbackable lower bound `C = G * 1024` | Per-model freshness between generation advances |
| Signed model manifest | The publisher authorised this model and version | The device has not already seen a newer model |
| Combination | Rollback protection up to the anchored generation and floor | Freshness between generation advances |

`SECURE_VERSION` is shared with ESP-IDF application anti-rollback. That is a
deliberate coupling, not a separate model counter. The bootloader accepts an
application only when its `secure_version` is at least `G`, and the production
image burns the retirement generation `G=1` when it passes its acceptance
checks. Advancing `G` therefore requires a firmware release built with the
matching `SECURE_VERSION` and a model at or above `C(G)`. The model floor and
the firmware anti-rollback level move together.

Decision: the generation advances only at security boundaries, not on every
model release. The device accepts a rollback window between advances. Within
that window, the NVS floor plus HMAC detects unauthorised modification and
casual replay, but an attacker who can restore a complete older NVS record can
roll the model back to a version at or above `C(G)`. M4 keeps the floor at the
base of the current 1024-version interval, so the worst-case rollback is at most
1023 model versions while `C <= V_nvs < C + 1024`. If the NVS record claims a
floor at or above `C + 1024`, the device reports `anchor_stale` and fails
closed: it does not load a model, run inference or accept an update. A record
whose `security_generation` is above `G` is a future record and is rejected; a
record below `G` is an older snapshot and the eFuse floor wins. The minimum
accepted `P_REL` generation is `R(G) = G`, so a replayed NVS snapshot cannot
lower it. The M4 profile caps `model_version` at 16384.

The first advance, `G=0 -> 1`, is consumed by the production retirement
transition, so the production model namespace starts at 1024. The 16-step field
raises the floor in 16 steps of 1024 versions; the top interval is truncated by
the 16384 cap. Keeping a 32768 cap would require 32 advances, which the 16-bit
field cannot provide. External monotonic hardware is the only way to keep both
the 1023-version window and a larger cap. This is an explicit residual risk,
not full anti-rollback protection.

If a deployment cannot accept that window, the generation must advance with
every model release. That is a deployment policy, not a format requirement, and
it consumes one of the 16 steps. A per-release policy is not sustainable for a
long model history. The paper must state which policy was measured.

M4 refinement: the anchor is `SECURE_VERSION` in `EFUSE_BLK0` bits 142..157, a
16-bit unary counter read as a popcount. A non-prefix partial burn is not treated
as a popcount; the device completes the prefix to at least the highest-bit lower
bound or fails closed. `EFUSE_BLK0` uses `None` coding and supports repeated
writes; `EFUSE_BLK1` to `EFUSE_BLK10` use Reed-Solomon coding and cannot hold a
repeatedly advanced anchor, so the earlier `BLOCK_USR_DATA` design is
withdrawn. The physical behaviour, write-protection trade-off and partial-burn
handling are in [`docs/M4-PROVISIONING.md`](M4-PROVISIONING.md) section 5.1.
This refines frozen decision 4 without changing the signed package bytes. It
sets the cap at 16384 and keeps the accepted rollback window at 1023 versions
under the maintained invariant.

## Frozen decisions

These are fixed for the v1 profile. A change requires a new document revision
and, for anything that changes signed bytes, a new `format_version`.

1. **Publisher signature: RSA-3072 PKCS#1 v1.5 with SHA-256.** The S3 has an
   RSA_DS peripheral, mbedTLS supports PKCS#1 v1.5 verification in constant
   time for this profile, and the same primitive signs the measurement report.
   ECDSA-P256 is not used in v1. The test skeleton uses RSA-2048 only to keep
   the self-test fast; the production packer must use RSA-3072.
2. **M1 and M2 run with secure boot off.** This is recorded so the paper does
   not overstate the measured protection of the early milestones.
3. **Per-expert envelopes are deferred.** M3 uses selective decryption under
   the shared package DEK and does not revise the manifest. A per-expert
   envelope that isolates experts cryptographically would be a later format
   revision, not part of M3.
4. **Version floor: NVS record authenticated with an eFuse-derived HMAC key,
   anchored by the eFuse `SECURE_VERSION` security generation.** The eFuse
   HMAC secret is burned once at provisioning, never per model revision. The
   floor is raised in NVS and tagged with an HMAC over the record fields,
   including `model_id`, `model_version`, `security_generation`,
   `release_key_generation`, `counter` and `prev_hash`, using a key derived
   from that eFuse secret. The generation `G = popcount(SECURE_VERSION)` is the
   non-rollbackable anchor and advances only at security boundaries. A plain
   flash restore cannot lower the floor below `C = G * 1024`, because `C` is
   derived from eFuse, and it cannot forge the NVS HMAC without the eFuse
   secret. Rollback within the current generation interval is accepted, bounded
   at 1023 versions while `C <= V_nvs < C + 1024`, and documented in the version
   freshness policy. A full device clone, including eFuse contents, is out of
   scope. The generation is shared with firmware anti-rollback: an advance
   requires a firmware release with the matching `SECURE_VERSION` and a model at
   or above `C`. A stale floor is reported as `anchor_stale` and fails closed,
   blocking model loading, inference and updates. A committed NVS record with
   `security_generation > G` is rejected; a record below `G` is an older
   snapshot and `C` wins. A generation advance and its NVS commit are staged so
   a power loss between them completes the update or falls back to `C`, never
   below it. The profile caps `model_version` at 16384; the first generation is
   the production retirement generation, so the production namespace starts at
   1024. This does not change the signed package bytes. See M4 sections 5.1 and
   5.1.1.
5. **Secure Boot before provisioning.** A signed application that runs while
   `SECURE_BOOT_EN=0` is not verified by the ROM or the second-stage bootloader,
   so its signature does not establish firmware authenticity. M4 therefore
   stages a signed provisioning image and a signed production image, enables
   Secure Boot, and only then runs the provisioning firmware. The provisioning
   firmware creates and exports device keys under the hardware root of trust.
   The firmware-signing keys are separate from `P_REL`; see M4 section 6.2.
6. **Power-failure-safe provisioning transition.** The device identity becomes
   committed only after both encrypted key records are durable and the
   `keys_ready` state record is written. Before that point, a partial record may
   be regenerated because no public key has left the device. After that point,
   the device re-exports the same identity and never regenerates it. The
   production transition is an atomic OTA selection between two staged signed
   images. See M4 section 6.2.3.
7. **Factory firmware contracts.** The shared bootloader enables application
   rollback and anti-rollback. The provisioning image carries `SECURE_VERSION=0`
   and the production image carries `SECURE_VERSION=1`, the retirement
   generation. The partition table has no factory application partition. Once
   `G >= 1`, the provisioning image is permanently retired and performs no key
   operation. Both factory images keep full UART ROM download mode only until
   the final lockdown burn. See M4 sections 3.1.3, 3.1.4 and 6.2.3.
8. **Decommission is separate from production retirement and `G=16`.** The
   one-way state is a `KEY5` (`BLOCK_KEY5`, `EFUSE_BLK9`) marker, frozen with
   `WR_DIS.BLOCK_KEY5`. `KEY_PURPOSE_5` is fixed to `USER` at the factory so
   the block cannot become a security key. Any non-zero or unreadable block, a
   write or verify failure, or a set `WR_DIS` bit is decommissioned. The
   decommission image advances `G` to 16 when it is lower. Every firmware image
   checks the marker immediately before `K_wrap` derivation, `D_UNWRAP`
   unsealing, model loading and `D_SIGN` signing, and every `SECURE_VERSION=16`
   image is required to carry the check so an attacker cannot restore an
   unchecked image after the advance. A restored encrypted flash snapshot
   therefore cannot restore those operations. `G=16` alone is a terminal
   operational generation, not a decommission. See M4 section 5.4.
9. **`D_SIGN` is device-generated and permanent.** The verified provisioning
   firmware generates the RSA-3072 key and a temporary DS HMAC key, seals the
   parameters, burns the HMAC key into `KEY3` through the supported
   `esp_efuse_write_key()` path, then burns `WR_DIS.RD_DIS` after `KEY3` is
   protected. The station and the publisher never hold either secret and there
   is no HMAC escrow. In-field `D_SIGN` rotation and recovery from lost DS
   parameters are not supported; a lost or compromised `D_SIGN` is a device
   replacement. The temporary window after Secure Boot is bounded by the
   durable `m4ds` and `dsign_pending` records, the DS self-test, and a
   quarantine rule for a partial `KEY3` burn. See M4 design revision 2,
   section 13.

## Acceptance criteria for M0

- [x] Asset inventory and trust boundaries are written down.
- [x] Adversary capabilities are classified as in scope or out of scope.
- [x] Security properties and non-properties are explicit.
- [x] The shared-DEK decision and its limitation are recorded.
- [x] The key hierarchy and lifecycle rules are recorded.
- [x] The exposure measurement model defines logical and physical quantities.
- [x] Every claim maps to a mechanism, an evidence artifact and a milestone.
- [x] The publisher signature algorithm is frozen for production.
- [x] Firmware-signing keys are distinct from the model-release key `P_REL`,
      with separate roles and rotation policies.
- [x] Provisioning requires Secure Boot before device-key generation and defines
      power-failure recovery without identity regeneration.
- [x] The factory boot chain enables OTA rollback and anti-rollback, has no
      factory application partition, and retires the provisioning image once
      `G >= 1`.
- [x] The factory UART ROM download configuration is explicit and is disabled
      before the device leaves controlled manufacturing.
- [x] The version policy distinguishes integrity, freshness and the accepted
      rollback window, and a stale floor fails closed.
- [x] The model anchor is the eFuse `SECURE_VERSION` generation, not a repeated
      write to a Reed-Solomon-coded block.
- [x] Provisioning retirement is monotonic, checked before every key operation,
      and independent of NVS and `otadata`.
- [x] Decommission is a one-way eFuse marker, separate from production
      retirement and from the terminal `G=16` generation, and it survives a
      restored flash snapshot.
