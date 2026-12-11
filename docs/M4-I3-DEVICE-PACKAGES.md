# M4-I3 device-package interfaces

Status: **PROPOSED INTERFACE SPECIFICATION**. This document fixes the wire and
on-flash formats that the host tooling produces and the ESP32-S3 firmware
consumes. It is the contract for the device package that follows the accepted
M4-I3 host milestones.

The semantic authority stays
[`M4-PROVISIONING.md`](M4-PROVISIONING.md). The model package stays
[`MODEL-PACKAGE-FORMAT.md`](MODEL-PACKAGE-FORMAT.md) revision 2. This document
adds no model-package revision, no on-device key, no eFuse field, no partition
and no generation. It adds one station-side manufacturing authorisation key,
`P_MFG`, whose digest is pinned in station policy and which never enters the
device. Where the two documents meet, this one names the exact revision 2
artifact and does not re-encode it.

Two decisions refine the design:

- Design revision 2, amendment A1, is section 13 of
  [`M4-PROVISIONING.md`](M4-PROVISIONING.md). It adopts the device-generated
  `D_SIGN` sequence and the amended `KEY3` order.
  [`M4-I3-DSIGN-SEQUENCE.md`](M4-I3-DSIGN-SEQUENCE.md) records the supporting
  decision. `D_SIGN` implementation and every `KEY3` burn remain `BLOCKED` until
  Gate 2 and Gate 3 pass on a disposable qualification device.
- [`M4-I3-REPLICA-IMAGE.md`](M4-I3-REPLICA-IMAGE.md) fixes the exact-generation
  Option A replica rule.

The tag `m4-design-baseline-v1` stays on design revision 1 and does not move.

## 1. Common conventions

| Rule | Value |
|---|---|
| Text encoding | ASCII. Canonical JSON is UTF-8 with ASCII-only content. |
| Canonical JSON | `json.dumps(body, sort_keys=True, separators=(",", ":"), ensure_ascii=True)`. No whitespace, keys sorted, integers in decimal. |
| Digest fields in JSON | Lowercase hex, `2 * n` characters. |
| Envelope byte order | Big-endian for header integers unless the table says little-endian. |
| On-flash byte order | Little-endian for the provisioning state and generation records, matching the M4-I2 and WP3 records. |
| Domain separation | Every authenticated structure carries an ASCII domain string. A JSON structure uses its `schema` field; a binary structure uses an explicit domain prefix. A tag or signature cannot be moved to another structure. |
| Binary signature preimage | `signature_input = ASCII(domain) || body`, with the signature field removed from `body`. This document names the domain for each binary structure. |
| JSON signature preimage | The canonical bytes of the object with the top-level `manifest_sha256` self-field and any detached signature field removed. Nested digests such as `blob_sha256` and `p_root_sha256` are ordinary signed fields and are not removed. The `schema` string is the domain. |
| RSA signature profile | RSASSA-PKCS1-v1_5 with SHA-256, 3072-bit key, 384-byte big-endian signature. |
| Unknown version | Reject with `BLOCKED` before any field is trusted. |
| Missing input | `BLOCKED`. Never a silent pass. |
| Present but wrong | `FAIL`. The operation is refused and no state changes. |
| Readback | Every write is read back and compared before the next step. |
| Zeroisation | Any plaintext private key, DEK, `K_wrap`, `K_state` or `K_floor` is zeroised on every exit path. |
| Non-ASCII | The source and every emitted document must be ASCII with no em dashes. |

Error vocabulary, used by every interface and every qualification test:

| Verdict | Meaning |
|---|---|
| `PASS` | The interface validated and the operation completed. |
| `FAIL` | A present interface, field, signature, hash, length or policy check is wrong. The operation is refused. |
| `BLOCKED` | A required input, key, backend, board or instrument is missing. No safe decision is possible and no state changes. |
| `SKIPPED` | A qualification test that does not apply, with the reason recorded. Not used for a missing input. |

## 2. Interface summary

| Interface | Canonical form | Version | Max length | Authentication | Producer | Consumer | Host status |
|---|---|---|---|---:|---|---|---|---|
| Factory manifest | Canonical JSON | `m4-factory-manifest/v1` | 8192 B | `P_MFG` signature over canonical bytes, `P_MFG` digest pinned in station policy | Manufacturing HSM | Station, operator | `tools/m4_factory.py` builds and verifies; `host/check_m4_factory.sh` is the gate |
| Provisioning record | Canonical JSON body plus detached signature | `m4-provisioning-manifest/v1` | 4096 B body, 384 B signature | `P_REL` RSA-3072 PKCS#1 v1.5 SHA-256 | Station | Device, ledger | WP1 body in `tools/m4_manifest.py`; migrated generation block (section 4) |
| `D_UNWRAP` package | Binary blob at `m4keys` offset 0 | `format_version = 1` | 2096 B stored | AES-256-GCM under `K_wrap` | Device, copied to station | Device | Record in `m4_unwrap.c` |
| `D_SIGN` package | Raw `esp_ds_data_t` at `m4ds` offset 0, plus public export | `esp_ds_data_t`, DS generation 1 | 1616 B stored, 4096 B export | DS peripheral HMAC key, `P_REL` for export | Device | Device, station ledger | Sequence in `M4-I3-DSIGN-SEQUENCE.md`; implementation `BLOCKED` |
| Release authorization | `M4RC` chain plus release record plus revision 2 manifest | `M4RC` 1, `m4-release-record/v1` | 910 B chain, 1024 B record, model package unchanged | `P_ROOT` then `P_REL` | Publisher | Device | Host tools in `tools/m4_release_auth.py`; `host/check_m4_release_auth.sh` is the gate |
| Device state | 128-byte record, two slots | `record_version = 1` | 128 B per slot | HMAC-SHA256 under `K_state` | Device | Device | `m4_provisioning_state.c` |
| OTA package | ESP-IDF Secure Boot v2 image plus revision 2 model package | Secure Boot v2, image `secure_version` | Partition bound | Secure Boot v2, `P_REL` for the model | Publisher | Bootloader, device | Host model in `m4_ota_model.c`, device path blocked |

