# M4: production provisioning, device trust and measurement reporting

Status: design. Nothing in this document is implemented, provisioned or
qualified. No eFuse has been burned. M1 to M3 remain the implemented and
measured track. The purpose of M4 is to settle the design and the threat-model
delta before any irreversible provisioning step.

This document answers five questions:

1. What is the device root of trust, and how are device secrets derived or
   provisioned?
2. Which keys sign packages, wrap model keys, authenticate devices and
   authorise updates?
3. How does the version floor survive resets, interrupted updates and factory
   resets?
4. What is the provisioning lifecycle, including rotation, recovery,
   replacement and decommissioning?
5. What can the device authenticate and report, without claiming hardware
   attestation the ESP32-S3 does not provide?

It also records the boundary that matters most for every claim below:
protecting a secret at rest is not the same as protecting it after firmware has
access to it.

Decision summary:

| Question | Decision |
|---|---|
| Device root of trust | `D_ROOT` in eFuse; HMAC derives `K_wrap` and `K_floor`; a separate DS key signs reports |
| Key roles | `P_ROOT` certifies `P_REL`; `P_REL` signs packages and releases; `D_UNWRAP` receives the wrapped DEK; `D_SIGN` authenticates the device |
| Rollback protection | eFuse model epoch and version floor, plus an HMAC-authenticated A/B NVS floor |
| Provisioning lifecycle | `blank`, `rooted`, `identified`, `authorised`, `active`, `updating`, `revoked`, `scrapped` |
| Measurement reporting | A device-signed report over firmware, model and floor fields; not vendor attestation |

The claim in one sentence: M4 protects keys at rest and binds packages and
reports to a device. It does not protect plaintext or key use from compromised
firmware.

## 1. Scope

In scope for the design:

- The ESP32-S3 root of trust and eFuse allocation.
- Publisher and device key roles, including rotation and revocation.
- Package key delivery to a device.
- The non-rollbackable model version floor and its storage.
- The provisioning lifecycle and its ceremonies.
- A device-signed measurement report and its verification procedure.
- The threat-model delta, non-properties and residual risks.

Out of scope for M4:

- A TEE, secure enclave or runtime memory integrity.
- Protection against physical probing, decapsulation or unrestricted fault
  injection.
- A vendor-rooted attestation CA. The ESP32-S3 does not provide one.
- Per-device model confidentiality. The package DEK remains shared per
  generation.
- Per-expert envelopes and licensing.
- Online licence enforcement, metering or revocation checks at inference time.
- Changes to the M1 to M3 package format. M4 keeps the frozen revision 2
  package and envelope, and adds device-side key protection around it.

Current baseline: the M1c loader reads the device private key and the publisher
public key as PEM files from removable storage. That is a development
convenience, not a production design. M4 is the production replacement. Until
it is implemented and qualified, the runtime does not claim device trust.

## 2. At rest versus runtime

This is the central limit of the design. eFuse improves key protection at rest.
It does not turn the ESP32-S3 into a TEE, and it does not stop compromised
firmware from using a key the hardware makes available.

| Protection | At rest, device powered off or flash read offline | At runtime, firmware executing |
|---|---|---|
| eFuse read protection | The raw key cannot be read by software or JTAG | The key can still be used through the HMAC or DS peripheral on request |
| Secure boot v2 | Only publisher-signed firmware boots | Does not prevent a vulnerability in signed firmware from being exploited |
| Flash encryption | Flash contents are ciphertext; PSRAM contents are encrypted through the cache | The cache decrypts transparently, so the CPU sees plaintext |
| Package encryption | SD and flash hold ciphertext | The DEK is in RAM during unwrap; selected tiles are decrypted into SRAM |
| NVS floor HMAC | An offline edit of the record is detected | Code execution can recompute the HMAC or replay a complete older snapshot |
| Device signing key | The private key is not readable from flash or eFuse | Any firmware can ask the DS peripheral to sign a hash |

Consequences for the M4 claims:

- eFuse-backed derivation protects the device unwrap key and the version-floor
  key from offline extraction.
- It does not prevent a compromised firmware from deriving the same keys,
  unwrapping a package addressed to that device, decrypting tiles or signing a
  false report.
- The confidentiality claim against a running compromised device is unchanged
  from M3. M4 does not widen it.
- The honest description is "key extraction resistance and device-bound
  identity", not "runtime confidentiality" and not "hardware attestation".

