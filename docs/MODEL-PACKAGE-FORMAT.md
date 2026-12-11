# Model package format (M1a/M1b)

Status: frozen for M1b, format version 2. Version 1 was the synthetic-only
draft. Version 2 adds the region encoding needed to preserve a real `.m8`
container and `MOE1` sidecar byte for byte. The host packer in
`tools/model_package.py` and the artifact adapter in `tools/model_artifact.py`
implement this layout and pass the M1b round-trip suite. The device loader is
not implemented yet.

This document defines the authenticated, encrypted model package used by the
confidential execution track. The threat model and the security claims are in
[`docs/SECURITY-THREAT-MODEL.md`](SECURITY-THREAT-MODEL.md).

## Scope

The package format covers the dense model and the MoE experts as one signed
package with hierarchical completeness roots. It does not change the `.m8`
container or the `MOE1` sidecar. The packer consumes them and emits a package;
the loader reconstructs tiles for the existing kernels.

Non-goals: training, conversion, prompts, activations, KV cache confidentiality
and transport security.

## Terminology

| Term | Meaning |
|---|---|
| Package | One `manifest.bin` plus one `payload.bin` |
| Entry | One authenticated region: tensor, expert region, raw blob, router or source hash |
| Tile | A contiguous row range of one entry, the unit of encryption and residency |
| DEK | Package data encryption key, random per package generation |
| Envelope | The DEK wrapped to a device public key |
| Root | SHA-256 over ordered child hashes |

## Package layout

```
package/
  manifest.bin    fixed header, entry table, envelope, signature
  payload.bin     concatenated tile records in manifest order
  package.json    human-readable view, not authoritative
```

`payload.bin` is a single file so the loader can seek by offset. An expert is a
contiguous range, so selective loading reads only that expert's tile records.

## Manifest header

All integers are little-endian. The header is 144 bytes.

| Offset | Size | Type | Field | Meaning |
|---:|---:|---|---|---|
| 0 | 4 | char[4] | `magic` | `MPK1` |
| 4 | 2 | u16 | `format_version` | 2 |
| 6 | 2 | u16 | `header_bytes` | 144 |
| 8 | 4 | u32 | `flags` | Reserved, zero |
| 12 | 4 | u32 | `entry_count` | All entries, including tensor, expert, raw, source and router |
| 16 | 4 | u32 | `model_version` | Publisher version, used for downgrade checks |
| 20 | 4 | u32 | `tile_size` | Nominal tile bytes, multiple of 16 |
| 24 | 16 | u8[16] | `package_nonce` | Fresh random nonce per package generation |
| 40 | 32 | char[32] | `model_id` | UTF-8, zero padded |
| 72 | 8 | u64 | `created_unix` | Packer time, informational |
| 80 | 8 | u64 | `payload_bytes` | Length of `payload.bin` |
| 88 | 32 | u8[32] | `package_root` | SHA-256 over ordered entry roots |
| 120 | 4 | u32 | `envelope_offset` | Start of the envelope |
| 124 | 4 | u32 | `envelope_len` | Wrapped DEK length, key size in bytes |
| 128 | 4 | u32 | `signature_offset` | Start of the publisher signature |
| 132 | 4 | u32 | `signature_len` | Signature length, key size in bytes |
| 136 | 8 | u64 | `reserved` | Zero |

The layout is `header || entries || envelope || signature`.

## Manifest entry

Each entry is 128 bytes. Entries appear in the same order as their tile records
in `payload.bin`.

| Offset | Size | Type | Field | Meaning |
|---:|---:|---|---|---|
| 0 | 1 | u8 | `kind` | 0 tensor, 1 expert, 2 raw, 3 source, 4 router |
| 1 | 1 | u8 | `quant` | 0 int8, 1 fp32, 2 raw bytes |
| 2 | 2 | u16 | `layer` | Layer index, or `0xFFFF` for a whole-entry region |
| 4 | 2 | u16 | `tensor_id` | Tensor identifier, or a region sentinel |
| 6 | 2 | u16 | `expert_id` | Expert identifier, or `0xFFFF` for a non-expert region |
| 8 | 2 | u16 | `artifact_id` | 0 for `.m8`, 1 for `MOE1`, `0xFFFF` for metadata |
| 10 | 4 | u32 | `rows` | Logical rows |
| 14 | 4 | u32 | `cols` | Logical columns |
| 18 | 4 | u32 | `row_stride` | Bytes per row, including padding |
| 22 | 4 | u32 | `tile_count` | Number of tiles |
| 26 | 4 | u32 | `tile_bytes` | Nominal tile bytes |
| 30 | 4 | u32 | `plaintext_bytes` | `rows * row_stride` for typed regions; byte count for raw regions |
| 34 | 8 | u64 | `offset` | First tile record in `payload.bin` |
| 42 | 8 | u64 | `length` | Total tile record bytes for this entry |
| 50 | 32 | u8[32] | `root` | SHA-256 over ordered tile tags |
| 82 | 46 | u8[46] | `reserved1` | Zero |