## 3. Factory manifest

Purpose: state what silicon and configuration the station expects, which eFuse
bits the ceremony may touch, and which policy the device and station must agree
on. It is a station and bench artifact. It is not written to the device.

Canonical encoding: canonical JSON, schema `m4-factory-manifest/v1`.

| Field | Type | Rule |
|---|---|---|
| `schema` | string | `m4-factory-manifest/v1` |
| `created_unix` | int | Positive Unix seconds |
| `device_class` | string | Non-empty, matches the provisioning record |
| `expected_silicon.chip_family` | string | `esp32s3` |
| `expected_silicon.chip_revision_min/max` | int | Inclusive range |
| `expected_silicon.flash_size_bytes` | int | Exact size |
| `expected_silicon.mac_oui` | 3-byte hex | OUI prefix, 6 lowercase hex characters. The per-device MAC is in the provisioning record. |
| `efuse_allocation[]` | array | One entry per field: `block`, `field`, `bit_start`, `bit_len`, `purpose`, `read_protect`, `write_protect`, `burn_stage` |
| `firmware.secure_boot_version` | int | `2` |
| `firmware.active_digest_slot` | int | `0` |
| `firmware.standby_digest_slot` | int | `1` |
| `firmware.revoked_digest_slot` | int | `2` |
| `firmware.flash_encryption` | bool | `true` |
| `firmware.anti_rollback` | bool | `true` |
| `firmware.rollback_enable` | bool | `true` |
| `firmware.partition_table_sha256` | 32-byte hex | Exact partition table hash |
| `policy.max_generation` | int | `16` |
| `policy.versions_per_generation` | int | `1024` |
| `policy.model_cap` | int | `16384` |
| `policy.blob_format_version` | int | `1` |
| `policy.domains` | object | The ASCII domain strings from this document |
| `policy.key_algorithms` | object | `D_UNWRAP`, `D_SIGN`, `P_ROOT`, `P_REL`, `P_MFG`, `P_SB_*` |
| `publishers.p_root_sha256` | 32-byte hex | `P_ROOT` fingerprint |
| `publishers.p_rel_sha256` | 32-byte hex | `P_REL` fingerprint |
| `manifest_sha256` | 32-byte hex | SHA-256 of the canonical preimage: the body with this field removed |

Version: `schema` changes when a field is added, removed or reinterpreted.

`policy.domains` uses the short names `factory_manifest`,
`provisioning_manifest`, `m4rc_chain`, `release_record`, `d_unwrap_blob`,
`d_sign_package`, `id_challenge` and `device_report`. Each maps to the exact
ASCII domain named in this document. `policy.key_algorithms` uses the seven
role names in the table and maps each to a non-empty ASCII algorithm
identifier. The host tool enforces both key sets; a missing or extra name is
`FAIL`.

`publishers.p_root_sha256`, `publishers.p_rel_sha256` and the out-of-band
`P_MFG` pin are SHA-256 over the DER SubjectPublicKeyInfo of the corresponding
RSA-3072 public key.

Maximum length: 8192 bytes. Unknown fields are rejected, not ignored.

Authentication: `manifest_sha256` and the detached signature cover the same
canonical preimage, the body with `manifest_sha256` removed. The signature is
`P_MFG` RSASSA-PKCS1-v1_5 with SHA-256, 3072-bit, over
`ASCII("m4-factory-manifest/v1") || canonical_preimage`. The station pins the
`P_MFG` SHA-256 digest in immutable station policy. The manifest does not name
its own signing key, and a key named inside the manifest is not trusted. The
`publishers` fields name only the release-side `P_ROOT` and `P_REL`; the
`P_MFG` digest is out of band.

Error handling: a missing manifest is `BLOCKED`. A bad hash, signature, schema,
chip identity or allocation conflict is `FAIL`. The ceremony does not start on
`FAIL`.

Power-loss behaviour: the manifest is read-only on the host and the station. It
is never written to the device, so it has no device power-loss state.

Device contract: the firmware reports its chip family, revision, flash size,
MAC, Secure Boot digest slots and partition table hash. The station compares
them with the manifest before any burn.