The design therefore treats the following as accepted residual risks, not
problems to solve with more eFuse bits:

- A compromised firmware can use the HMAC peripheral as a key-derivation
  oracle.
- A compromised firmware can use the DS peripheral as a signing oracle.
- A compromised firmware can read any plaintext that the model pipeline
  decrypts.
- A full device clone, including eFuse contents, is out of scope.

## 3. Device root of trust

### 3.1 Hardware assumptions

The production profile assumes:

- ESP32-S3 with Secure Boot v2 enabled and the publisher public-key digest
  burned into eFuse.
- Flash encryption enabled in release mode, with the key in a read-protected
  eFuse key block.
- eFuse read and write protection set on every secret key block, and key
  purposes write-protected.
- JTAG disabled in production, or re-enabled only through an HMAC-gated
  challenge.
- PSRAM encryption, which the S3 enables automatically when flash encryption is
  enabled, for data at rest in external RAM.

The S3 exposes six 256-bit eFuse key blocks, `BLOCK_KEY0` to `BLOCK_KEY5`.
Secure Boot v2 consumes one of them for the public-key digest. The design uses
the six key blocks as follows.

| Slot | Purpose | Protection | Notes |
|---|---|---|---|
| `KEY0` | Secure Boot v2 digest 0 | Read and write protected | One of the three Secure Boot digest slots |
| `KEY1` | Flash encryption, XTS-AES-128 | Read and write protected | One 256-bit block; XTS-AES-256 would consume two |
| `KEY2` | `D_ROOT`, HMAC upstream key | Read and write protected | Derives the unwrap and floor keys |
| `KEY3` | DS HMAC key for `D_SIGN` | Read and write protected | Signs measurement reports and device challenges |
| `KEY4` | Spare | Unburned | Reserved for a second Secure Boot digest or a root migration |
| `KEY5` | Spare | Unburned | Reserved |

The exact physical map is recorded in the provisioning manifest. A spare slot
is not burned until a migration needs it, because eFuse is one-way.

### 3.2 Derived device keys

`D_ROOT` is a 256-bit random value generated in a controlled environment and
burned once. It is never exported, never backed up in plaintext and never read
by software. The HMAC peripheral uses it to derive:

```
K_wrap  = HMAC-SHA256(D_ROOT, "m4/unwrap-key/v1")
K_floor = HMAC-SHA256(D_ROOT, "m4/version-floor/v1")
```

The labels separate the two uses. `D_ROOT` is unique per device, so no public
device identifier is needed in the derivation. Keeping the derivation
independent of `D_ID` means a `D_SIGN` rotation does not invalidate the unwrap
blob or the version floor.

The HMAC output is visible to the caller. That is the at-rest versus runtime
boundary in concrete form: an offline attacker cannot compute `K_wrap`, but a
running firmware can ask the HMAC peripheral for it. Secure Boot limits which
firmware can make that request; it does not make the request harmless.

`K_wrap` protects the device unwrap private key at rest. `K_floor`
authenticates the version-floor record. They are derived on demand and zeroised
after use. They are not stored in NVS, flash or a file.

### 3.3 Device key set

| Key | Where it lives | What it does | At-rest protection | Runtime exposure |
|---|---|---|---|---|
| `D_ROOT` | eFuse `KEY2` | Derives `K_wrap` and `K_floor` | Read and write protected | Usable through the HMAC peripheral |
| `D_UNWRAP` | RSA-3072 private key, encrypted blob in flash | Unwraps the package DEK | AES-256-GCM under `K_wrap` | Decrypted into RAM during unwrap, then zeroised |
| `D_SIGN` | DS RSA-3072 parameters, encrypted in flash, HMAC key in eFuse `KEY3` | Signs reports and device challenges | DS encryption under the eFuse HMAC key | Usable through the DS peripheral |
| `D_ID` | Public key of `D_SIGN` | Device identity | Public | Public |

`D_UNWRAP` is the one key that must exist in software during an operation.
The S3 has no protected RSA decryption peripheral. The RSA accelerator is a
math engine, not a key-isolated unwrap engine. The design accepts that window
and narrows it: decrypt the blob, unwrap the DEK, zeroise the private key and
the intermediate buffers before any inference work starts. Do not keep the
blob decrypted across a request, a model switch or an idle period.

A future format revision could replace the RSA-OAEP envelope with an ECDH-based
scheme, but the S3 has no ECDH peripheral either, so the private key would still
enter RAM. M4 does not pretend that a new curve removes the window. It only
makes the at-rest protection explicit.

