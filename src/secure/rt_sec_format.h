// SPDX-License-Identifier: GPL-3.0-only
// Wire format for the confidential model package, revision 2.
//
// This module is the package reader: it parses and validates the manifest and
// the entry table without touching ciphertext or keys. It is deliberately
// free of crypto and filesystem dependencies so the same code runs on the
// host test harness and on the ESP32-S3.
//
// The authoritative description is docs/MODEL-PACKAGE-FORMAT.md. The host
// packer in tools/model_package.py is the reference implementation. A change
// to any constant or validation rule here is a package format revision.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RT_SEC_MAGIC0 'M'
#define RT_SEC_MAGIC1 'P'
#define RT_SEC_MAGIC2 'K'
#define RT_SEC_MAGIC3 '1'

#define RT_SEC_FORMAT_VERSION 2
#define RT_SEC_HEADER_BYTES 144
#define RT_SEC_ENTRY_BYTES 128
#define RT_SEC_AAD_BYTES 104
#define RT_SEC_TAG_BYTES 32
#define RT_SEC_DEK_BYTES 32
#define RT_SEC_NONCE_BYTES 16
#define RT_SEC_MODEL_ID_BYTES 32

// Upper bounds. These are loader policy, not part of the wire format. They
// keep a malformed manifest from driving an unbounded allocation or read.
#define RT_SEC_MAX_ENTRIES 4096u
#define RT_SEC_MAX_MANIFEST_BYTES (4u * 1024u * 1024u)
#define RT_SEC_MAX_TILE_BYTES (1024u * 1024u)
#define RT_SEC_MIN_ENVELOPE_BYTES 256u
#define RT_SEC_MAX_ENVELOPE_BYTES 512u

// Entry kinds (revision 2).
enum {
    RT_SEC_KIND_TENSOR = 0,
    RT_SEC_KIND_EXPERT = 1,
    RT_SEC_KIND_RAW = 2,
    RT_SEC_KIND_SOURCE = 3,
    RT_SEC_KIND_ROUTER = 4,
};

// Quantisation values (revision 2).
enum {
    RT_SEC_QUANT_INT8 = 0,
    RT_SEC_QUANT_FP32 = 1,
    RT_SEC_QUANT_RAW = 2,
};

// Artifact identifiers.
enum {
    RT_SEC_ARTIFACT_M8 = 0,
    RT_SEC_ARTIFACT_MOE = 1,
    RT_SEC_ARTIFACT_META = 0xFFFF,
};

// Field sentinels.
enum {
    RT_SEC_NO_LAYER = 0xFFFF,
    RT_SEC_NO_EXPERT = 0xFFFF,
    RT_SEC_TID_HEADER = 0xFFF0,
    RT_SEC_TID_TOKENIZER = 0xFFF1,
    RT_SEC_TID_PADDING = 0xFFF2,
    RT_SEC_TID_SOURCE = 0xFFF3,
    RT_SEC_TID_ROUTER = 0xFFF4,
};

// Loader errors. Negative and outside the engine's range.
enum {
    RT_SEC_OK = 0,
    RT_SEC_ERR_ARG = -200,
    RT_SEC_ERR_IO = -201,
    RT_SEC_ERR_FORMAT = -202,
    RT_SEC_ERR_BOUNDS = -203,
    RT_SEC_ERR_NOMEM = -204,
    RT_SEC_ERR_SIGNATURE = -205,
    RT_SEC_ERR_ENVELOPE = -206,
    RT_SEC_ERR_KEY = -207,
    RT_SEC_ERR_TAG = -208,
    RT_SEC_ERR_ROOT = -209,
    RT_SEC_ERR_PACKAGE_ROOT = -210,
    RT_SEC_ERR_SOURCE_HASH = -211,
    RT_SEC_ERR_UNSUPPORTED = -212,
    RT_SEC_ERR_RELEASE = -213,
};

typedef struct {
    uint8_t kind;
    uint8_t quant;
    uint16_t layer;
    uint16_t tensor_id;
    uint16_t expert_id;
    uint16_t artifact_id;
    uint32_t rows;
    uint32_t cols;
    uint32_t row_stride;
    uint32_t tile_count;
    uint32_t tile_bytes;
    uint32_t plaintext_bytes;
    uint64_t offset;
    uint64_t length;
    uint8_t root[32];
} rt_sec_entry_t;