Host implementation: [`tools/m4_factory.py`](../tools/m4_factory.py) builds,
seals and signs the manifest, and writes `manifest.json`, `manifest.canonical`,
`manifest.sha256` and a 384-byte `manifest.sig`. Verification rejects unknown
fields, an allocation conflict, a size overflow, a bad hash and a bad
signature, and requires the pinned `P_MFG` digest. `manifest.canonical` and
`manifest.sha256` are checked when present. The tool generates no production
key and touches no board. `host/check_m4_factory.sh` is the host gate.

## 4. Provisioning record

Purpose: bind the device identity, the `D_UNWRAP` blob header, the eFuse
summary, the generation and the policy to one `P_REL` signature. It is the
object the station signs and the ledger stores.

Canonical form:

```
provisioning-record/
  manifest.json      canonical JSON body, schema m4-provisioning-manifest/v1
  manifest.canonical canonical preimage, optional sidecar
  manifest.sha256    lowercase hex SHA-256 of the canonical preimage
  manifest.sig       detached P_REL signature, 384 bytes
```

`manifest.json` is authoritative. `manifest.canonical` and `manifest.sha256`
are cross-checks: when present they must match the bytes the verifier derives
from `manifest.json`, and a mismatch is `FAIL`. The writer emits all four files
so the station can archive the exact preimage.

The body fields are the WP1 fields from
[`tools/m4_manifest.py`](../tools/m4_manifest.py), with the corrected generation
block below:

| Field | Rule |
|---|---|
| `schema` | `m4-provisioning-manifest/v1` |
| `lifecycle_state` | `provisioned` |
| `device_class`, `device_mac`, `station_id` | Validated strings, MAC in `aa:bb:cc:dd:ee:ff` |
| `provisioned_unix` | Positive Unix seconds |
| `efuse_summary_sha256` | 32-byte hex digest of the readback summary |
| `generation.security_generation` | `G_hw`, `0..16`. `0` at factory provisioning. |
| `generation.release_record_generation` | `R = floor(model_version / 1024)`, `1..16` at the factory |
| `generation.min_security_generation` | Equal to `release_record_generation` |
| `generation.model_floor` | `C(R) = 1024 * R`, the model floor, not `C(G_hw)` |
| `generation.model_version_min/max` | `[C(R), min(C(R) + 1023, 16384)]` |
| `generation.terminal` | `security_generation == 16` |
| `model_version` | `1024..16384`, inside the `release_record_generation` interval |
| `secure_boot.active_digest_sha256` | Slot 0 digest |
| `secure_boot.standby_digest_sha256` | Slot 1 digest |
| `secure_boot.active_slot/standby_slot/revoked_slot` | `0`, `1`, `2` |
| `keys.d_unwrap_public_pem` | SPKI PEM |
| `keys.d_unwrap_public_sha256` | SHA-256 of the PEM bytes |
| `keys.d_id_public_pem` | `D_SIGN` SPKI PEM |
| `keys.d_id_public_sha256` | SHA-256 of the PEM bytes |
| `keys.d_id` | `SHA-256(D_SIGN public PEM)[:16]`, lowercase hex |
| `d_unwrap_blob.format_version` | `1` |
| `d_unwrap_blob.device_key_generation` | `1` |
| `d_unwrap_blob.key_algorithm` | `1` |
| `d_unwrap_blob.ciphertext_len` | `1..2048` |
| `d_unwrap_blob.nonce` | 12-byte hex, not all zero |
| `d_unwrap_blob.blob_len` | `28 + ciphertext_len + 16` |
| `d_unwrap_blob.stored_len` | `align_up(blob_len, 16)` |
| `d_unwrap_blob.blob_sha256` | SHA-256 of the stored bytes `[0, stored_len)`, including the zero padding. The erased `0xFF` tail is excluded. |
| `manifest_sha256` | SHA-256 of the canonical preimage: the body with this field removed |

The WP1 builder emits the block above. `generation.security_generation` is
`G_hw`, so the factory case is `G_hw = 0` with a generation-1 model in
`1024..2047`. `generation.release_record_generation` and
`generation.min_security_generation` are derived from `model_version`, and
`generation.model_floor` is `C(R)`, not `C(G_hw)`. The legacy fields
`generation.floor` and `generation.release_key_generation` are rejected, not
accepted as aliases. The WP1 host gate proves the migrated encoding and the
legacy-field rejection.

Version: `schema` changes when a field is added, removed or reinterpreted.

Maximum length: 4096 bytes for the canonical body. The test manifest with two
RSA-3072 PEM keys is 2140 bytes. The detached signature is 384 bytes.

Authentication: `P_REL` signs `ASCII("m4-provisioning-manifest/v1") ||
canonical_preimage` with RSASSA-PKCS1-v1_5 SHA-256, where the preimage is the
body with `manifest_sha256` removed. `manifest_sha256` covers the same preimage.
The device verifies the signature before trusting any field. `D_ID` is derived
from the `D_SIGN` public key, not asserted by the station. The provisioning
record stays on the release authority `P_REL`; the manufacturing authority
`P_MFG` signs the factory manifest, not this record.

Error handling: a missing body or signature is `BLOCKED`. A bad signature,
hash, generation interval, key digest or blob descriptor is `FAIL`. The device
does not write the `provisioned` state on `FAIL`.