### 3.4 Decision

Use `D_ROOT` in eFuse as the only long-lived device secret, derive `K_wrap` and
`K_floor` through the HMAC peripheral, protect `D_UNWRAP` at rest under
`K_wrap`, and use a separate DS key for non-exportable signing. Do not escrow
`D_ROOT` or `K_wrap` at the publisher. A device that loses `D_ROOT` is replaced,
not recovered.

## 4. Publisher and device key roles

### 4.1 Publisher side

| Key | Type | Location | Role |
|---|---|---|---|
| `P_ROOT` | RSA-3072 | Offline, HSM or air-gapped | Trust anchor; certifies release keys |
| `P_REL` | RSA-3072 | Offline release station | Signs manifests, release records and provisioning records |
| Package DEK | 256-bit random | Generated per package | Encrypts the payload; wrapped per device |
| `P_LICENSE` | Not defined | Deferred | Per-expert licensing is out of scope |

`P_ROOT` signs a small publisher chain that contains the current `P_REL` public
key and a generation number. The chain ships alongside the manifest. The
firmware trusts the `P_ROOT` public-key hash compiled into the signed image.
Secure Boot protects that image. A new `P_REL` is distributed as a chain signed
by `P_ROOT`, with a higher generation number. The device stores the highest
accepted release-key generation in the authenticated NVS record and refuses a
lower one.

`P_ROOT` rotation requires a firmware update signed by the old `P_ROOT`. A
quorum transition record is a possible later extension, not part of M4. If
`P_ROOT` is lost or compromised, the fleet's authenticity claim is lost; that
is the root-of-trust trade-off, not a device bug.

### 4.2 Device side

| Key | Type | Role |
|---|---|---|
| `D_UNWRAP` | RSA-3072 | Receives the wrapped package DEK |
| `D_SIGN` | RSA-3072, DS peripheral | Signs measurement reports and provisioning challenges |
| `D_ID` | SHA-256 of the `D_SIGN` public key, truncated to 128 bits | Stable device identity in envelopes, ledgers and reports |

The device generates `D_UNWRAP` locally and sends only the public key to the
provisioning station. The private key is immediately encrypted under
`K_wrap` and the plaintext is zeroised. The station does not retain a private
key. `D_SIGN` is generated and provisioned in the controlled ceremony; its
plaintext private key is destroyed before handover.

### 4.3 Package key delivery

M4 keeps the revision 2 envelope: the package DEK is wrapped to `D_UNWRAP` with
RSA-OAEP-SHA256. This is a deliberate compatibility decision.

- The publisher only needs the device public key, so a package can be built
  offline.
- The signed manifest covers the envelope bytes and binds the package root and
  model identity. The tile AAD binds the model identity and package nonce to
  each tile.
- No new format revision is needed for M4.
- The cost is the `D_UNWRAP` runtime window described in section 3.3.

The alternative, an AES key wrap under a symmetric key derived from `D_ROOT`,
would remove the private-key window but would require the publisher to know a
device secret. That is key escrow, and it makes the publisher a single point of
failure for every device. It is rejected for M4.

An online unwrap service is also rejected for the baseline. It would keep the
DEK off the device until a request, but it requires connectivity, a service
that sees the DEK and a device authentication protocol. It is a deployment
option, not a format requirement, and it does not change the runtime exposure
after the DEK arrives.

### 4.4 Update authorisation

A package is authorised by two signed objects:

1. The manifest, signed by `P_REL`. It binds `model_id`, `model_version`, the
   package root and the artifact hashes.
2. A release record, signed by `P_REL`. It contains `model_id`,
   `model_version`, `package_root`, `min_epoch` and
   `release_key_generation`. The device checks that the record matches the
   manifest. Expiry is not enforced on-device because there is no trusted
   clock; the publisher can stop distributing a package, and an online
   verifier can apply its own policy.

The revision 2 envelope has a single recipient. The device checks that the
release record matches the manifest and that the envelope unwraps with its
`D_UNWRAP` key. The signed manifest is the authorisation; the envelope binds
delivery to the device, and the release record bounds which model the device may
run. M4 uses one envelope per device. A future multi-recipient envelope would
add per-device slots with AAD binding; group delivery and broadcast encryption
are deferred.

### 4.5 Decision