The struct is packed, so the offsets above are exact. A parser must reject a
manifest whose `header_bytes` or `entry_count` disagrees with the layout.

## Region encoding (version 2)

Version 2 keeps the 144-byte header and the 128-byte entry. It changes the
meaning of existing fields and adds new `kind` and `quant` values. The AAD is
extended by two bytes to cover `artifact_id`, so the AAD is 104 bytes.

| `kind` | Name | Payload |
|---:|---|---|
| 0 | tensor | A `.m8` q8 matrix, fp32 scale array or fp32 norm array |
| 1 | expert | One region of one `MOE1` expert block |
| 2 | raw | Header, tokenizer, or alignment padding, preserved verbatim |
| 3 | source | The SHA-256 of one reconstructed source artifact |
| 4 | router | The `MOE1` float32 router |

| `quant` | Name | `row_stride` |
|---:|---|---|
| 0 | int8 | Row bytes, 16-byte aligned |
| 1 | fp32 | `cols * 4` |
| 2 | raw | Byte count |

Sentinel values:

| Field | Value | Meaning |
|---|---:|---|
| `layer` | `0xFFFF` | The region spans all layers or has no layer |
| `expert_id` | `0xFFFF` | The region is not owned by an expert |
| `tensor_id` | `0xFFF0` | `.m8` or `MOE1` header |
| `tensor_id` | `0xFFF1` | Embedded tokenizer |
| `tensor_id` | `0xFFF2` | Alignment padding |
| `tensor_id` | `0xFFF3` | Source hash entry |
| `tensor_id` | `0xFFF4` | `MOE1` router |
| `tensor_id` | `0x0001..0x0006` | `MOE1` expert region: w1q, w1s, w2q, w2s, w3q, w3s |

Entries appear in the byte order of the reconstructed source artifact. A
source entry is metadata: the reconstructor skips it. Every other entry's
plaintext is appended to the stream for its `artifact_id`. The concatenation
must equal the original artifact byte for byte, and its SHA-256 must equal the
source entry's plaintext.

Padding between regions is represented by explicit `kind=raw` entries. This
keeps `plaintext_bytes = rows * row_stride` true for every typed region and
makes the reconstruction exact without a special padding rule.

The package root still covers every entry root, including source and padding
entries. For selective expert verification, the signed manifest fixes the six
entry roots for that expert. The loader verifies those roots and their tile
tags; it does not need to read the other experts. A future revision may add a
group root over the six region roots, but version 2 does not require one
because each region root is already signed.

## Streaming consumption

Revision 2 supports two consumers with the same bytes:

- The M1c reconstructor authenticates every entry, decrypts the entries for one
  `artifact_id` in manifest order and concatenates them into the original
  artifact.
- The M2 streaming loader authenticates the whole package root at open time,
  then fetches one tile at a time from a typed entry and feeds it to the int8
  kernel. It never reconstructs a weight matrix.

Tiles within an entry are ordered by `tile_index`, and tile `t` covers rows
`[t * rows_per_tile, (t + 1) * rows_per_tile)`. Both consumers use the same AAD,
counter and tag, so a tile that verifies for one verifies for the other. The
M2 design and measurements are in
[`docs/BOUNDED-TILE-EXECUTION.md`](BOUNDED-TILE-EXECUTION.md).

## Key derivation

The DEK is 32 bytes. Two independent keys are derived per package:

```
K_enc_package = HKDF-SHA256(
    ikm  = DEK,
    salt = package_nonce,
    info = "esp32s3-llm/model-encryption/v1"
           || model_id
           || u32be(model_version)
           || u16be(format_version),
    len  = 32)

K_mac_package = HKDF-SHA256(
    ikm  = DEK,
    salt = package_nonce,
    info = "esp32s3-llm/model-authentication/v1"
           || model_id
           || u32be(model_version)
           || u16be(format_version),
    len  = 32)
```