Host implementation: [`tools/m4_provisioning_record.py`](../tools/m4_provisioning_record.py)
writes the four record files, checks the canonical and digest sidecars, rejects
unknown fields, re-derives the generation block, enforces the 4096-byte body
limit and verifies the detached signature against an expected `P_REL` public
key. The verifier never trusts a key named by the record; the caller supplies
the expected PEM and may pin its DER SubjectPublicKeyInfo SHA-256. The key
identity check reuses `tools/m4_identity.py`. `host/check_m4_record.sh` is the
host gate and runs with ephemeral RSA-3072 test keys only.

Power-loss behaviour: the record is station-side storage. The device writes
only the `provisioned` state after the station commits. A lost station response
is retried with the same `manifest_sha256`; the identity is never regenerated.

Device contract: the device exports the public keys, blob header and blob hash,
and proves `D_SIGN` possession with a station nonce. The station signs, the
ledger records `D_ID`, and the device stores the record hash for audit.

## 5. `D_UNWRAP` package

Purpose: carry the `D_UNWRAP` RSA-3072 private key at rest, encrypted under the
device-only `K_wrap`, and bind it to one device.

On-flash form: one record at `m4keys` offset 0, from section 3.4 and 3.4.1.

| Offset | Size | Field | Encoding |
|---:|---:|---|---|
| 0 | 4 | `magic` | ASCII `M4UB` |
| 4 | 2 | `format_version` | `1`, big-endian |
| 6 | 2 | `device_key_generation` | `1`, big-endian |
| 8 | 1 | `key_algorithm` | `1` = RSA-3072 PKCS#8 DER |
| 9 | 1 | `flags` | `0` |
| 10 | 12 | `nonce` | TRNG, not all zero |
| 22 | 2 | `reserved` | `0`, big-endian |
| 24 | 4 | `ciphertext_len` | `1..2048`, big-endian |
| 28 | `ciphertext_len` | `ciphertext` | AES-256-GCM |
| `28 + ciphertext_len` | 16 | `tag` | AES-256-GCM |
| `blob_len` | 0..15 | zero padding | Storage alignment |
| `stored_len..4096` | rest | erased `0xFF` | No second record |

Version: `format_version` changes if the header, AAD, cipher, tag length or
plaintext encoding changes. The loader rejects every unknown version. The
device stores the active `device_key_generation` and rejects a mismatch.

Maximum length: `blob_len <= 2092`, `stored_len <= 2096`, partition 4096 bytes.

Authentication: AES-256-GCM under
`K_wrap = HMAC-SHA256(D_ROOT, "m4/unwrap-key/v1")`. The AAD is the 19-byte
ASCII domain `m4/d-unwrap-blob/v1` followed by the 28-byte header. The tag
authenticates the nonce, algorithm, generation and length, not only the
ciphertext. The provisioning record's `blob_sha256` additionally covers the
stored bytes `[0, stored_len)`, so the zero padding is bound by the signed
descriptor even though the GCM tag does not cover it.

Device binding: `K_wrap` is unique per device and is not stored. A blob from
another device fails the tag check. No public device identifier is needed in
the AAD.

Error handling: a bad magic, version, algorithm, flags, reserved, nonce,
length, padding, erased tail or tag is `FAIL`. A missing `D_ROOT`, HMAC
peripheral or partition is `BLOCKED`. A second record or trailing data is
`FAIL`.

Power-loss behaviour: the writer erases the partition, writes one aligned
record, reads back the whole stored length including zero padding, and reads the
tail raw to confirm `0xFF`. A torn write is detectable. Before `keys_ready` it
may be regenerated because no public key has left the device. After
`keys_ready` it must not be regenerated; a missing or corrupt record is `FAIL`
and the device stays in provisioning without minting a new identity.

Device contract: load the header, validate it, unseal once to verify, unwrap
the package DEK with RSA-OAEP-SHA256, and zeroise the private key and
intermediates before inference starts.

Host and device implementation: [`components/m4_provisioning/m4_unwrap.c`](../components/m4_provisioning/m4_unwrap.c)
is the pure record core. [`components/m4_unwrap_port`](../components/m4_unwrap_port)
is the compile-checked ESP-IDF port: it maps seal and open to mbedTLS
AES-256-GCM, nonces to `esp_fill_random`, and `K_wrap` to
`esp_hmac_calculate` over eFuse `KEY2`. The port decrypts into scratch and
copies only after the tag verifies, zeroises key material through a volatile
pointer, and reads no eFuse field directly. Its compile record is
`logs/m4/unwrap-port/build-check.json`; `host/check_m4_unwrap_port.sh` is the
gate. The port is not board-qualified and does not authorise unsealing.

## 6. `D_SIGN` package

Purpose: carry the encrypted DS RSA-3072 parameters on the device and export
the public identity to the station and ledger. The private DS key is never
exported in plaintext.

On-flash form: one raw `esp_ds_data_t` record at `m4ds` offset 0, from section
3.4.1.