`P_ROOT` certifies `P_REL`. `P_REL` signs manifests and release records. The
package DEK is wrapped to the device `D_UNWRAP` key. `D_SIGN` authenticates the
device and signs reports. The publisher never holds a device secret.

## 5. Version floor and rollback protection

Integrity and freshness are different properties. A valid HMAC proves that a
record was written by the device and was not modified. It does not prove that
the record is the newest one. The design uses three mechanisms with different
jobs.

| Mechanism | Proves | Does not prove |
|---|---|---|
| NVS floor plus HMAC | The record was written by the device and not modified | The record is the newest one |
| eFuse model epoch and version floor | A non-rollbackable lower bound at a security boundary | Freshness between epoch advances |
| Signed manifest and release record | The publisher authorised this model and version | The device has not already seen a newer model |

### 5.1 eFuse anchor

The eFuse anchor is a pair of fields, burned together at a security boundary:

- `model_epoch`, a 32-bit monotonically increasing counter.
- `model_version_floor`, the minimum acceptable `model_version` at that epoch.

The pair is write-protected. It is not the same field as the ESP-IDF firmware
`secure_version`, which is the application anti-rollback anchor. Model
anti-rollback is a separate policy.

This refines frozen decision 4 in the threat model. The epoch remains the
non-rollbackable anchor and advances only at security boundaries. The version
floor is burned with it so the device can still enforce a lower bound when both
NVS slots are lost.

The anchor advances only at security boundaries, not on every model release.
That keeps eFuse consumption finite. The accepted rollback window is the set of
versions between the current NVS floor and the eFuse `model_version_floor`. A
deployment that cannot accept that window must burn a new epoch and floor for
every release, and must budget the eFuse bits and the provisioning time.

### 5.2 NVS floor record

Two slots, A and B, hold the same structure in a dedicated NVS partition:

```
magic            "M4FL"
record_version   1
flags            bit 0: active hint, other bits reserved
model_id                16 bytes
model_version           u32
model_epoch             u32
release_key_generation  u32
counter                 u64
prev_hash               SHA-256 of the record it replaces
hmac                    HMAC-SHA256 over all preceding fields with K_floor
```

The HMAC is verified before any field is trusted. The `prev_hash` chain lets
the device detect a mixed pair of slots that did not come from the same write
sequence. It does not detect a complete older snapshot with a valid chain; only
the eFuse anchor bounds that.

### 5.3 Boot and update rules

On boot:

1. Read both slots.
2. Reject a slot with a bad magic, version, HMAC or `model_epoch` above the
   eFuse `model_epoch`.
3. Among valid slots, choose the highest `counter`.
4. Enforce `record.model_version >= eFuse.model_version_floor`.
5. Use the selected record's `release_key_generation` as the current accepted
   value.
6. If no slot is valid, fall back to the eFuse anchor. If the model on disk is
   below the anchor, refuse to load it and stay in a safe state.

On update:

1. Verify the manifest, release record, envelope and package root.
2. Reject a release record whose `min_epoch` is above the eFuse model epoch.
3. Reject a release record whose key generation is below the stored value.
4. Check the new version is above the current floor, or equal with the same
   package root for a repair.
5. Write the inactive slot with `counter + 1` and
   `prev_hash = SHA-256(active slot)`.
6. Read back and verify the HMAC before selecting it.
7. Boot the new model and run an inference smoke test.
8. Keep the previous slot as the fallback. Overwrite it on the next update, or
   erase it during decommissioning when the new slot is known good.

An interrupted write leaves the inactive slot invalid and the active slot
intact. A power loss after the new slot is committed leaves both slots valid,
and the higher counter wins. The device must never erase the last valid slot
before the new one is committed.

### 5.4 Reset, factory reset and decommissioning

- A power reset preserves the NVS slots and the eFuse anchor.
- A factory reset clears user data and model packages but preserves `D_ROOT`,
  `D_SIGN`, `D_ID` and the version floor. A reset is not a decommission.
- A decommission burns a revocation bit, erases the `D_UNWRAP` blob, the DS
  parameters and the NVS floor, and removes the model packages. The publisher
  also revokes the device in its ledger.
- eFuse cannot be erased. A determined attacker with the physical device can
  ignore the revocation bit. High-assurance decommissioning is physical
  destruction, not a firmware command.

### 5.5 Decision

Keep the eFuse model epoch and version floor as the non-rollbackable anchor.
Keep the NVS floor plus HMAC as the fast, per-release record. Accept the
within-epoch replay window and state it. Preserve the floor across resets and
factory resets. Make decommissioning an explicit, irreversible operation that
is separate from a factory reset.

