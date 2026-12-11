# Confidential Loader (M1c)

Status: **PASS** for the M1c baseline on 2026-12-05.

This document records the device-side loader for the frozen package format
revision 2. It covers the five components, the verification order, the
fail-closed boundaries, the host and hardware evidence, and the limits that
remain open for M2 and M4. The format itself is frozen in
[`docs/MODEL-PACKAGE-FORMAT.md`](MODEL-PACKAGE-FORMAT.md); the threat model and
claims are in [`docs/SECURITY-THREAT-MODEL.md`](SECURITY-THREAT-MODEL.md).

## Scope

M1c answers one question: can an ESP32-S3 take an authenticated, encrypted
package, verify it before trusting any byte, reconstruct the exact original
`.m8` artifact, and run it with the same greedy output as the unencrypted
baseline?

The M1c baseline deliberately reconstructs the full model plaintext into a
controlled PSRAM destination. Bounded plaintext residency, tile-by-tile kernel
consumption and the exposure measurements are M2. This split keeps the
encrypted block format and its authentication tests stable before any inference
kernel changes.

M1c does not burn eFuses, does not provision production keys and does not
change the package format. The RSA-3072 acceptance package uses a fresh
development keypair written to the SD card.

## Components

The portable code lives in `src/secure/` and has no ESP-IDF dependency. The
device crypto backend is the only file that includes mbedTLS.

| Component | Files | Responsibility |
| --- | --- | --- |
| Package reader | `rt_sec_format.h/.c` | Revision 2 header and entry parsing, strict structural validation, tile metadata, canonical AAD, incremental SHA-256, constant-time compare |
| Payload source | `rt_sec_payload.h/.c` | File and memory sources with bounds-checked reads |
| Crypto interface | `rt_sec_crypto.h` | `rt_sec_crypto_ops_t`: PKCS#1 v1.5 verify, OAEP unwrap, HKDF, HMAC, AES-256-CTR |
| Manifest verifier and key manager | `rt_sec_verify.h/.c` | Publisher signature, DEK unwrap, HKDF key derivation, key wipe |
| Tile verifier and decryptor | `rt_sec_load.h/.c` | Per-tile tag before decrypt, entry root, package root, in-place decrypt after MAC, wipe on failure |
| Artifact reconstruction | `rt_sec_load.c` | Concatenate non-source entries per `artifact_id`, check the source SHA-256, wipe on failure |
| Device backend | `rt_sec_crypto_mbedtls.c` | mbedTLS implementation of the crypto ops |

The loader is crypto-agnostic behind `rt_sec_crypto_ops_t`. The device uses
`rt_sec_crypto_mbedtls`; the host gate uses a deterministic test backend. That
keeps the fail-closed ordering testable without a board, and keeps the host
build free of mbedTLS and private keys.

## Verification order

The order is fixed and fail-closed. No payload byte is decrypted before its
tag is checked, and no key is derived before the publisher signature is valid.

1. Parse the manifest. Check magic, version, header size, entry count, tile
   size, entry ranges and the payload length. Structural failures return
   `RT_SEC_ERR_FORMAT`, `RT_SEC_ERR_UNSUPPORTED` or `RT_SEC_ERR_BOUNDS`.
2. Verify the RSA-3072 PKCS#1 v1.5 SHA-256 publisher signature over the signed
   body. A failure returns `RT_SEC_ERR_SIGNATURE` before any key operation.
3. Check the envelope length against the device key modulus and unwrap the DEK
   with RSA-OAEP-SHA256. A failure returns `RT_SEC_ERR_ENVELOPE`.
4. Derive `K_enc_package` and `K_mac_package` with HKDF-SHA256 from the DEK,
   salt `package_nonce`, and domain-separated info labels plus `model_id`,
   `model_version` and `format_version`.
5. For each entry, for each tile: read ciphertext and tag, recompute the HMAC
   over the canonical 104-byte AAD and the ciphertext, and compare in constant
   time. Only then decrypt in place with AES-256-CTR using
   `tile_index || block_index` and append to the destination.
6. Fold the ordered tile tags into the entry root and compare with the signed
   entry root. Fold the ordered entry roots into the package root and compare
   with the signed package root.
7. For the requested `artifact_id`, concatenate the non-source entries in
   manifest order, skip the source entry, and compare the reconstructed SHA-256
   with the source entry plaintext. A mismatch returns
   `RT_SEC_ERR_SOURCE_HASH`.

On any failure inside an entry, the bytes that entry already appended to the
destination are wiped and the destination length is restored. On any failure
in reconstruction, the whole destination prefix is wiped and the reported
length is zero. The tile buffer is wiped on every exit path.

## Device key handling in this baseline

For the acceptance run the device private key and the publisher public key are
read from `/sdcard/secure/` as PEM files. This is a development convenience,
not a production design:

- The device private key is a plain PEM file on removable storage.
- The shared package DEK is wrapped to that key. Any party with the file can
  open the package.