| Property | Value |
|---|---|
| Record | `esp_ds_data_t` as defined by ESP-IDF 5.4.4 for the S3 |
| Size on S3 | 1604 bytes, proving `ESP_DS_SIGNATURE_MAX_BIT_LEN = 4096` |
| Stored length | `align_up(1604, 16) = 1616` bytes |
| Padding | Zero from 1604 to 1616 |
| Tail | Erased `0xFF` from 1616 to the 4096-byte partition end |
| Partition | `m4ds`, `data`, encrypted, 4096 bytes |

The on-flash record has no M4 header. Its version is the frozen
`esp_ds_data_t` layout of ESP-IDF 5.4.4 plus `device_key_generation = 1` and
`ds_key_generation = 1` recorded in the provisioning record.

Station export form:

```
d-sign-package/
  d_sign.json        canonical JSON descriptor, schema m4-d-sign-package/v1
  ds.bin             raw esp_ds_data_t record, 1604 bytes
  d_sign.sha256      SHA-256 of ds.bin
  d_sign.sig         detached P_REL signature, 384 bytes
```

`d_sign.json` fields:

| Field | Rule |
|---|---|
| `schema` | `m4-d-sign-package/v1` |
| `ds_key_generation` | `1` |
| `ds_record_len` | `1604` |
| `d_id` | `SHA-256(D_SIGN public PEM)[:16]` |
| `d_sign_public_pem` | `D_SIGN` SPKI PEM |
| `ds_record_sha256` | SHA-256 of the raw record |

Version: the on-flash layout changes only with an ESP-IDF `esp_ds_data_t`
change, which is a new hardware profile, not an M4 revision. The export
`schema` changes when a field is added, removed or reinterpreted.

Maximum length: 1616 bytes stored on the device, partition 4096. The export
package is at most 4096 bytes.

Authentication: the DS peripheral uses the eFuse `KEY3` HMAC key and the
AES-encrypted `esp_ds_data_t` to produce a raw RSA-3072 signature. The plaintext
private key is never available to software. `D_SIGN` is device-generated and
`KEY3` is burned by the verified provisioning firmware, per
[`M4-I3-DSIGN-SEQUENCE.md`](M4-I3-DSIGN-SEQUENCE.md). The station export is
authenticated by `P_REL` and by the provisioning record. `D_ID` is proven by
the challenge signature, not by the export alone.

Signing contract: for a message `m` in a named domain, the device signs
`EMSA-PKCS1-v1_5(SHA-256(ASCII(domain) || m))` with RSASSA-PKCS1-v1_5 and
returns a 384-byte big-endian signature. To call the DS peripheral the firmware
word-reverses the encoded 384-byte block to the little-endian order that
`esp_ds_start_sign()` requires and reverses the 384-byte result back to
big-endian. The DS peripheral checks the PKCS#1 v1.5 padding and digest and
returns `ESP_ERR_HW_CRYPTO_DS_INVALID_PADDING` or
`ESP_ERR_HW_CRYPTO_DS_INVALID_DIGEST` on a mismatch; both are `FAIL`, and there
is no software RSA fallback.

Challenge transcript: the provisioning challenge is
`m4/id-challenge/v1 || nonce[32] || D_ID[16] || G_hw[2, big-endian]`, signed in
the `m4/id-challenge/v1` domain. The verifier rebuilds these exact bytes and
checks the returned signature against the `D_SIGN` public key. The nonce is a
fresh 32-byte station value, recorded with the transcript. A replayed nonce or
a substituted `D_ID` is `FAIL`. The measurement report uses the separate domain
`m4/device-report/v1` over the tagged report fields in
[`M4-PROVISIONING.md`](M4-PROVISIONING.md) section 7.1.

Error handling: a missing DS block, HMAC key or `esp_ds_data_t` is `BLOCKED`. A
bad signature, a wrong `D_ID`, a non-zero padding or a non-erased tail is
`FAIL`. A DS signing failure is `FAIL`; the device does not fall back to a
software private key.

Power-loss behaviour: erase, write one aligned record, read back, and verify
the padding and the erased tail. A torn write before the `KEY3` burn is
regeneratable. After the `KEY3` burn the HMAC key is unrecoverable, so a torn
write or a lost record is `FAIL` and the device is quarantined and replaced. The
device must never regenerate `D_SIGN` after `keys_ready`, and the same `KEY3`
cannot re-create the identity.

Device contract: the DS peripheral signs the station nonce and measurement
reports. The device exports `D_SIGN` public PEM and `D_ID` only after
`keys_ready` is durable.

## 7. Release authorization

Purpose: prove that a model package and its generation are authorised by the
publisher chain. It is a set of three artifacts.

### 7.1 `P_ROOT` chain

Binary `M4RC`, big-endian.

| Offset | Size | Field | Rule |
|---:|---:|---|---|
| 0 | 4 | `magic` | ASCII `M4RC` |
| 4 | 2 | `version` | `1` |
| 6 | 2 | `flags` | `0` |
| 8 | 4 | `generation` | `0..16` |
| 12 | 2 | `p_rel_public_len` | `1..512`, big-endian |
| 14 | `p_rel_public_len` | `p_rel_public` | DER SPKI |
| 14 + len | 384 | `p_root_signature` | PKCS#1 v1.5 SHA-256 |

