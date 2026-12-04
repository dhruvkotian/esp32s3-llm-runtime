# Model artifact inventory for M1b

Status: M1b frozen reference. The adapter in `tools/model_artifact.py` packs
and reconstructs the committed `.m8` fixture and a generated `.m8`/`MOE1` pair
byte for byte, verifies every expert independently, rejects every region-class
tamper, and passes the RSA-3072 production-profile test. This document records
the actual `.m8` and `MOE1` layouts, maps every byte to a package region, and
lists the fields that version 1 of the package format could not represent. The
resulting format revision is version 2 in
[`docs/MODEL-PACKAGE-FORMAT.md`](MODEL-PACKAGE-FORMAT.md).

The goal of M1b is not another synthetic encryption test. It is to prove that
the package can carry the real model artifacts without changing their bytes,
their quantisation or their padding, and reconstruct them exactly.

## `.m8` container

The `.m8` container is a 4,096-byte header followed by a payload. All integers
are little-endian. The parser in `tools/m8_manifest.py` and the packer in
`tools/pack_m8.py` are the reference implementations.

### Header

| Offset | Type | Field | Meaning |
|---:|---|---|---|
| 0 | char[4] | `magic` | `M8B1` |
| 4 | u16 | `version` | 1 |
| 6 | u16 | `header_bytes` | 4096 |
| 8 | u32 | `file_bytes` | Whole file |
| 12 | u32 | `payload_bytes` | `file_bytes - header_bytes` |
| 16 | u32 | `flags` | Bit 0: tokenizer embedded |
| 20 | u32 | `header_crc32` | CRC-32 of the header with this field zero |
| 24 | u8[32] | `payload_sha256` | SHA-256 of the payload |
| 56 | u16 | `dim` | Embedding width |
| 58 | u16 | `hidden` | FFN width |
| 60 | u16 | `layers` | Layer count |
| 62 | u16 | `heads` | Attention heads |
| 64 | u16 | `kv_heads` | Key/value heads |
| 66 | u16 | `vocab` | Vocabulary size |
| 68 | u16 | `seq` | Sequence length |
| 70 | u16 | `ctx` | Context length |
| 72 | u8 | `quant_bits` | 8 |
| 73 | u8 | `row_align` | 16 |
| 74 | u16 | `tensor_count` | At most 16 |
| 76 | u32 | `q_bytes` | Total q8 data bytes |
| 80 | u32 | `scale_bytes` | Total fp32 scale bytes |
| 84 | u32 | `norm_bytes` | Total fp32 norm bytes |
| 88 | u32 | `tok_off` | Payload-relative tokenizer offset |
| 92 | u32 | `tok_bytes` | Tokenizer length |
| 96 | u8 | `sanity_len` | Sanity prompt length |
| 97 | u8 | `sanity_topk` | Sanity top-k |
| 100 | u32 | `sanity_crc32` | Sanity fingerprint, advisory |
| 104 | u16[8] | `sanity_prompt` | Sanity prompt ids |
| 120 | u16[8] | `sanity_ids` | Expected greedy ids |
| 140 | char[32] | `name` | Free-form |
| 172 | char[32] | `build_id` | Free-form |
| 256 | entry[16] | `tensors` | 36 bytes each |

### Tensor entry

| Offset | Type | Field | Meaning |
|---:|---|---|---|
| 0 | u16 | `tid` | Tensor id, 1 to 11 |
| 2 | u16 | `flags` | 1 q8, 2 f32, 4 required |
| 4 | u32 | `rows` | Logical rows |
| 8 | u32 | `cols` | Logical columns |
| 12 | u32 | `stride` | q8 row stride, or f32 row bytes |
| 16 | u32 | `data_offset` | Payload-relative |
| 20 | u32 | `data_bytes` | `rows * stride` for q8, `rows * cols * 4` for f32 |
| 24 | u32 | `scale_offset` | Payload-relative, or `0xFFFFFFFF` |
| 28 | u32 | `scale_bytes` | `rows * 4` for q8, zero otherwise |
| 32 | u8 | `tier` | Advisory |
| 33 | u8[3] | `reserved` | Zero |

Tensor ids are: 1 token embeddings, 2 wq, 3 wk, 4 wv, 5 wo, 6 w1, 7 w2, 8 w3,
9 rms_att, 10 rms_ffn, 11 rms_final. The eight q8 matrices are row-stacked
across all layers, so one tensor id covers every layer.

### Payload order

`tools/pack_m8.py:build_payload()` writes the payload in this order:

1. Every q8 tensor's data, each aligned to 16 bytes.
2. Every q8 tensor's fp32 scales, each aligned to 4 bytes.
3. Every f32 tensor's data, each aligned to 4 bytes.
4. The tokenizer, aligned to 4 bytes.
5. Zero padding to a multiple of 4,096 bytes.