M4 is where keys move to hardware-backed storage: an eFuse-derived HMAC key
authenticates the NVS version floor, the device private key is protected at
rest, and provisioning, unwrap and signing are serialised outside the tile
pipeline. The current loader does not claim those properties.

The M4 design is in [`docs/M4-PROVISIONING.md`](M4-PROVISIONING.md). It keeps
the revision 2 envelope, protects the device unwrap private key at rest as a
versioned AES-256-GCM blob under an eFuse-derived key, and states the limit
plainly: a running compromised firmware can still use the derived key, because
eFuse is not a TEE.

In M4, the manifest's publisher signature is produced by the model-release key
`P_REL`. It is separate from the Secure Boot firmware-signing keys. A
`P_REL` compromise cannot make an unsigned firmware image boot, and a
firmware-signing-key compromise cannot authorise a model package.

The NVS version-floor limitation remains as documented in the threat model. An
authenticated older NVS snapshot can be replayed within the current generation
interval. The design bounds that window at 1023 model versions while
`C <= V_nvs < C + 1024`, reports a stale floor as `anchor_stale`, and fails
closed by refusing model loading and inference. The eFuse `SECURE_VERSION`
generation `G` is shared with firmware anti-rollback; the eFuse floor
`C = G * 1024` wins over any lower NVS record, and a record whose
`security_generation` is above `G` is rejected. The minimum accepted `P_REL`
generation is `G`, so a replay cannot lower it. A generation advance and its NVS
commit are staged so a power loss completes the update or falls back to `C`
rather than accepting the previous floor. `model_version` is capped at 16384.
HMAC proves integrity, not freshness.

Decommission is a separate one-way state, not a version-floor event. The device
checks a `KEY5` (`BLOCK_KEY5`) eFuse marker immediately before `K_wrap`
derivation, `D_UNWRAP` unsealing, model loading and `D_SIGN` signing. Any
non-zero or unreadable marker, a write or verify failure, or a set
`WR_DIS.BLOCK_KEY5`, blocks all four. Because the marker is outside flash,
restoring an earlier encrypted image cannot re-enable them. `G=16` is a terminal
operational generation, not a decommission marker. See M4 section 5.4.

## Host gate

`host/check_secure.sh` builds a revision 2 package with the deterministic
test-only crypto scheme and drives the real parser, AAD builder, root checks,
reconstruction and wipe logic. It needs no board, no mbedTLS, no private key
and no network.

```
cd host
make check-secure-loader
```

The gate runs its 76-check suite on two fixtures:

- a generated `.m8` plus `MOE1` pair, so the package contains expert entries
  and the entry-substitution test has an equal-length pair;
- the committed `models/synthetic48-q8.m8`, which is also the device
  acceptance artifact.

It covers:

- happy path reconstruction and SHA-256 equality;
- bad magic, bad version, bad header size, zero entries, zero tile size;
- envelope offset tampering and payload and manifest truncation;
- signed-body tampering (`model_id`, entry kind, entry root, package root);
- entry offset tampering;
- first, last and late ciphertext byte tampering;
- entry substitution, including the same-tensor, different-expert case.

Every rejection case also asserts that the destination length is zero and that
the destination is fully wiped.

The host gate validates loader logic. It does not validate production crypto,
S3 hardware execution, or model compatibility. The test backend is explicitly
test-only.

## Hardware acceptance

Board: ESP32-S3 rev v0.2, MAC `3c:dc:75:6f:09:ac`, 16 MB flash, 8 MB octal
PSRAM, ESP-IDF 5.4.4. The app is `examples/secure_loader`.

Fixture: `models/synthetic48-q8.m8`, 147456 bytes, SHA-256
`dcfea1f1d06cefae3702b0b13a67184c5080e34c51fb21b78c5a3925a3f46c14`.
Package: 23 entries, 148640 payload bytes, 8192-byte tiles, package root
`df401704abfd722a1f2802ab8c0a54c75a3527db8cc3bbc27a3ddb9ef151c9ab`.
Manifest SHA-256 `24a88579324f4c06f45488a9bf8715617bb934bbec03c6aa2258fe3801715cd7`,
payload SHA-256 `45b64a0c2b1624a991a4268a66699b3a15dd4a6d86400ceac73c66d5b5b3efed`.

### Test 1: round trip and hash

The device reads the manifest and payload from SD, verifies the RSA-3072
publisher signature, unwraps the DEK with the device key, verifies every tile
and both roots, reconstructs the `.m8` into PSRAM, and compares it with the
unencrypted baseline.

```
PASS  reconstructed 147456 bytes sha256=dcfea1f1d06cefae3702b0b13a67184c5080e34c51fb21b78c5a3925a3f46c14
```

### Test 2: fail before plaintext release

Every case below must reject, must report zero output length, and must leave
the destination wiped. All cases passed.

| Case | Result |
| --- | --- |
| bad magic | PASS, malformed package |
| bad version | PASS, unsupported package feature |
| model_id tamper | PASS, publisher signature invalid |
| entry root tamper | PASS, publisher signature invalid |
| package root tamper | PASS, publisher signature invalid |
| entry offset tamper | PASS, field out of bounds |
| manifest truncation | PASS, field out of bounds |
| payload truncation | PASS, field out of bounds |
| first ciphertext byte | PASS, tile authentication failed |
| last tag byte | PASS, tile authentication failed |
| late ciphertext byte | PASS, tile authentication failed |
| entry substitution | PASS, tile authentication failed |