Signature preimage: `ASCII("m4/m4rc-chain/v1") || body`, where `body` is bytes
`[0, 14 + p_rel_public_len)` exactly, including `magic`, `version`, `flags`,
`generation`, `p_rel_public_len` and `p_rel_public`, and excluding
`p_root_signature`. `p_root_signature` is RSASSA-PKCS1-v1_5 SHA-256 under
`P_ROOT`, 384 bytes big-endian. `P_ROOT` is the SHA-256 digest compiled into
the signed firmware; the chain is not trusted from any other key.

Maximum 910 bytes (`14 + 512 + 384`). A chain for another generation is
rejected before any field is trusted. A chain whose `generation` is not equal to
the release-record and model release generation is `FAIL`.

### 7.2 Release record

Canonical JSON, schema `m4-release-record/v1`.

| Field | Rule |
|---|---|
| `schema` | `m4-release-record/v1` |
| `model_id` | 32-byte hex |
| `model_version` | `1024..16384` |
| `package_root` | 32-byte hex, equals the revision 2 package root |
| `min_security_generation` | `floor(model_version / 1024)` |
| `release_record_generation` | Signed and immutable; equal to `min_security_generation` |
| `release_record.sig` | Detached 384-byte `P_REL` signature over the canonical body, stored as a sidecar and not part of the body |

Maximum 1024 bytes. Authenticated by `P_REL` over
`ASCII("m4-release-record/v1") || canonical_preimage`, where the preimage is the
body with any top-level self-digest field removed. The signature covers
`release_record_generation`; the device never recomputes that field from the
installed model.

### 7.3 Model package

The model package is `MODEL-PACKAGE-FORMAT.md` revision 2, unchanged:

```
manifest.bin    header, entry table, envelope, P_REL signature
payload.bin     concatenated tile records
```

This interface adds no field, no revision and no cap to revision 2. The
manifest header, entry table, envelope, tile records and completeness roots are
exactly those of revision 2.

### 7.4 Generation acceptance sequence

The device applies these checks in order. The first failure stops acceptance and
makes no persistent change.

1. Verify the `P_ROOT` chain signature, then the `P_REL` release-record
   signature, then the revision 2 package signature.
2. Decode `G_hw` from the raw 16-bit `SECURE_VERSION` field. A non-prefix value
   is `FAIL`.
3. Compute `min_security_generation = floor(model_version / 1024)`. Reject
   `model_version < 1024` or `model_version > 16384`.
4. Reject `model_version < C(G_hw)`. This is the hardware anti-rollback floor.
5. Require `release_record_generation == min_security_generation ==
   chain_generation`. A mismatch is `FAIL`.
6. Compute `G_target = max(G_hw, min_security_generation)`. Reject
   `G_target > 16` or `C(G_target) > 16384`.
7. If `G_target > G_hw`, complete the staged transition to `G_target` and
   commit the generation record before running the model. A release at or below
   `G_hw` runs only after the revision 2 package signature verifies.

Terminology:

| Name | Meaning |
|---|---|
| `G_hw` | Decoded eFuse `SECURE_VERSION`, `0..16` |
| `min_security_generation` | `floor(model_version / 1024)`, `1..16` |
| `release_record_generation` | Signed, immutable release-record field |
| `chain_generation` | Decoded `M4RC.generation` |
| `G_target` | `max(G_hw, min_security_generation)` |

Version: `M4RC` and `m4-release-record/v1` change only with a deliberate
interface revision. Revision 2 does not change.

Maximum length: chain 910 bytes, release record 1024 bytes. The model package
is bounded by its revision 2 header and the model partition; this interface
adds no new cap.

Authentication: `P_ROOT` verifies the chain and establishes `P_REL`; `P_REL`
signs the release record and the revision 2 manifest. The device verifies the
chain first, then the release record, then the package signature.

Error handling: a missing chain, release record or signature is `BLOCKED`. A
generation mismatch, `model_version < C(G_hw)`, `G_target > 16`, a bad
`package_root` or a bad signature is `FAIL`. The device does not unwrap the DEK
before the package signature is valid.

Power-loss behaviour: read-only. The device records the accepted
`release_record_generation` only after the advance commits. A reset during
verification restarts verification; no partial acceptance is stored.

Host implementation: [`tools/m4_release_auth.py`](../tools/m4_release_auth.py)
builds and parses the `M4RC` chain, verifies it under an expected `P_ROOT`
public key with an optional pinned digest, builds and verifies the canonical
`m4-release-record/v1` body with its detached `P_REL` signature, and applies the
section 7.4 generation sequence against a supplied `G_hw`. The record check
reuses the generation rules in `tools/m4_identity.py`. The verifier never
trusts a key named by an artifact. `host/check_m4_release_auth.sh` is the host
gate; it uses ephemeral RSA-3072 test keys and the model package is not
re-encoded.

## 8. Device state

Purpose: carry the five-state provisioning lifecycle and the identity digest
across power loss. The eFuse `G` remains the authoritative retirement signal;
the state record never overrides `G` or `C`.

On-flash form: two 128-byte records in NVS, from WP3. Little-endian.