## 6. Provisioning lifecycle

### 6.1 States

| State | Meaning | Entry | Exit |
|---|---|---|---|
| `blank` | No device identity, no production keys | Factory | Provisioning station |
| `rooted` | Secure Boot, flash encryption, `D_ROOT` and the DS key provisioned | Factory ceremony | Identity ceremony |
| `identified` | `D_UNWRAP` public key and `D_ID` recorded in a signed provisioning record | Identity ceremony | Authorisation |
| `authorised` | Publisher ledger allows the device and its model set | Publisher action | First package install |
| `active` | A model is installed and the floor is set | Successful load | Update, revoke or replacement |
| `updating` | A new package is being committed | Update start | Active or rollback |
| `revoked` | The device is no longer allowed to receive packages | Compromise or decommission | Scrapped |
| `scrapped` | Physical destruction | Decommission | Terminal |

### 6.2 Factory ceremony

This ceremony is irreversible. Run it only on a device that is meant for
production.

1. Verify the device is blank and the boot mode is correct.
2. Burn the Secure Boot v2 public-key digest and enable Secure Boot. Use a
   pre-generated production key, not first-boot self-generation.
3. Burn the flash encryption key, enable release-mode flash encryption and
   encrypt the flash image.
4. Generate `D_ROOT` from the hardware TRNG, burn it into `KEY2` with the HMAC
   upstream purpose, and set read and write protection.
5. Generate the `D_SIGN` RSA-3072 key and its DS parameters, burn the DS HMAC
   key into `KEY3`, store the encrypted parameters in the protected partition
   and set read and write protection.
6. Generate `D_UNWRAP`, derive `K_wrap`, encrypt the private key with
   AES-256-GCM, store the blob and destroy the plaintext.
7. Disable JTAG in production.
8. Read back the eFuse summary. Reading a protected key must fail. Record the
   summary hash in the provisioning record.
9. Run the negative tests: an unsigned image must not boot; a flash dump must
   not contain plaintext; an envelope for another device must not unwrap.
10. Sign the provisioning record with `P_REL` and hand the device to
    authorisation.

The station must not retain `D_ROOT`, `K_wrap`, `D_UNWRAP` plaintext or the
`D_SIGN` plaintext private key. It may retain public keys, device IDs, the
encrypted blobs and the signed record.

### 6.3 Identity and authorisation

1. The device proves possession of `D_SIGN` by signing a station nonce.
2. The station reads the `D_UNWRAP` public key and `D_ID`.
3. The station writes a provisioning record with the device class, eFuse
   summary hash, public keys and provisioning time, and signs it with `P_REL`.
4. The publisher ledger adds `D_ID` to the allowed set and records the model
   IDs and versions the device may run.
5. The publisher wraps the package DEK to `D_UNWRAP` and emits the envelope.
6. The device verifies the release record and the envelope, sets the initial
   floor and loads the model.

### 6.4 Rotation

| Key | Rotation | Effect |
|---|---|---|
| `P_REL` | New chain signed by `P_ROOT` with a higher generation | Old release key rejected after the generation advances |
| `P_ROOT` | Firmware update signed by the old root | Required for every device; quorum transition is deferred |
| Package DEK | Fresh DEK and new ciphertext per package | Old package remains readable only where its DEK is still wrapped |
| `D_UNWRAP` | New keypair, new blob under `K_wrap`, new public key in the ledger | Publisher re-wraps DEKs; old public key retired |
| `D_SIGN` | New DS parameters and a new provisioning record | Verifier pins both keys during overlap |
| `D_ROOT` | No rotation; use a spare eFuse slot for migration or replace the device | Old root remains until the device is retired |

The publisher keeps an overlap window for verifier keys. The device keeps an
overlap window for release-key generations. Both windows are bounded by a
generation counter, not by a clock, because the device has no trusted time.

### 6.5 Recovery and replacement

- Lost `D_UNWRAP` blob, eFuse intact: generate a new keypair, re-wrap and
  update the ledger. `D_ID` does not change.
- Lost `D_SIGN` parameters, eFuse intact: re-provision with a new DS key and
  update the ledger. The old identity is retired. If the DS HMAC key is also
  lost, use a spare key slot for the new DS key.
- Lost NVS floor: recover from the other slot. If both slots are lost, fall
  back to the eFuse anchor, which may be lower than the last NVS floor. Record
  the event; the accepted window applies.