`model_id` in the info string is the exact 32-byte zero-padded field. The two
labels are domain separators. The same key is never used for both operations.

## Counter construction

AES-256-CTR uses a 128-bit input block:

```
+----------------------+----------------------+
|      tile_index      |     block_index      |
+----------------------+----------------------+
        64 bits                 64 bits
```

Both fields are big-endian. `block_index` starts at zero for each tile and
counts 16-byte blocks. `tile_index` is the tile's ordinal within the entry and
is unique. The counter block is `u64be(tile_index) || u64be(block_index)`.

Because `K_enc_package` is derived per package, counter uniqueness only has to
hold inside one package. The packer must still never reuse a `package_nonce`
with the same DEK for different plaintext. That would be a two-time pad.

## Canonical AAD

The tag covers a fixed 104-byte structure followed by the ciphertext. All
integers are little-endian.

| Offset | Size | Type | Field |
|---:|---:|---|---|
| 0 | 2 | u16 | `format_version` |
| 2 | 32 | char[32] | `model_id` |
| 34 | 4 | u32 | `model_version` |
| 38 | 4 | u32 | `tile_size` |
| 42 | 16 | u8[16] | `package_nonce` |
| 58 | 1 | u8 | `kind` |
| 59 | 1 | u8 | `quant` |
| 60 | 2 | u16 | `layer` |
| 62 | 2 | u16 | `tensor_id` |
| 64 | 2 | u16 | `expert_id` |
| 66 | 2 | u16 | `artifact_id` |
| 68 | 8 | u64 | `tile_index` |
| 76 | 8 | u64 | `plaintext_len` |
| 84 | 4 | u32 | `row_start` |
| 88 | 4 | u32 | `row_count` |
| 92 | 4 | u32 | `rows` |
| 96 | 4 | u32 | `cols` |
| 100 | 4 | u32 | `row_stride` |

`row_start` is `tile_index * rows_per_tile`. `row_count` is the number of rows
in this tile. `plaintext_len` is `row_count * row_stride`. `rows`, `cols` and
`row_stride` are repeated so a tile cannot be re-labelled with different
geometry. `artifact_id` binds the tile to one source artifact, so a region
cannot be moved from the `.m8` stream into the `MOE1` stream.

Quantization metadata is derived from the entry, not carried per tile. A later
format version that changes that must bump `format_version` and extend the AAD.

## Tile record

A tile record is:

```
ciphertext[plaintext_len] || tag[32]
```

The tag is:

```
HMAC-SHA256(K_mac_package, AAD || ciphertext)
```

The full 32-byte tag is used. Truncation is not defined in version 2. The loader
verifies the tag before decryption and compares in constant time. On failure it
wipes the buffer and returns an error; no plaintext reaches the kernel.

A tile holds `rows_per_tile = max(1, tile_size // row_stride)` rows, so its
plaintext is `rows_per_tile * row_stride` bytes. That is normally `tile_size`,
but it can be smaller when `row_stride` does not divide `tile_size`. The last
tile of an entry holds the remaining rows and is therefore shorter. Entry
`offset` points at the first record, and entry `length` covers all records,
including tags.

## Completeness roots

```
tile tag[0] .. tile tag[n-1]
        |
        +-- SHA-256 --> entry root

entry root[0] .. entry root[m-1]
        |
        +-- SHA-256 --> package root
```

The package root is in the header. Each entry root is in the entry. The
publisher signature covers both, so the loader can authenticate one expert by
verifying only that expert's tile tags and its entry root, without reading the
other experts. It still checks the signed manifest, so the set of legitimate
entry roots is fixed by the publisher.

Per-tile tags alone do not stop truncation. The signed `entry_count`,
`tile_count` and roots are what prove completeness and order.

## Publisher signature

The signature is RSA-3072 PKCS#1 v1.5 with SHA-256 over:

```
manifest[0 : signature_offset]
```

That range is the header, the entry table and the envelope. The signature bytes
themselves are not in the hashed range. `signature_offset` is
`header_bytes + entry_count * 128 + envelope_len`. RSA-3072 PKCS#1 v1.5 is the
frozen publisher profile; ECDSA-P256 is not defined in this format. The header
carries no algorithm field, so the algorithm is fixed per firmware build. The
development fixtures use RSA-2048 for speed; the production packer must use
RSA-3072, and `tools/model_artifact.py self-test` exercises that profile.