| Offset | Size | Field | Rule |
|---:|---:|---|---|
| 0 | 4 | `magic` | ASCII `M4ST` |
| 4 | 2 | `record_version` | `1` |
| 6 | 2 | `state` | `0..4`: `blank`, `keys_ready`, `provisioned`, `production_pending`, `production_active` |
| 8 | 2 | `flags` | Bit 0 active hint, bit 1 anchor pending, other bits zero |
| 10 | 2 | `reserved` | `0` |
| 12 | 4 | `security_generation` | `G`, `0..16` |
| 16 | 4 | `model_version` | `1024..16384` for a committed record; `0` only for a blank state |
| 20 | 4 | `release_key_generation` | Frozen NVS name for `release_record_generation`, `0..16` |
| 24 | 8 | `counter` | Monotonic, little-endian |
| 32 | 32 | `identity_digest` | SHA-256 of the `D_SIGN` public PEM |
| 64 | 32 | `prev_hash` | SHA-256 of the record it replaces |
| 96 | 32 | `hmac` | HMAC-SHA256 under `K_state` over bytes 0..95 |

Version: `record_version` changes when a field is added, removed or
reinterpreted. The loader rejects unknown versions.

Maximum length: 128 bytes per record, two slots. The NVS container is at most
512 bytes including framing.

Authentication: HMAC-SHA256 under
`K_state = HMAC-SHA256(D_ROOT, "m4/provisioning-state/v1")`, verified before any
field is trusted. The `prev_hash` chain detects a mixed pair of slots. The width
of `counter` and the two slots tolerate a torn NVS update. The port stores the
two 128-byte slots as `slot0` and `slot1` blobs in the dedicated `m4state` NVS
namespace, separate from the M4-I2 generation partition and its floor slots.
`K_state` authenticates the record; it does not encrypt it, so the state fields
are integrity-protected but readable.

Error handling: a bad magic, version, state, reserved bytes, counter or HMAC is
`FAIL` for that slot. If both slots are invalid, the device uses `C` as the
floor and does not re-enable provisioning. A missing `D_ROOT` or NVS partition
is `BLOCKED`.

Power-loss behaviour: a state write is a single slot with `counter + 1` and
`prev_hash = SHA-256(active slot)`, read back and verified. A torn write leaves
the other slot valid; the higher counter wins. A replayed older record cannot
lower `G` or re-enable provisioning, because the provisioning image checks
`G >= 1` from eFuse before trusting any record. A committed identity is never
regenerated.

Device contract: the provisioning firmware exports only after `keys_ready` is
durable. The production firmware writes `production_pending` before the OTA
selection and `production_active` after acceptance. The state record is
separate from the M4-I2 generation record and must not override it.

Host and device implementation: [`components/m4_provisioning/m4_provisioning_state.c`](../components/m4_provisioning/m4_provisioning_state.c)
is the pure record core and owns every lifecycle rule. [`components/m4_state_port`](../components/m4_state_port)
is the compile-checked ESP-IDF port: it stores the two 128-byte slots as NVS
blobs, derives `K_state` with `esp_hmac_calculate` over eFuse `KEY2`, seals and
verifies with mbedTLS HMAC-SHA256, and hashes with mbedTLS SHA-256. Identity
presence, the identity digest and the power-loss injection point are caller
callbacks, so the port never guesses whether `m4keys` or `m4ds` hold a
committed identity. Its compile record is `logs/m4/state-port/build-check.json`;
`host/check_m4_state_port.sh` is the gate. The port is not board-qualified and
does not authorise an NVS write, `K_state` derivation or a state transition.

## 9. OTA package

Purpose: deliver the provisioning and production firmware images and the
revision 2 model package, under Secure Boot and the generation rules.

### 9.1 Firmware image

The firmware image is an ESP-IDF application image with a Secure Boot v2
signature:

| Property | Rule |
|---|---|
| Signature | Secure Boot v2, RSA-3072, PKCS#1 v1.5 SHA-256 |
| Signing key | `P_SB_ACTIVE` in digest slot 0, or `P_SB_STANDBY` in slot 1 after migration |
| `app_desc.secure_version` | Provisioning image `0`; production and replica images exactly `G_target`; terminal decommission image `16` only in the WP6 ceremony |
| Partition | `ota_0` or `ota_1`, plus `otadata` |
| Model package | Revision 2, unchanged, in the model partition |

The exact-generation rule is mandatory. A `VALID` inactive image with
`secure_version > G_target` would advance the hardware counter when the
bootloader selects it. See
[`M4-I3-REPLICA-IMAGE.md`](M4-I3-REPLICA-IMAGE.md).

Version: the Secure Boot v2 format and the ESP-IDF image format. An M4 change
does not re-encode the image; it changes `secure_version`, the signed content
or the partition table under a new build.

Maximum length: the OTA partition size from the partition table. This interface
adds no cap.

Authentication: Secure Boot v2 over the firmware image. The model package is
authenticated by `P_REL` under the revision 2 rules. The device checks
`app_desc.secure_version >= G_hw` before boot, and the Option A planner requires
exact equality for the inactive partner.

Error handling: a bad signature, a bad hash or a missing image is `FAIL`. A
missing board or a missing image to measure is `BLOCKED`. `esp_ota_set_boot_partition()`
on a target below the eFuse generation erases the target and returns
`ESP_ERR_OTA_SMALL_SEC_VER`; the device must not call it on a lower-version
target.

