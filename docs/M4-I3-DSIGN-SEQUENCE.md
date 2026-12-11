# M4-I3 D_SIGN creation sequence

Status: **ADOPTED by design revision 2, amendment A1**. This note resolves who
creates the `D_SIGN` parameters and when the `KEY3` HMAC key is burned. It
selects the device-generated sequence (Option A) and records the amended
factory order.

The normative text is
[`M4-PROVISIONING.md`](M4-PROVISIONING.md) section 13. Revision 1 remains
tagged as `m4-design-baseline-v1`
(`d98aaa5c935afee98a5bbd712673bf458e6d2c05`) and the tag does not move. This
note is a supporting decision record; where it differs from section 13, section
13 governs.

`D_SIGN` implementation and the `KEY3` steps in the hardware qualification
procedure remain `BLOCKED` until Gate 2 and Gate 3 pass on a disposable
qualification device. Adoption of the design does not authorise a burn.

Board A scope note, 2026-12-11: section 4 describes a blank factory board.
Board A is not blank. Decision 2 already burned `KEY2` as a test `D_ROOT`
(purpose 8, `HMAC_UP`; `BLOCK_KEY2` read and write disabled; `RD_DIS=4`) at
2026-12-10T11:57:15Z. On Board A, step 2 is a read-only verification, steps 6
and 7 treat `KEY2` as already protected (no-op), and the live pre-3B ledger is
[`decision-3b-delta.json`](../logs/m4/gate3-readiness/dsign-qualification/decision-3b-delta.json).
Do not run the `KEY2` burn again.

## 1. The contradiction in the current design

The frozen ceremony burns `KEY3` at section 6.2.2 step 3, read-protects it at
step 6, and write-protects the key data and purpose fields at step 7. The
provisioning firmware only runs at step 15, after Secure Boot is enabled at step
13. Step 15 then "generates `D_UNWRAP` and `D_SIGN` ... and writes the
DS-encrypted `D_SIGN` parameters to `m4ds`".

That is not executable. ESP-IDF 5.4.4 `esp_ds_encrypt_params()` takes a pointer
to the 32-byte HMAC key and uses it as the AES key for the encrypted parameter
record. After step 6 the key is read-protected, so the provisioning firmware
cannot obtain it, and step 15 cannot create the record. The station cannot
create it either, because the `D_SIGN` private key is not supposed to leave the
device.

The same read protection also breaks the frozen rotation and recovery rows:

- Section 6.4 says a `D_SIGN` rotation installs "new DS parameters and a new
  provisioning record; the `KEY3` HMAC key is unchanged". Re-encrypting new
  parameters under the same HMAC key requires that key in software. After read
  protection no software has it.
- Section 6.5 says lost `D_SIGN` parameters are "re-provisioned with new DS
  parameters under the same `KEY3` HMAC key". The same limitation applies.

The design therefore already implies that some party must retain the DS HMAC
key. That is a hidden custody decision, not a stated one. This note makes it
explicit.

## 2. The two architectures

### Option A: device-generated `D_SIGN`

The device generates the D_SIGN RSA key, generates a temporary DS HMAC key, and
calls `esp_ds_encrypt_params()` while both are in RAM. It then burns the HMAC
key into `KEY3` with `esp_efuse_write_key()`, which in ESP-IDF 5.4.4 also sets
the purpose, read-disables the block, write-disables the block and write-disables
the purpose in one batch. The device then writes `m4ds` and zeroises every
plaintext.

- The station never sees the D_SIGN private key or the DS HMAC key.
- The device identity is device-generated, matching `D_UNWRAP`.
- No escrow exists at the publisher or the manufacturing station.
- `KEY3` is burned and protected by firmware that Secure Boot verified, not by
  the station before Secure Boot.
- Cost: after the burn the HMAC key is unrecoverable, so there is no in-field
  `D_SIGN` rotation and no recovery from lost parameters. A lost or compromised
  `D_SIGN` means replacement.

### Option B: station-generated `D_SIGN` with HMAC retention

The manufacturing HSM generates the HMAC key and the D_SIGN RSA key, computes
the encrypted `esp_ds_data_t`, burns the HMAC key, and delivers only the
encrypted record and public key to the device. The HSM retains the per-device
HMAC key so it can re-encrypt new parameters at rotation.