typedef struct {
    uint16_t format_version;
    uint16_t header_bytes;
    uint32_t flags;
    uint32_t entry_count;
    uint32_t model_version;
    uint32_t tile_size;
    uint8_t package_nonce[RT_SEC_NONCE_BYTES];
    uint8_t model_id[RT_SEC_MODEL_ID_BYTES];
    uint64_t created_unix;
    uint64_t payload_bytes;
    uint8_t package_root[32];
    uint32_t envelope_offset;
    uint32_t envelope_len;
    uint32_t signature_offset;
    uint32_t signature_len;

    // Borrowed from the caller. `manifest` stays valid for the lifetime of
    // the package view; `entries` is owned and released by rt_sec_package_free.
    const uint8_t *manifest;
    size_t manifest_len;
    rt_sec_entry_t *entries;
} rt_sec_package_t;

// Human-readable error string.
const char *rt_sec_strerror(int rc);

// Parse and validate a manifest image. `payload_len` is the size of the
// payload file the caller will read; it must equal the signed payload_bytes.
// The caller keeps ownership of `manifest` and must keep it valid until
// rt_sec_package_free(). On success *pkg owns its entry array.
int rt_sec_package_parse(const uint8_t *manifest, size_t manifest_len,
                         uint64_t payload_len, rt_sec_package_t *pkg);

void rt_sec_package_free(rt_sec_package_t *pkg);

// The signed range: manifest[0 : signature_offset]. The publisher signature
// covers exactly these bytes.
const uint8_t *rt_sec_signed_body(const rt_sec_package_t *pkg, size_t *len);

// The wrapped DEK and the publisher signature, as borrowed ranges.
const uint8_t *rt_sec_envelope(const rt_sec_package_t *pkg);
const uint8_t *rt_sec_signature(const rt_sec_package_t *pkg);

// Geometry of one tile. `row_count` is the number of rows in the tile and
// `plaintext_len` is row_count * row_stride. Returns RT_SEC_ERR_BOUNDS when
// tile_index is outside the entry.
int rt_sec_tile_meta(const rt_sec_entry_t *entry, uint32_t tile_index,
                     uint32_t *row_start, uint32_t *row_count,
                     uint32_t *plaintext_len);

// The canonical 104-byte AAD for one tile, little-endian on the wire.
int rt_sec_tile_aad(const rt_sec_package_t *pkg, const rt_sec_entry_t *entry,
                    uint32_t tile_index, uint8_t out[RT_SEC_AAD_BYTES]);

// Locate a tile record within the payload. Returns the absolute payload
// offset of the ciphertext and its plaintext length. The tag follows the
// ciphertext immediately.
int rt_sec_tile_record(const rt_sec_entry_t *entry, uint32_t tile_index,
                       uint64_t *payload_offset, uint32_t *plaintext_len);

// The 16-byte initial AES-CTR counter for a tile: tile_index big-endian in
// the high 64 bits, block_index zero in the low 64 bits.
void rt_sec_tile_counter(uint32_t tile_index, uint8_t out[16]);

// ---- SHA-256 --------------------------------------------------------------
//
// A small incremental SHA-256 used for entry roots, the package root and the
// reconstructed artifact digest. Hashing is not keyed, so it does not belong
// behind the crypto backend; keeping it here makes the reader testable on the
// host with no board dependency.

typedef struct {
    uint32_t h[8];
    uint64_t len;
    uint8_t buf[64];
    size_t used;
} rt_sec_sha256_t;

void rt_sec_sha256_init(rt_sec_sha256_t *ctx);
void rt_sec_sha256_update(rt_sec_sha256_t *ctx, const void *data, size_t bytes);
void rt_sec_sha256_final(rt_sec_sha256_t *ctx, uint8_t out[32]);
void rt_sec_sha256(const void *data, size_t bytes, uint8_t out[32]);

// Constant-time comparison. Returns true when the two buffers are equal.
bool rt_sec_ct_equal(const uint8_t *a, const uint8_t *b, size_t bytes);

#ifdef __cplusplus
}
#endif