Power-loss behaviour:

- `otadata` has two sectors with a sequence number and CRC; the bootloader uses
  the valid entry with the highest sequence.
- A `NEW` entry becomes `PENDING_VERIFY`, then `VALID` after acceptance or
  `ABORTED` on the next boot if it was not confirmed.
- A reset marks an unconfirmed image `ABORTED` and excludes it from selection.
- If no `otadata` entry survives, the all-partition fallback scans the slots in
  order and applies anti-rollback per slot.
- The provisioning image is retired by `G >= 1`; a replayed pre-production
  state snapshot cannot re-enable it.

Device contract: the production image writes `production_pending` before the
OTA selection, stages the generation record, advances `G` through the ESP-IDF
anti-rollback lifecycle, writes `production_active`, and then marks the image
valid. The device never calls `esp_efuse_update_secure_version()` directly from
application code.

Host and device implementation: [`components/m4_provisioning/m4_ota_model.c`](../components/m4_provisioning/m4_ota_model.c)
is the pure model of selection, anti-rollback and the ordered Option A
transition. [`components/m4_ota_port`](../components/m4_ota_port) is the
compile-checked read-only observation port: it reads the `otadata` partition,
checks each entry's CRC with `esp_rom_crc32_le(UINT32_MAX, &ota_seq, 4)`, reads
each `ota_0` and `ota_1` descriptor, verifies each present image silently and
reports the running slot. It never writes flash, never calls
`esp_ota_set_boot_partition`, never marks an image valid and never touches
eFuse. Its compile record is `logs/m4/ota-port/build-check.json`;
`host/check_m4_ota_port.sh` is the gate. The port is observation only and does
not authorise the Option A transition.

## 10. Cross-interface invariants

1. `D_ID = SHA-256(D_SIGN public PEM)[:16]`, and
   `identity_digest = SHA-256(D_SIGN public PEM)`.
2. The provisioning record's `d_unwrap_blob` descriptor matches the stored
   blob, including `format_version`, `device_key_generation`,
   `ciphertext_len`, `nonce` and `blob_sha256`.
3. The `D_UNWRAP` and `D_SIGN` records are one record per partition, with zero
   padding and an erased tail.
4. `min_security_generation = floor(model_version / 1024)` and
   `release_record_generation = min_security_generation`.
5. `chain_generation = release_record_generation`,
   `G_target = max(G_hw, min_security_generation)`, `G_target <= 16`,
   `C(G_target) <= 16384`, and `model_version >= C(G_hw)`.
6. The Option A inactive partner is the production image with
   `app_desc.secure_version = G_target` exactly.
7. The state record's `security_generation` is at most `G` for a committed
   record and may equal `G_target` only while `anchor_advance_pending` is set.
8. The revision 2 model package is referenced verbatim; no interface here adds
   a revision 2 field.

## 11. Host artifacts and next implementation steps

| Interface | Existing artifact | Next step |
|---|---|---|
| Factory manifest | `tools/m4_factory.py` | Implemented: emit and verify `m4-factory-manifest/v1` under `P_MFG`; `host/check_m4_factory.sh` is the gate |
| Provisioning record | `tools/m4_provisioning_record.py`, `tools/m4_manifest.py`, `tools/m4_identity.py` | Implemented: emit the four-file record, re-derive the generation block, verify the sidecars and the detached `P_REL` signature; `host/check_m4_record.sh` is the gate |
| `D_UNWRAP` package | `m4_unwrap.c`, `m4_unwrap_port.c`, `tools/m4_manifest.py` | Implemented: stored-bytes hash and a compile-checked mbedTLS, TRNG and HMAC port; add the flash read/write adapter and qualify on hardware |
| `D_SIGN` package | `components/m4_dsign_qual`, `tools/m4_dsign_device_build.py` | Compile-checked qualification adapter and the pure sequence; execution stays `BLOCKED` until hardware qualification |
| Release authorization | `tools/m4_release_auth.py` | Implemented: build and verify the `M4RC` chain, the `m4-release-record/v1` body and the section 7.4 generation sequence; `host/check_m4_release_auth.sh` is the gate |
| Device state | `m4_provisioning_state.c`, `m4_state_port.c` | Implemented: pure two-slot record plus a compile-checked NVS, `K_state` and SHA-256 port; add the boot-time adoption wiring and qualify on hardware |
| OTA package | `m4_ota_model.c`, `m4_ota_port.c` | Implemented: pure selection and Option A model plus a compile-checked read-only observation port; add the gated write path and qualify on hardware |

## 12. What this document does not do

- It does not change `MODEL-PACKAGE-FORMAT.md` revision 2.
- It does not add an eFuse field, an on-device key, a partition or a generation.
- It adds only the station-side `P_MFG` authorisation key and the decisions in
  `M4-I3-DSIGN-SEQUENCE.md` and `M4-I3-REPLICA-IMAGE.md`.
- It does not authorize a burn, an OTA selection or a device write.
- It does not move `m4-design-baseline-v1`.

The device path for every interface stays `BLOCKED` until
[`M4-I3-HARDWARE-QUALIFICATION.md`](M4-I3-HARDWARE-QUALIFICATION.md) is
completed on a disposable board.
