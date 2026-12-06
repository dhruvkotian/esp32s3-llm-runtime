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
| Publisher signing key | Host, offline | Authenticates the package |
| Prompts, activations, KV cache | PSRAM and internal SRAM | User data, secondary in this track |
| Generated output | Serial, network | User data, secondary in this track |
| Firmware and boot chain | Flash, eFuse digest | Root of trust for the measurement report |

## Trust boundaries

1. **Publisher host.** Trusted to build and sign packages. Compromise here
   defeats authenticity for every device.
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
publisher signing key (offline)
        |
        +-- signs manifest.bin

package DEK (random per generation)
        |
        +-- HKDF("model-encryption")  --> K_enc_package
        +-- HKDF("model-authentication") --> K_mac_package

device key pair (private key protected by the device)
        |
        +-- wraps the DEK in the envelope
```

`K_enc_package` and `K_mac_package` are derived per package with the package
nonce as salt and the model identity in the info string. The root eFuse key is
not used directly by the AES engine. A derived device key can exist in software
briefly during unwrap, and must be zeroised after the crypto operation.

The M4 design makes this hierarchy concrete: `D_ROOT` in eFuse derives
`K_wrap`, which protects the device unwrap private key at rest, and a separate
DS key signs device reports. The derived key is still visible to running
firmware, which is why the M4 claim stops at key extraction resistance. See
[`docs/M4-PROVISIONING.md`](M4-PROVISIONING.md).

## Attack, mitigation and residual risk

| Attack | Mitigation | Residual |
|---|---|---|
| Offline flash or SD read | AES-256-CTR package payload | None if the DEK is not on the device in plaintext |
| Software dump of mapped PSRAM | Tiled execution, plaintext only in internal SRAM | Active tile can be copied by code |
| Block substitution or reorder | AAD binds identity, position and length; per-tile HMAC | None within the format |
| Truncation | Entry and package roots plus declared counts | None within the format |
| Replay of an old package | Signed model version, HMAC-authenticated NVS floor, and an eFuse security epoch | Rollback within the epoch window is accepted; a full device clone is out of scope |
| Tampered manifest | Publisher signature | Compromise of the publisher key |
| Clone to another device | Device-bound envelope | A device with the DEK can re-wrap it |
| AES/RSA_DS contention | Single AES owner; signing outside decode | Attestation can still stall if scheduled badly |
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
| P4 Authenticity | Publisher RSA-3072 signature | Signature verification and rejection tests | M1b |
| P5 Device binding | RSA-OAEP envelope | Unwrap with the matching key only | M1c |
| P6 Version enforcement | Signed version, HMAC-authenticated NVS floor, eFuse epoch | M4 design: downgrade rejection below the anchored epoch; the accepted rollback window is stated. Implementation and hardware evidence pending | M4 |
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
| eFuse security epoch | A non-rollbackable lower bound at a security boundary | Per-model freshness between epoch advances |
| Signed model manifest | The publisher authorised this model and version | The device has not already seen a newer model |
| Combination | Rollback protection up to the last anchored epoch | Freshness between epoch advances |

ESP-IDF application anti-rollback advances an eFuse secure-version field for
firmware images. It does not enforce model-version freshness. Model
anti-rollback is a separate mechanism with its own policy.

Decision: the eFuse anchor advances only at security boundaries, not on every
model release. The device accepts a rollback window between anchor advances.
Within that window, the NVS floor plus HMAC detects unauthorised modification
and casual replay, but an attacker who can restore a complete older NVS record
can roll the model back to any version at or above the last anchored epoch.
This is an explicit residual risk, not full anti-rollback protection.

If a deployment cannot accept that window, the eFuse epoch must advance with
every model version. That is a deployment policy, not a format requirement, and
it consumes eFuse bits. The S3 secure-version field is finite, so a
per-release policy is not sustainable for a long model history. The paper must
state which policy was measured.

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
   anchored by an eFuse security epoch.** The eFuse secret is burned once at
   provisioning, never per model revision. The floor is raised in NVS and
   tagged with an HMAC over `(model_id, model_version, counter)` using a key
   derived from that eFuse secret. The eFuse security epoch is the
   non-rollbackable anchor and advances only at security boundaries. A plain
   flash restore cannot lower the floor below the anchored epoch without the
   eFuse secret. Rollback within the epoch window is accepted and documented
   in the version freshness policy. A full device clone, including eFuse
   contents, is out of scope.

## Acceptance criteria for M0

- [x] Asset inventory and trust boundaries are written down.
- [x] Adversary capabilities are classified as in scope or out of scope.
- [x] Security properties and non-properties are explicit.
- [x] The shared-DEK decision and its limitation are recorded.
- [x] The key hierarchy and lifecycle rules are recorded.
- [x] The exposure measurement model defines logical and physical quantities.
- [x] Every claim maps to a mechanism, an evidence artifact and a milestone.
- [x] The publisher signature algorithm is frozen for production.
- [x] The version policy distinguishes integrity, freshness and the accepted
      rollback window.