The padding is part of the file and must survive the round trip.

Quantization is symmetric int8 with one fp32 scale per row. `.m8` version 1 has
no zero-point array, so the packer must not invent one. It copies the q8 bytes
and the scale array exactly.

## `.m8` region map

Every byte of the file is assigned to exactly one package region, in file
order. Gaps between regions become explicit padding entries.

| Source range | Package `kind` | `quant` | `tensor_id` | Notes |
|---|---|---|---|---|
| `0 .. 4096` | raw | raw | `0xFFF0` | The original header, verbatim |
| Each q8 tensor data | tensor | int8 | `.m8` tid | `rows`, `cols`, `stride` preserved |
| Each q8 tensor scales | tensor | fp32 | `.m8` tid | `rows` entries, `row_stride` 4 |
| Each f32 tensor data | tensor | fp32 | `.m8` tid | `row_stride = cols * 4` |
| Tokenizer | raw | raw | `0xFFF1` | Verbatim |
| Alignment gaps | raw | raw | `0xFFF2` | Verbatim |
| Trailing padding | raw | raw | `0xFFF2` | Verbatim |
| Source SHA-256 | source | raw | `0xFFF3` | Metadata, skipped on reconstruction |

## `MOE1` sidecar

The sidecar is a 4,096-byte header followed by a payload. All integers are
little-endian. The contract is [`docs/MOE.md`](MOE.md).

### Header

| Offset | Type | Field | Meaning |
|---:|---|---|---|
| 0 | char[4] | `magic` | `MOE1` |
| 4 | u16 | `version` | 1, 2 or 3 |
| 6 | u16 | `header_bytes` | 4096 |
| 8 | u32 | `file_bytes` | Whole file |
| 12 | u32 | `payload_bytes` | `file_bytes - header_bytes` |
| 16 | u32 | `flags` | Bit 0 fp32 router, bit 1 synthetic |
| 20 | u32 | `header_crc32` | CRC-32 with this field zero |
| 24 | u8[32] | `payload_sha256` | SHA-256 of the payload |
| 56 | u16 | `dim` | Model embedding width |
| 58 | u16 | `hidden` | Model FFN width |
| 60 | u16 | `layers` | Model layer count |
| 62 | u16 | `experts` | 1 to 8 |
| 64 | u8 | `row_align` | 16 |
| 68 | u32 | `model_sanity_crc` | Advisory |
| 72 | u32 | `router_off` | Payload-relative |
| 76 | u32 | `router_bytes` | `layers * experts * dim * 4` |
| 80 | u32 | `expert_bytes` | Size of one expert block |
| 84 | u32 | `expert_off` | Payload-relative |
| 88 | u32 | `w1q_off` | Expert-block-relative |
| 92 | u32 | `w1q_bytes` | `layers * hidden * stride(dim)` |
| 96 | u32 | `w1s_off` | Expert-block-relative |
| 100 | u32 | `w1s_bytes` | `layers * hidden * 4` |
| 104 | u32 | `w2q_off` | Expert-block-relative |
| 108 | u32 | `w2q_bytes` | `layers * dim * stride(hidden)` |
| 112 | u32 | `w2s_off` | Expert-block-relative |
| 116 | u32 | `w2s_bytes` | `layers * dim * 4` |
| 120 | u32 | `w3q_off` | Expert-block-relative |
| 124 | u32 | `w3q_bytes` | Same as `w1q_bytes` |
| 128 | u32 | `w3s_off` | Expert-block-relative |
| 132 | u32 | `w3s_bytes` | Same as `w1s_bytes` |
| 136 | char[32] | `name` | Free-form |
| 168 | char[32] | `build` | Free-form |
| 256 | u32 | `layer_mask` | Version 2 and later |
| 260 | u32[experts] | `expert_crc32` | Version 3 only |

`stride(n)` is `(n + 15) & ~15`. An expert block is
`w1q | w1s | w2q | w2s | w3q | w3s`, with the offsets above. Bytes between
regions are allowed and must be preserved.

## `MOE1` region map

| Source range | Package `kind` | `quant` | `tensor_id` | `expert_id` |
|---|---|---|---|---|
| `0 .. 4096` | raw | raw | `0xFFF0` | `0xFFFF` |
| Router | router | fp32 | `0xFFF4` | `0xFFFF` |
| Expert `e` w1q | expert | int8 | `0x0001` | `e` |
| Expert `e` w1s | expert | fp32 | `0x0002` | `e` |
| Expert `e` w2q | expert | int8 | `0x0003` | `e` |
| Expert `e` w2s | expert | fp32 | `0x0004` | `e` |
| Expert `e` w3q | expert | int8 | `0x0005` | `e` |
| Expert `e` w3s | expert | fp32 | `0x0006` | `e` |
| Gaps and trailing padding | raw | raw | `0xFFF2` | `0xFFFF` |
| Source SHA-256 | source | raw | `0xFFF3` | `0xFFFF` |

