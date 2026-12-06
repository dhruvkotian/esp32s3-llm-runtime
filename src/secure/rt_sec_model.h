// SPDX-License-Identifier: GPL-3.0-only
// M2.3: run the dense int8 engine with weights streamed from an authenticated
// package instead of a resident plaintext model.
//
// Only the small non-weight regions are reconstructed: the 4 KiB .m8 header,
// the tokenizer and the fp32 RMS norms. Every weight matrix is a tile source,
// so a token forward pass holds at most one q8 tile and one scale tile per
// matrix in plaintext. The existing forward pass and int8 kernels are used
// unchanged through the qmat_t source hook.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/llm.h"
#include "core/model_lib.h"
#include "core/tokenizer.h"
#include "secure/rt_sec_crypto.h"
#include "secure/rt_sec_format.h"
#include "secure/rt_sec_load.h"
#include "secure/rt_sec_payload.h"
#include "secure/rt_sec_stream.h"
#include "secure/rt_sec_verify.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    rt_sec_package_t pkg;
    rt_sec_keys_t keys;
    rt_sec_payload_t payload;
    const rt_sec_crypto_ops_t *ops;  // borrowed backend, for later verification
    bool pkg_open;
    bool keys_open;

    model_stage_t stage;      // header-only view; blob borrowed from `header`
    uint8_t *header;
    size_t header_bytes;
    uint8_t *tokenizer;
    size_t tokenizer_bytes;
    float *norms;
    size_t norms_bytes;

    uint8_t *verify_buf;
    size_t verify_cap;
    uint8_t *q8_buf;
    size_t q8_cap;
    uint8_t *scale_buf;
    size_t scale_cap;
    // Shared join buffer for the q8/scale tile-boundary fix. It holds at most
    // one q8 tile of fp32 scales and is shared by the dense and MoE sources.
    float *scale_join;
    uint32_t scale_join_rows;
    size_t scale_join_bytes;
    bool dma_used;

    rt_sec_qmat_source_t sources[8];
    bool source_open[8];

    llm_t llm;
    tokenizer_t tok;
    bool llm_ready;
    bool tok_ready;
    uint32_t bench;           // RT_SEC_BENCH_* flags, 0 in a normal run
    rt_sec_exposure_t exposure;
    int ctx;
} rt_sec_model_t;

// Open a package and build a streaming model. The manifest, payload, publisher
// PEM and device PEM are borrowed; the payload must stay valid until close().
// `ops` is the crypto backend (mbedTLS on the device, the deterministic test
// backend on the host). `ctx` is 0 for the model's own context.
//
// Order: parse, publisher signature, DEK unwrap and HKDF, package root
// (tag-only, no plaintext), header, tokenizer, norms, then the weight sources.
// The package root check reads all ciphertext but decrypts nothing.
int rt_sec_model_open(rt_sec_model_t *m,
                      const uint8_t *manifest, size_t manifest_len,
                      const uint8_t *payload, size_t payload_len,
                      const char *publisher_pem, const char *device_pem,
                      const rt_sec_crypto_ops_t *ops, int ctx);

// Ablation form. `bench` is RT_SEC_BENCH_* bits and is passed to every weight
// source. The normal form above passes 0.
int rt_sec_model_open_ex(rt_sec_model_t *m,
                         const uint8_t *manifest, size_t manifest_len,
                         const uint8_t *payload, size_t payload_len,
                         const char *publisher_pem, const char *device_pem,
                         const rt_sec_crypto_ops_t *ops, int ctx,
                         uint32_t bench);

// File-backed payload variant. The payload is read from `payload_path` for
// every tile, so the storage cost is inside the execution window. It is the
// same authenticated format and the same fail-closed ordering; only the byte
// source differs. The length is taken from the file and checked against the
// package before any tile is read. `payload_path` is borrowed and must stay
// valid until rt_sec_model_close().
int rt_sec_model_open_file_ex(rt_sec_model_t *m,
                              const uint8_t *manifest, size_t manifest_len,
                              const char *payload_path,
                              const char *publisher_pem,
                              const char *device_pem,
                              const rt_sec_crypto_ops_t *ops, int ctx,
                              uint32_t bench);

// One int8 forward pass. Returns 0, or a negative engine/loader error. A tile
// that fails authentication sets stream_error and is never consumed.
int rt_sec_model_forward(rt_sec_model_t *m, int token, int pos, float *logits);

// Encode text with the model's embedded tokenizer.
int rt_sec_model_encode(const rt_sec_model_t *m, const char *text, int bos,
                        int *ids, int cap);

// Greedy generation helper. Writes up to `max_tokens` ids and returns the
// count, or a negative error.
int rt_sec_model_generate(rt_sec_model_t *m, const char *prompt, int bos,
                          int max_tokens, int *out, int cap);

// Release every resource, wipe the resident tiles and the keys.
void rt_sec_model_close(rt_sec_model_t *m);

static inline const rt_sec_exposure_t *rt_sec_model_exposure(
    const rt_sec_model_t *m)
{
    return &m->exposure;
}

#ifdef __cplusplus
}
#endif