- Lost `D_ROOT`: the device cannot decrypt its `D_UNWRAP` blob. Replace the
  device.
- Device replacement: provision the new device, authorise it, wrap the
  packages, then revoke the old one.
- Publisher key loss: restore from offline backup or HSM. If `P_ROOT` is lost
  without a backup, the fleet cannot accept new releases.

### 6.6 Decision

Use an explicit state machine with a logged, dual-control factory ceremony.
Never back up `D_ROOT`. Treat device-root loss as replacement. Keep factory
reset and decommissioning separate. Record every irreversible action in the
provisioning ledger before and after it happens.

## 7. Measurement reporting

### 7.1 What the device can sign

The device signs a report with `D_SIGN` through the DS peripheral. The
signature is RSA-3072 PKCS#1 v1.5 over SHA-256, matching the publisher
signature profile.

Report fields:

| Tag | Field | Source |
|---|---|---|
| `0x01` | Report version | Firmware constant |
| `0x02` | `device_id` | Hash of the `D_SIGN` public key |
| `0x03` | Verifier nonce | Supplied by the verifier |
| `0x04` | Boot counter | NVS, authenticated |
| `0x05` | Reset reason | Bootloader |
| `0x06` | Firmware image SHA-256 | Running app partition |
| `0x07` | Secure Boot digest | eFuse |
| `0x08` | Firmware `secure_version` | eFuse |
| `0x09` | Flash encryption mode | eFuse and bootloader |
| `0x0A` | JTAG disabled | eFuse |
| `0x0B` | Model manifest SHA-256 | Manifest |
| `0x0C` | `model_id` | Manifest |
| `0x0D` | `model_version` | Manifest |
| `0x0E` | Package root | Manifest |
| `0x0F` | Runtime version | Firmware |
| `0x10` | NVS model floor | NVS record |
| `0x11` | eFuse model epoch and version floor | eFuse |
| `0x12` | Tile size | Runtime configuration |
| `0x13` | Top-k | Runtime configuration |
| `0x14` | Measured peak plaintext bytes | Runtime counter |
| `0x15` | Measured integrated exposure, byte-microseconds | Runtime counter |
| `0x16` | Device time, optional | RTC, zero if unset |
| `0xFF` | Signature | DS peripheral |

The canonical encoding is a deterministic tag-length-value sequence with tags
in ascending order, big-endian lengths and big-endian integer fields. The signature covers
`SHA-256("m4-report-v1" || report_without_signature)`. The domain string
prevents a report signature from being reused as a package or challenge
signature.

The exposure fields are software counters. They are useful telemetry, but they
are not hardware measurements. Label them that way in every report.

### 7.2 What the report proves

- The device possesses the private key corresponding to the `D_SIGN` public
  key whose hash is the pinned `D_ID`.
- The signed bytes include the firmware hash, eFuse security state, model
  identity and version floor that the firmware reported.
- With Secure Boot and flash encryption enabled, the firmware image was
  publisher-signed and the flash was encrypted at rest.
- The nonce binds the report to a fresh verifier challenge.

### 7.3 What the report does not prove

- That the code currently executing is the same code that Secure Boot verified.
  A runtime exploit can change behaviour after boot.
- That the model was actually executed, or executed correctly.
- That the device is free of a debugger, a probe or a physical implant.
- That the reported exposure counters are true. They are software-reported.
- That the device has a trusted clock.
- That the device is genuine in a vendor-rooted sense. There is no ESP32-S3
  attestation CA. The trust anchor is the publisher's provisioning record.

Call the result a "device-signed measurement report", not hardware attestation.

### 7.4 Verification procedure

1. The verifier sends a 32-byte nonce over an authenticated channel.
2. The device returns the report and signature.
3. The verifier looks up `D_ID` in the provisioning ledger and pins the
   `D_SIGN` public key.
4. The verifier checks the nonce, the report version and the signature.
5. The verifier checks the firmware hash against an allowlist, the Secure Boot
   and flash-encryption flags, and the model hash and version against policy.
6. The verifier checks `boot_counter` against the last value it saw for that
   device, if it keeps state.
7. The verifier rejects a report whose floor is below policy or whose release
   key generation is stale.

The nonce is the primary freshness mechanism. A timestamp is optional and
untrusted. A verifier that cannot keep per-device state can still use the nonce
and a short acceptance window.