The late-ciphertext case flips a byte after earlier tiles were already
appended, so it also exercises the wipe-on-failure path.

### Test 3: greedy token comparison

The reconstructed blob is handed to the existing runtime through
`rt_core_load_blob()`, which adopts the PSRAM buffer without writing plaintext
back to the card. The same prompt is run on the unencrypted baseline and on the
reconstructed model.

Prompt: `Once upon a time`, 16 greedy tokens.

```
baseline ids 356,272,293,415,404,295,265,272,295,423,426,410,459,363,328,432
secure ids   356,272,293,415,404,295,265,272,295,423,426,410,459,363,328,432
PASS  greedy tokens match (16 tokens)
PASS  SECURE_LOADER done, 0 failure(s)
```

This proves that the reconstructed bytes are the same model and that the
runtime path accepts them. It does not prove execution integrity: a valid
manifest signature covers the bytes, not the code that consumes them.

## Runtime integration

`rt_core_load_blob()` and `model_stage_adopt()` let the runtime take ownership
of an already-loaded `.m8` buffer. The existing load transaction still applies:
shape check, arena allocation, commit, rollback on failure. The secure path
therefore gets the same atomicity as a file load without staging plaintext to
SD.

The adoption path parses the header, checks the payload SHA-256 if the manifest
declares one, and frees the buffer on every failure. The caller must not free
the buffer after the call, on success or failure.

## mbedTLS notes

Two configuration and API details matter on ESP-IDF 5.4.4:

- `CONFIG_MBEDTLS_HKDF_C` is off by default and must be enabled. RSA, PK
  parsing, PEM parsing, AES and CTR mode are always enabled in this build and
  are not user-selectable symbols.
- ESP-IDF's mbedTLS build does not enable `MBEDTLS_USE_PSA_CRYPTO`, so
  `mbedtls_pk_decrypt()` takes the software RSA path. That path requires a
  non-NULL RNG for blinding. The backend passes an adapter over
  `esp_fill_random()`. Passing NULL fails with `-0x4080`
  (`MBEDTLS_ERR_RSA_BAD_INPUT_DATA`).

The device app enables the required mbedTLS surface in
`examples/secure_loader/sdkconfig.defaults`.

## Reproduce

Build and flash the SD installer, then place the package on the card:

```
arduino-cli compile --fqbn "$FQBN" --library . examples/sd_install
arduino-cli upload -p /dev/ttyACM0 --fqbn "$FQBN" examples/sd_install

python3 host/make_device_package.py models/synthetic48-q8.m8 /tmp/secure_pkg
python3 tools/sd_install.py --port /dev/ttyACM0 mkdir /sdcard/secure
for f in manifest.bin payload.bin publisher_pub.pem device_key.pem original.m8; do
  python3 tools/sd_install.py --port /dev/ttyACM0 \
      install /tmp/secure_pkg/$f /sdcard/secure/$f
done
python3 tools/sd_install.py --port /dev/ttyACM0 \
    install models/synthetic48-q8.m8 /sdcard/models/synthetic48-q8.m8
```

Build and flash the acceptance app:

```
cd examples/secure_loader
idf.py -B /var/tmp/secure_loader_build -p /dev/ttyACM0 flash
```

The app prints only `PASS`, `FAIL` or `SKIPPED` per case and ends with
`SECURE_LOADER_DONE`.

## Limits and next steps

- Full-model plaintext reconstruction into PSRAM is the M1c baseline. M2
  replaces it with internal-memory tile execution and measures peak, integral
  byte-ms, cumulative distinct bytes and per-tile residency. The M2 result and
  the 4/8/16/32 KiB curve are in
  [`docs/BOUNDED-TILE-EXECUTION.md`](BOUNDED-TILE-EXECUTION.md). The M1c
  baseline tag `p4.3-runtime-baseline-m1c` is preserved.
- The shared package DEK is wrapped per device. M3 adds selective decryption
  of sparse experts under that shared DEK; unselected experts are not read
  into plaintext during inference. The synthetic result is in
  [`docs/ENCRYPTED-MOE.md`](ENCRYPTED-MOE.md). Per-expert envelopes, which
  would isolate experts cryptographically, are deferred and are not part of
  M3.
- Production key storage, eFuse provisioning and the eFuse `SECURE_VERSION`
  security generation are M4. The design is in
  [`docs/M4-PROVISIONING.md`](M4-PROVISIONING.md); implementation and hardware
  evidence are pending.
- The host gate uses a test-only crypto backend. The device run uses real
  RSA-3072 and AES-256-CTR plus HMAC-SHA256, but it is still a development
  keypair on removable storage.
- A valid manifest signature proves the publisher signed those bytes. It does
  not prove that the running firmware executes them correctly.