The six region entries for one expert share `expert_id`. Their signed entry
roots are the selective-verification unit. Version 2 does not add a separate
group root; a later revision may add one if the six-root check proves awkward
on the device.

## Gaps in package format version 1

The synthetic packer proved the cryptographic plumbing. It did not represent
these artifact properties:

1. **Raw blobs.** The 4,096-byte header and the tokenizer are not 2D typed
   tensors. Version 1 had only `kind` 0 and 1.
2. **Region type.** q8 data, fp32 scales, fp32 norms and padding were not
   distinguishable. Version 1 had only `quant` 0.
3. **Artifact identity.** A tile could not be bound to `.m8` or `MOE1`.
4. **Source hash.** The manifest did not carry the original artifact SHA-256,
   so a host reconstruction could not be checked against a signed value.
5. **Padding.** Alignment gaps and trailing padding had no representation, so
   byte-exact reconstruction was not possible.
6. **Expert regions.** A `MOE1` expert block has six typed regions. Version 1
   could only model one tensor per expert.
7. **Router.** The router is a separate fp32 tensor, not an expert.

## Revision 2 changes

Version 2 keeps the 144-byte header and the 128-byte entry. It changes the
semantics of the existing fields and extends the AAD by two bytes:

- `kind` gains 2 raw, 3 source, 4 router.
- `quant` gains 1 fp32, 2 raw.
- The entry's former `reserved0` field is now `artifact_id`.
- The AAD is 104 bytes and covers `artifact_id`.
- Source, header, tokenizer and padding entries use the sentinel ids in the
  format document.
- Entries are written in source byte order, so reconstruction is a
  concatenation per `artifact_id`.

The header layout, entry layout, tag construction and envelope are unchanged.
The `format_version` field distinguishes version 1 from version 2, and the
loader must dispatch on it.

## M1b acceptance

A package passes M1b only when all of these hold:

1. `pack` consumes a real `.m8` and, optionally, a real `MOE1` sidecar.
2. No tensor is dequantised or requantised. The q8 bytes, scales, norms,
   strides, offsets and padding are copied verbatim.
3. `verify` reconstructs each artifact and its SHA-256 equals the signed source
   entry.
4. The reconstructed `.m8` and every supported `MOE1` version (1, 2 and 3)
   are byte-identical to the inputs.
5. Every expert is verified independently, and an expert substitution,
   truncation or tag swap is rejected.
6. A tampered header, tensor, scale, norm, tokenizer, router, expert region or
   padding byte is rejected before plaintext reaches a kernel.
7. The production profile uses RSA-3072 for the publisher signature and the
   device envelope. RSA-2048 remains a development fixture only.

## Evidence recorded at freeze

`make check-model-artifact` in `host/` runs `tools/model_artifact.py self-test`
and reports:

```
PASS  real .m8 and MOE1 round trip
PASS  real .m8 alone round trip
PASS  committed .m8 round trip
PASS  MOE1 versions 1, 2 and 3 round trip
PASS  every MOE1 expert verifies independently
PASS  every region type is authenticated
PASS  expert substitution rejected without touching another expert
PASS  truncated payload rejected
PASS  RSA-3072 production profile round trip
```

`make check-model-package` covers the synthetic crypto plumbing: pack and full
verify, tampered ciphertext, selective expert verification, tampered manifest,
truncated payload, rewrap binding, duplicate ledger rejection and the
known-answer vectors. Both targets run in the host CI job.

## Evidence limits

These distinctions belong in the paper and in the repository documentation:

- RSA-2048 fixtures validate development behaviour, not production key
  strength.
- Synthetic payload tests validate cryptographic plumbing, not model-format
  compatibility.
- Host-side decryption does not validate ESP32-S3 hardware execution.
- A passing manifest signature proves publisher authorisation and package
  integrity. It does not prove that the device executed the model correctly.
- A byte-identical host reconstruction proves format fidelity. It does not
  prove bounded residency on the device.

## M1b task order

1. Parse and validate the real `.m8` container.
2. Parse and validate the real `MOE1` sidecar, versions 1 to 3.
3. Build the region plan and pack it under format version 2.
4. Reconstruct and compare hashes, then compare bytes.
5. Verify each expert independently and reject substitution and truncation.
6. Run the production RSA-3072 profile test.
7. Freeze M1b before starting the S3 loader.

M2 does not start until this list is complete.