### 7.5 Decision

Sign a canonical measurement report with a non-exportable DS key, pin the
device public key in the provisioning ledger, and describe the result as a
device-signed report. Do not claim vendor attestation, runtime integrity or
trusted time.

## 8. Threat-model delta

### 8.1 New assets

- `D_ROOT`, `K_wrap`, `K_floor`.
- `D_UNWRAP` private key and its encrypted blob.
- `D_SIGN` private key parameters and the DS HMAC key.
- The publisher `P_ROOT` and `P_REL` keys.
- The provisioning ledger and the device authorisation set.
- The NVS floor and eFuse model epoch.

### 8.2 New adversary capabilities

| Capability | In scope | Notes |
|---|---|---|
| Read flash or SD offline | Yes | Flash encryption and package encryption must hide plaintext |
| Read eFuse through software or JTAG | Yes | Read protection and JTAG disable must prevent it |
| Replay an older package | Yes | NVS floor plus eFuse anchor |
| Restore an older NVS snapshot | Yes | Accepted within the epoch window |
| Clone a package to another device | Yes | Envelope binds the device key |
| Substitute a device | Yes | Verifier pins `D_ID` |
| Compromise the provisioning station | Partial | Dual control and logging reduce the window; it is a high-value target |
| Compromise the publisher root | No | Out of scope; it defeats authenticity |
| Execute arbitrary code at runtime | No | Already out of scope; eFuse does not help |
| Probe or decapsulate the package | No | Out of scope |
| Glitch the boot or the eFuse read | No | Out of scope |

### 8.3 New properties

- **P8 Key extraction resistance at rest.** A protected eFuse key cannot be
  read by software or JTAG, and the device private key blob cannot be decrypted
  without the device root.
- **P9 Device-bound delivery.** A package envelope can only be unwrapped by the
  device whose `D_UNWRAP` key it names.
- **P10 Anchored model floor.** A model below the eFuse model floor is rejected,
  and the NVS floor detects unauthorised modification between anchors.
- **P11 Device-signed report.** A verifier holding the pinned `D_SIGN` public
  key can check a fresh report over firmware, model and floor fields.

### 8.4 New non-properties

- **N7** No runtime confidentiality or integrity against compromised firmware.
- **N8** No vendor-rooted hardware attestation.
- **N9** No anti-tamper, probing or fault-injection resistance.
- **N10** No per-device model confidentiality. The shared DEK remains.
- **N11** No trusted time.
- **N12** No recovery from `P_ROOT` compromise.
- **N13** No proof that a report reflects the model actually executed.

### 8.5 Residual risk table

| Risk | Why it remains | Mitigation |
|---|---|---|
| Compromised firmware derives `K_wrap` | HMAC upstream is a software-usable oracle | Secure Boot, minimal attack surface, zeroise derived keys |
| Compromised firmware signs a false report | DS signs any hash the firmware supplies | Pin `D_ID`, require nonce, treat report as evidence not proof |
| Compromised firmware reads plaintext tiles | Decryption happens in the same address space | Bounded residency, wipe after use; runtime compromise is out of scope |
| Full NVS snapshot replay | HMAC is valid for any record the device once wrote | eFuse epoch and version floor bound the window |
| Device root loss | eFuse is one-way; no backup allowed | Replace the device |
| eFuse provisioning mistake | Irreversible | Dual control, dry run, readback, spare boards |
| Publisher root compromise | Root of trust | Offline HSM, backups, rotation plan |
| Provisioning station compromise | It sees public keys and can authorise devices | Dual control, logging, offline operation, minimal retention |
| Physical device theft | Device contains wrapped keys | Revoke, erase, decommission; physical destruction for high assurance |

## 9. Acceptance criteria for the M4 design milestone

- [x] The five design questions are answered with a decision.
- [x] The at-rest versus runtime boundary is stated with concrete examples.
- [x] The eFuse allocation and device root derivation are defined.
- [x] Publisher and device key roles are separated.
- [x] Package key delivery is chosen and its runtime window is documented.
- [x] Update authorisation is defined by a signed manifest, release record and
      device-bound envelope.
- [x] The version floor covers reset, interrupted update and factory reset.
- [x] The provisioning lifecycle covers initial, rotation, recovery,
      replacement and decommissioning.
- [x] The measurement report schema, verification and claim limits are defined.
- [x] The threat-model delta, non-properties and residual risks are recorded.

Implementation is a separate milestone. None of the following is claimed yet:

- [ ] eFuse provisioning tool and factory ceremony.
- [ ] `D_UNWRAP` encrypted-blob format and loader integration.
- [ ] DS report signer.
- [ ] NVS floor module with A/B slots.
- [ ] Release record and release-key generation.
- [ ] Hardware negative tests for Secure Boot, flash encryption and JTAG.
- [ ] Provisioning ledger and rotation tooling.

## 10. Implementation test plan

Every test uses `PASS`, `FAIL`, `BLOCKED` or `SKIPPED`. A test that cannot run
because a spare board, a key or an instrument is absent is `BLOCKED`, never a
pass.

| Test | Check | Expected |
|---|---|---|
| M4-P1 | Blank device provisions Secure Boot, flash encryption, `D_ROOT` and the DS key | `PASS` when readback matches and protected reads fail |
| M4-P2 | Unsigned image on a Secure Boot device | `PASS` when the image is rejected |
| M4-P3 | Offline flash and SD dump | `PASS` when no model or key plaintext is present |
| M4-P4 | Envelope unwrap on the named device | `PASS` when it succeeds and a different device fails |
| M4-P5 | Tampered envelope or manifest bytes | `PASS` when unwrap or manifest verification fails closed |
| M4-P6 | Model below the NVS floor | `PASS` when it is rejected |
| M4-P7 | Same version, different package root | `PASS` when it is rejected |
| M4-P8 | Power loss during floor commit | `PASS` when the previous model still loads |
| M4-P9 | Full NVS snapshot replay within the epoch | `PASS` when the documented window is observed |
| M4-P10 | Full NVS snapshot replay after an epoch advance | `PASS` when it is rejected |
| M4-P11 | Factory reset | `PASS` when the floor and identity survive |
| M4-P12 | Decommission | `PASS` when the device is revoked and the report is rejected |
| M4-P13 | Report with a fresh nonce | `PASS` when the signature and fields verify |
| M4-P14 | Replayed or altered report | `PASS` when it is rejected |
| M4-P15 | `P_REL` rotation | `PASS` when the new generation is accepted and the old one is rejected |
| M4-P16 | Lost NVS slot | `PASS` when the other slot recovers the floor |
| M4-P17 | Lost both NVS slots | `PASS` when the eFuse anchor is enforced |
| M4-P18 | Runtime compromise simulation | `SKIPPED`: runtime confidentiality is out of scope; document the oracle result |

M4-P18 is deliberately not run as a confidentiality pass criterion. It is a
demonstration that the at-rest claim does not become a runtime claim.

## 11. What would change the design

- **Per-device model confidentiality.** The shared DEK would have to go. That
  means per-device ciphertext, a different distribution model and a new format
  revision.
- **Runtime code-execution resistance.** No eFuse configuration provides it.
  It needs a TEE, an external secure element or a different SoC.
- **Hardware attestation with a vendor CA.** The ESP32-S3 has no such chain.
  It needs an external secure element or a different platform.
- **A large fleet.** Per-device envelopes do not scale to millions.
  A provisioning service, group keys or broadcast encryption would be needed.
- **A strict no-rollback policy.** The eFuse epoch would have to advance on
  every release, with a finite bit budget and a provisioning cost per release.
- **A requirement that the unwrap key never enters RAM.** The S3 has no
  protected RSA decryption peripheral. It would need an external secure
  element.
- **A requirement for trusted time.** The device has no trusted clock. It would
  need an RTC with an authenticated source or an online verifier.

## 12. References

- [`docs/SECURITY-THREAT-MODEL.md`](SECURITY-THREAT-MODEL.md): M0 assets,
  trust boundaries, properties and the frozen v1 decisions.
- [`docs/MODEL-PACKAGE-FORMAT.md`](MODEL-PACKAGE-FORMAT.md): revision 2 package,
  envelope and AAD.
- [`docs/CONFIDENTIAL-LOADER.md`](CONFIDENTIAL-LOADER.md): M1c loader and the
  current development key handling.
- [`docs/ENCRYPTED-MOE.md`](ENCRYPTED-MOE.md): M3 selective expert streaming.
- [`docs/PERFORMANCE-ATTRIBUTION.md`](PERFORMANCE-ATTRIBUTION.md): M3
  performance and routing evidence.
- ESP-IDF 5.4.4: eFuse controller, HMAC, Digital Signature, flash encryption,
  external RAM encryption and application anti-rollback.