- Preserves in-field `D_SIGN` rotation and recovery.
- Requires no change to the frozen burn order.
- Cost: the manufacturing HSM escrows a per-device secret that can decrypt every
  device's D_SIGN private key. A compromise of that HSM scales across the fleet.
  This contradicts the design's stated no-escrow position for `D_ROOT` and
  `D_UNWRAP`.

## 3. Decision

**Option A, device-generated `D_SIGN`.** The D_SIGN private key and the DS HMAC
key never leave the device. The station never holds either.

Reasons:

1. The frozen design states that `D_UNWRAP` is generated on the device and the
   station does not retain a private key (section 4.2), and that the publisher
   never holds a device secret (section 4.5). Option A extends the same rule to
   `D_SIGN`. Option B would make the manufacturing HSM a fleet-wide custodian of
   a device signing key.
2. A compromised station is already listed as a high-value target (section 8.2).
   Option A removes the D_SIGN key from that target.
3. The security value of in-field `D_SIGN` rotation is lower than the value of
   never escrowing the key. Device replacement already covers `D_ROOT` loss,
   `D_UNWRAP` loss and decommissioning.

This decision deliberately removes the frozen section 6.4 `D_SIGN` rotation row
and the section 6.5 lost-parameter recovery path. That is the accepted cost. If
in-field rotation is a hard requirement, the project must choose Option B, state
the HSM custody in the threat model, and keep the current burn order. There is no
third sequence that both keeps the HMAC key unrecoverable and supports
re-encryption later.

## 4. Amended factory order

The station performs every burn up to and including Secure Boot, except the
`KEY3` burn. The verified provisioning firmware performs the `KEY3` burn and
closes the temporary exposure before it exports any identity.

| Stage | Actor | Action | `KEY3` state |
|---|---|---|---|
| Preflight | Station | Record `RD_DIS.BLOCK_KEY3=0`, `WR_DIS.BLOCK_KEY3=0`, `WR_DIS.KEY_PURPOSE_3=0`, `WR_DIS.RD_DIS=0`, `KEY_PURPOSE_3=USER`, `BLOCK_KEY3` blank | Writable, readable |
| Step 1 | Station | Burn `KEY1` flash-encryption key, purpose 4 | unchanged |
| Step 2 | Station | Burn `KEY2` `D_ROOT`, purpose 8 (`HMAC_UP`), verify `K_wrap` KAT | unchanged |
| Step 3 | Station | **Do not burn `KEY3`.** | Writable, readable |
| Step 4 | Station | Burn `KEY0` and `KEY4` Secure Boot digests, purposes 9 and 10 | unchanged |
| Step 5 | Station | Revoke digest slot 2 | unchanged |
| Step 6 | Station | Read-protect `KEY1` and `KEY2` only (`RD_DIS` bits 33, 34) | `RD_DIS` bit 35 stays 0 |
| Step 7 | Station | Write-protect `KEY0`, `KEY1`, `KEY2`, `KEY4` (bits 23, 24, 25, 27) and purposes 0, 1, 2, 4, 5 (bits 8, 9, 10, 12, 13). Leave `BLOCK_KEY3` (bit 26) and `KEY_PURPOSE_3` (bit 11) writable | Writable, readable |
| Step 8 | Station | Freeze `BLOCK_USR_DATA`; leave `BLOCK_SYS_DATA2` untouched | unchanged |
| Step 9 | Station | Disable debug and direct boot | unchanged |
| Step 10 | Station | **Do not burn `WR_DIS.RD_DIS` (bit 0).** It is burned by the provisioning firmware after it read-disables `KEY3` | unchanged |
| Step 11 | Station | Enable flash encryption and protect the count | unchanged |
| Step 12 | Station | Stage both signed, encrypted images | unchanged |
| Step 13 | Station | Burn `SECURE_BOOT_EN` | unchanged |
| Step 14 | Station | Boot the verified provisioning image | Writable, readable |
| Step 15 | Device | Generate and seal `D_UNWRAP`; generate DS material, write and verify `m4ds` and `dsign_pending`, burn `KEY3`, read-disable and write-disable it, burn `WR_DIS.RD_DIS`, and sign the self-test | Burned, protected |
| Step 16 | Station | Verify the exports and DS self-test, sign the record and commit | Protected |
| Step 17 | Device | Retire provisioning with `G = 1` through the OTA transition | Protected |
| Step 18 | Station | Final lockdown; never burn `WR_DIS.RD_DIS` again | Protected |

The temporary window is bounded and intentional:

- It opens after Secure Boot is enabled, so only signed firmware runs.
- The provisioning firmware burns and protects `KEY3` before it writes
  `keys_ready`, before it exports any public key and before it accepts a commit.
- `RD_DIS` and `WR_DIS` bits are one-way. A verified firmware can add protection
  but cannot remove the read protection once `esp_efuse_write_key()` has set it.
- If the burn fails or the device resets inside step 15, the device is
  quarantined. It must not be shipped with `KEY3` writable and unprotected.

## 5. Device `D_SIGN` generation sequence

The provisioning firmware runs only after `secure_boot_en` and flash encryption
are active, and only at `G_hw = 0`. It performs these steps in order:

1. Refuse to run if `G_hw >= 1`, if `secure_boot_en` is 0, or if the encrypted
   partition path is unavailable.
2. Open the internal entropy source with `bootloader_random_enable()` before any
   key material is generated, and close it with `bootloader_random_disable()`
   after the last random draw. The ESP32-S3 HWRNG is not a guaranteed true
   source in application context unless the RF subsystem or this internal
   source is active, and the second-stage bootloader disables its own source
   before hand-off. No ADC or RF user may run inside the window. Generate an
   RSA-3072 keypair with the hardware TRNG or mbedTLS entropy. Only the public
   key may leave the device.
3. Derive the `esp_ds_p_data_t` Montgomery parameters from the private key. This
   conversion is an implementation item; ESP-IDF 5.4.4 does not expose a public
   RSA-to-DS helper. It must be tested against a known-answer vector.
4. Generate the 32-byte DS HMAC key from the hardware TRNG. Generate a fresh
   16-byte IV from the TRNG for every record. Both draws stay inside the same
   entropy window as step 2.
5. Call `esp_ds_encrypt_params()` while both the HMAC key and the plaintext DS
   parameters are in RAM. The output is the 1604-byte `esp_ds_data_t`.
6. Write the 1604-byte record plus zero padding to `m4ds` with the section 3.4.1
   alignment rule. Read it back, verify the padding and the erased tail. This
   durable write precedes the `KEY3` burn so that a reset before the burn leaves
   `KEY3` blank and the record replaceable.
7. Write the authenticated `dsign_pending` state record with the public-key
   hash, the `m4ds` record hash and the `attempt_id`. Read it back.
8. Call
   `esp_efuse_write_key(EFUSE_BLK_KEY3, ESP_EFUSE_KEY_PURPOSE_HMAC_DOWN_DIGITAL_SIGNATURE, key, 32)`.
   In ESP-IDF 5.4.4 this writes the key, sets the purpose to 7, sets
   `RD_DIS.BLOCK_KEY3` (bit 35), sets `WR_DIS.BLOCK_KEY3` (bit 26) and sets
   `WR_DIS.KEY_PURPOSE_3` (bit 11) in one batch. If the call fails, stop and
   follow the power-loss matrix in the amendment.
9. Verify `KEY_PURPOSE_3 = 7`, `RD_DIS.BLOCK_KEY3 = 1`, `WR_DIS.BLOCK_KEY3 = 1`
   and `WR_DIS.KEY_PURPOSE_3 = 1`. The key itself cannot be read back; verify it
   by use, not by readback.
10. Burn `WR_DIS.RD_DIS` (bit 0) to freeze the read-disable map. Verify it is 1.
11. Sign a fixed self-test message through the DS peripheral and verify the
    signature against the exported public key. A DS failure is `FAIL`; there is
    no software RSA fallback. The verification must also include a negative
    control: a one-bit change to the self-test digest must be rejected by the
    same verifier. The signature scheme is RSASSA-PKCS1-v1_5 with SHA-256 and
    the 19-byte `DigestInfo` prefix, using the little-endian block that
    `esp_ds_sign()` expects; the station repeats the check with `openssl` on the
    big-endian signature.
12. Zeroise the HMAC key, the RSA private key, the `esp_ds_p_data_t`, the IV, the
    plaintext buffers and every intermediate on every exit path.
13. Write `keys_ready` only after steps 9, 10, 11 and the durable `m4ds` verify
    all pass. Clear `dsign_pending` in the same update. Export the public key
    and `D_ID` only after `keys_ready` is durable.

