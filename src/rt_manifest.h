// SPDX-License-Identifier: GPL-3.0-only
// Model manifest: the compatibility contract for a loadable model.
//
// A model is a `.m8` container plus an optional `<base>.manifest.json`. The
// manifest states what the container is, which runtime can load it, what it
// needs in memory, and under which licences it may be redistributed. The
// runtime answers "can I run this, and why not" from the manifest and the
// 4 KiB container header alone; it never allocates the inference working set
// to find out.
//
// Design rules:
//
//   - The manifest is untrusted input. The parser is strict: unknown keys,
//     duplicate keys, wrong types, trailing data and non-ASCII escapes are
//     errors, not warnings.
//   - Parsing is allocation-free apart from one bounded read of the file.
//   - Structural validation is not authenticity. SHA-256 detects corruption;
//     it does not prove who produced the model. See `integrity`.
//   - Absent manifest means "legacy model": it can still be loaded, but it is
//     not described and not checked against a manifest.
//
// Schema v1 is documented in docs/MANIFEST.md.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rt_errors.h"
#include "rt_version.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RT_MANIFEST_SCHEMA      1
#define RT_MANIFEST_MAX_BYTES   8192
#define RT_MANIFEST_MAX_ID      32
#define RT_MANIFEST_MAX_NAME    48
#define RT_MANIFEST_MAX_PATH    96
#define RT_MANIFEST_MAX_LICENSE 48
#define RT_MANIFEST_MAX_MOE     64

// Declared features. A manifest may list any of these; the runtime rejects a
// manifest that requires a feature it does not implement. Bits are stable.
enum {
    RT_FEAT_MOE        = 1u << 0,
    RT_FEAT_TOP1       = 1u << 1,
    RT_FEAT_TOP2       = 1u << 2,
    RT_FEAT_STREAMING  = 1u << 3,
    RT_FEAT_PREFIX_KV  = 1u << 4,
};

// What this build can actually do. The manifest's feature list must be a
// subset, or the model is unsupported by this runtime.
#define RT_FEATURES_SUPPORTED (RT_FEAT_MOE | RT_FEAT_TOP1 | RT_FEAT_TOP2)

// Inspect options.
enum {
    // Header and manifest only. No payload read, no hashing.
    RT_INSPECT_DEFAULT = 0,
    // Also hash the whole container (and sidecar, if declared) and compare
    // with the manifest. Expensive; never implied by RT_INSPECT_DEFAULT.
    RT_INSPECT_HASH = 1u << 0,
    // Emit an info log line per check.
    RT_INSPECT_VERBOSE = 1u << 1,
};

typedef struct {
    uint32_t schema;                    // manifest_version

    char id[RT_MANIFEST_MAX_ID + 1];
    char name[RT_MANIFEST_MAX_NAME + 1];

    uint32_t container_version;         // .m8 wire version
    uint32_t container_bytes;
    uint8_t  container_sha256[32];      // whole file
    bool     has_container_sha256;

    int dim, hidden, layers, heads, kv_heads, vocab, seq, ctx;
    char weights_quant[12];
    char kv_quant[12];

    uint32_t tokenizer_crc;
    bool     has_tokenizer_crc;

    uint32_t runtime_min[3];
    bool     has_runtime_min;

    bool     has_moe;
    char     moe_file[RT_MANIFEST_MAX_MOE + 1];
    uint32_t moe_bytes;
    uint8_t  moe_sha256[32];
    bool     has_moe_sha256;
    uint32_t moe_experts;
    // Sidecar geometry read from the header, so the planner can size the
    // streamed mapping and hot set without reopening the file.
    uint32_t moe_expert_bytes;
    uint32_t moe_router_bytes;
    uint32_t moe_header_bytes;
    uint32_t moe_top_k_min, moe_top_k_max;

    uint32_t mem_weights_bytes;         // declared, advisory until v0.4.0
    uint32_t mem_kv_bytes;              // exact, derived from the config
    uint32_t mem_internal_bytes;        // measured on device, optional
    uint32_t mem_psram_bytes;           // measured on device, optional

    uint32_t features;                  // RT_FEAT_*

    char license_runtime[RT_MANIFEST_MAX_LICENSE + 1];
    char license_weights[RT_MANIFEST_MAX_LICENSE + 1];
    char license_tokenizer[RT_MANIFEST_MAX_LICENSE + 1];
} rt_manifest_t;

typedef struct {
    int dim, hidden, layers, heads, kv_heads, vocab, seq, ctx;
} rt_probe_shape_t;

typedef struct {
    rt_manifest_t manifest;
    char model_path[RT_MANIFEST_MAX_PATH + 1];
    char manifest_path[RT_MANIFEST_MAX_PATH + 1];
    char moe_path[RT_MANIFEST_MAX_PATH + 1];
    uint32_t probed_bytes;
    uint32_t probed_tokenizer_crc;
    // Header byte totals, from the container alone. The memory planner uses
    // them to size the tokenizer and to cross-check the geometry-derived
    // weights. They are valid for legacy models too.
    uint32_t probed_tok_bytes;
    uint32_t probed_q_bytes;
    uint32_t probed_scale_bytes;
    uint32_t probed_norm_bytes;
    int32_t  probed_max_token_length;
    bool     manifest_present;
    bool     hash_checked;
    // Geometry read from the container header. Present for legacy models too,
    // which have no manifest to carry it.
    rt_probe_shape_t shape;
    // Shape envelope verdict, from the container header alone. inspect()
    // answers "can this build run this model" without allocating the working
    // set. A false here is not a corrupt file: the container is valid, the
    // shape is outside what this runtime supports.
    bool     shape_supported;
    char     shape_reason[96];
} rt_model_info_t;

// Parse a manifest file. Validates schema, required fields, types and the
// declared feature set. Does not look at any container.
int rt_manifest_load(const char *path, rt_manifest_t *out);

// Parse a manifest from memory. `text` need not be NUL-terminated.
int rt_manifest_parse(const char *text, size_t bytes, rt_manifest_t *out);

// Derive `<base>.manifest.json` from a model path. Returns RT_OK or
// RT_ERR_ARG when the result would not fit.
int rt_manifest_path_for(const char *model_path, char *out, size_t cap);

// Inspect a model and its manifest without loading it.
//
// With RT_INSPECT_DEFAULT this reads the 4 KiB .m8 header, the embedded
// tokenizer, and the manifest (plus the sidecar header when declared). It
// allocates only those small buffers.
int rt_model_inspect(const char *model_path, unsigned flags,
                     rt_model_info_t *out);

// Inspect from an explicit manifest path. The container path is the
// manifest's basename with `.manifest.json` replaced by `.m8`.
int rt_model_inspect_manifest(const char *manifest_path, unsigned flags,
                              rt_model_info_t *out);

// Find a model by manifest id in `dir`. Scans `*.manifest.json`, sorted by
// file name, and returns the first exact id match. RT_ERR_NOTFOUND when no
// entry matches.
int rt_model_find(const char *dir, const char *id, rt_model_info_t *out);

// Human-readable form of an rt_model_inspect()/rt_manifest_* result.
const char *rt_manifest_strerror(int rc);

// Feature name <-> bit. Names are the strings used in the manifest.
uint32_t rt_feature_from_name(const char *name);
const char *rt_feature_name(uint32_t bit);

#ifdef __cplusplus
}
#endif