In the M4 production profile, the publisher signature is produced by `P_REL`,
the model-release key. `P_REL` is a different key from the Secure Boot
firmware-signing keys `P_SB_ACTIVE` and `P_SB_STANDBY`. The package format does
not change; only the key role is separated. See
[`docs/M4-PROVISIONING.md`](M4-PROVISIONING.md) section 4.1.

## Device envelope

The envelope is the DEK encrypted to a device RSA public key with
OAEP-SHA256. `envelope_len` is the key size in bytes. Re-wrapping for another
device reuses the same DEK and the same ciphertext; only the envelope and the
signature change.

## Verification order

The loader must fail closed in this order:

1. Parse the header and check magic, `format_version`, `header_bytes`, entry
   count, tile size, envelope and signature bounds, every entry range against
   the payload size, and the source entry geometry.
2. Verify the publisher signature over `manifest[0 : signature_offset]`.
3. Check the envelope length against the device key modulus.
4. Unwrap the DEK only after the signature is valid.
5. Derive `K_enc_package` and `K_mac_package` with HKDF-SHA256.
6. For each entry and tile: verify the tag, then decrypt, then append.
7. Fold the ordered tile tags into the entry root and compare with the signed
   entry root.
8. Fold the ordered entry roots into the package root and compare with the
   signed package root.
9. Reconstruct the requested artifact and compare its SHA-256 with the source
   entry plaintext.

Structural bounds checks happen during parsing, before the signature, because
they use no key material and no payload byte. The security invariants are that
no key is unwrapped before the signature is valid, no ciphertext is decrypted
before its tag is valid, and no plaintext survives a failure.

A failure at any step must zeroise every plaintext buffer and return an error.
No partial plaintext is ever returned.

For a selective expert load, verify that expert's tile tags and entry root,
then the package root from the signed header, without reading the other
experts. That path is implemented in M3 and recorded in
[`docs/ENCRYPTED-MOE.md`](ENCRYPTED-MOE.md). The signed per-expert entries and
the authenticated `MOE1` header are sufficient as the expert directory, so M3
does not revise this format.

## Versioning and rotation

- `format_version` changes when the header, entry, AAD or tag construction
  changes. Version 2 changes the entry semantics and extends the AAD by two
  bytes for `artifact_id`; it does not change the header or entry sizes.
- A version 1 package remains readable by a version 1 loader. Version 2 is not
  a reinterpretation of version 1; the loader must dispatch on
  `format_version`. The host tools in this repository implement version 2 only
  and reject version 1, because version 1 was synthetic-only and never shipped.
- A new package generation uses a fresh DEK and a fresh `package_nonce`.
- Modified model content uses a new DEK, even if the model ID and version are
  unchanged.
- The packer ledger records `(dek_sha256, package_nonce)` and refuses
  duplicates.
- The model version floor is a device policy, not part of the package. The
  package proves publisher authorisation and carries a signed `model_version`.
  Freshness is enforced by the device version policy: an HMAC-authenticated NVS
  floor plus the eFuse `SECURE_VERSION` security generation `G` and floor
  `C = G * 1024`. The M4 production profile caps `model_version` at 16384; the
  generation model, the 1023-version rollback window and the cap are in
  [`docs/M4-PROVISIONING.md`](M4-PROVISIONING.md) section 5.1. The eFuse
  generation and floor are the non-rollbackable anchor; rollback within the
  current generation interval is a documented residual risk. A stale floor fails
  closed, a record ahead of `G` is rejected, and the minimum release generation
  is `G`. See the threat model.

## Known-answer vectors

`tools/model_package.py vectors` emits deterministic vectors for:

- `K_enc_package` and `K_mac_package` for a fixed DEK, nonce and model identity.
- The counter block for a fixed tile and block index.
- The canonical AAD bytes and their SHA-256.
- The ciphertext and tag for a fixed plaintext.
- The manifest bytes and their SHA-256 for a one-entry package.

The publisher signature and the device envelope are not deterministic. They are
covered by `self-test`, not by the byte vectors.

## Open items

- Define the `quant` values for sub-int8 entries. This is deferred; it is not
  required by M3.
- Define per-expert envelopes and the licensing metadata. M3 evaluated them
  and did not need them: selective decryption under the shared DEK is the
  implemented extension, and its blast-radius limitation is documented. A
  per-expert envelope would be a later format revision.
- The NVS record and eFuse-derived HMAC key schedule for the version floor are
  designed in [`docs/M4-PROVISIONING.md`](M4-PROVISIONING.md). The package
  format does not change; the floor is device policy.