Step 10 is Decision 3D, not Decision 3C. Decision 3C covers steps 1 to 9:
the identity, the parameter record, the `KEY3` burn and its read protection.
Decision 3D closes only `WR_DIS.RD_DIS`. Decision 3E performs steps 11 to 13
and accepts the hardware signature. This split keeps the
`ALLOW_EFUSE_RD_DIS` window open across the two decisions instead of closing it
silently inside the `KEY3` burn.

Entropy ownership is single-layer. The caller that runs steps 2 to 4 owns one
`bootloader_random_enable()` / `bootloader_random_disable()` pair. The API is not
reference counted, so an inner wrapper must not open a second window. In the
qualification application, stage 5 owns the pair and calls its own key generation,
not `m4_dsign_run()`. In the adapter, `m4_dsign_device_run()` owns the pair and is
the only caller of `m4_dsign_run()`. The two paths are disjoint.

A reset inside step 8 of the device sequence below is the only terminal window.
Section 13.6 of the design defines the exact recovery or quarantine decision
for each observed `KEY3` state. A non-empty `KEY3` that is not fully protected
is never shipped.

The readback at step 9 is deliberately not a key read.
`esp_efuse_key_block_unused()` returns false for a read-disabled block, so the
`esp_efuse_write_key()` call must happen before read protection. Writing a
read-protected block through a lower level API is rejected for this profile
because it is not the supported path.

## 6. Consequences for rotation and recovery

Adopting Option A amends two frozen rows:

| Frozen row | Amendment |
|---|---|
| 6.4 `D_SIGN` rotation | Not supported. `D_SIGN` is fixed for the device lifetime because the HMAC key cannot be recovered. A new identity requires a replacement device. |
| 6.5 lost `D_SIGN` parameters | Not recoverable under the same `KEY3`. The device is replaced. This matches the existing `D_ROOT` loss rule. |

The rest of the identity model is unchanged: `D_ID` is still
`SHA-256(D_SIGN public PEM)[:16]`, the report and challenge signatures still use
RSASSA-PKCS1-v1_5 with SHA-256, and `D_SIGN` is still independent of `D_UNWRAP`
because it is not in the `K_wrap` derivation or the AAD.

## 7. Threat-model statement

Option A adds no escrow. It removes the manufacturing HSM from the D_SIGN trust
path. The residual risks are:

- A compromise of the verified provisioning firmware during step 5 to step 8
  could leak the HMAC key or the D_SIGN private key. This is the same runtime
  window that `D_UNWRAP` accepts, narrowed by Secure Boot and by zeroising.
- A failure between the `KEY3` burn and the disable-bit verification leaves a
  device that must be quarantined and scrapped. It must not be shipped.
- There is no in-field D_SIGN rotation. A compromised D_SIGN is handled by
  replacement and by revoking `D_ID` in the ledger.

Option B would add a per-device HMAC escrow. That is a larger change to the
threat model and is rejected for M4.

## 8. Hardware-qualification mapping

This decision is tested on the sacrificial board in
[`M4-I3-HARDWARE-QUALIFICATION.md`](M4-I3-HARDWARE-QUALIFICATION.md):

- Gate 2 qualifies the software derivation, AES-GCM and RSA logic only. It does
  not qualify the HMAC or DS peripheral.
- Gate 3, check `HQ-3.9`, proves the HMAC peripheral against the burned `KEY2`
  test key.
- Gate 3, check `HQ-3.10`, proves the device-generated D_SIGN sequence, the
  durable `m4ds` and `dsign_pending` order, the `KEY3` burn, the disable-bit
  closure and the DS signing path.
- Gate 3, check `HQ-3.11`, executes the power-loss and partial-burn matrix on
  the sacrificial board.
- Gate 3, check `HQ-3.8`, proves no forbidden disable bit moved and that
  `WR_DIS.RD_DIS` is 1 only after `KEY3` is protected.
- Gate 4, check `HQ-4.5`, proves the retired provisioning image performs no key
  operation, including D_SIGN.

A missing board, key, tool or readback instrument is `BLOCKED`. A wrong disable
bit, a DS verification failure or a writable `KEY3` after step 15 is `FAIL`.

## 9. What this note does not do

- It does not edit `M4-PROVISIONING.md`; the normative amendment is section 13
  of that document. The tag `m4-design-baseline-v1` does not move.
- It does not add an eFuse field, a key block, a partition or a package revision.
- It does not change the revision 2 model package.
- It does not authorize a burn. Every physical step stays `BLOCKED` until the
  hardware qualification procedure passes on a sacrificial board.
