// SPDX-License-Identifier: GPL-3.0-only
// Streaming dense model over an authenticated package. See rt_sec_model.h.

#include "secure/rt_sec_model.h"

#include <string.h>
#include <sys/stat.h>

#include "core/rt_tile_source.h"
#include "platform/rt_platform.h"

static const char *TAG = "sec_model";

static int rt_sec_model_open_impl(rt_sec_model_t *m,
                                  const uint8_t *manifest, size_t manifest_len,
                                  const uint8_t *payload, size_t payload_len,
                                  const char *payload_path,
                                  const char *publisher_pem,
                                  const char *device_pem,
                                  const rt_sec_crypto_ops_t *ops, int ctx,
                                  uint32_t bench);

static qmat_t *qmat_for_id(llm_t *m, uint16_t id)
{
    switch (id) {
    case 1: return &m->tok_emb;
    case 2: return &m->wq;
    case 3: return &m->wk;
    case 4: return &m->wv;
    case 5: return &m->wo;
    case 6: return &m->w1;
    case 7: return &m->w2;
    case 8: return &m->w3;
    default: return NULL;
    }
}

static int find_entry(const rt_sec_package_t *pkg, uint16_t artifact,
                      uint8_t kind, uint8_t quant, uint16_t tid,
                      uint32_t *out)
{
    for (uint32_t i = 0; i < pkg->entry_count; i++) {
        const rt_sec_entry_t *e = &pkg->entries[i];
        if (e->artifact_id == artifact && e->kind == kind &&
            e->quant == quant && e->tensor_id == tid) {
            *out = i;
            return RT_SEC_OK;
        }
    }
    return RT_SEC_ERR_FORMAT;
}

static int find_tensor(const model_stage_t *st, uint16_t id,
                       const m8_tensor_t **out)
{
    for (int i = 0; i < st->tensor_count; i++) {
        if (st->tensors[i].id == id) {
            *out = &st->tensors[i];
            return RT_SEC_OK;
        }
    }
    return RT_SEC_ERR_FORMAT;
}

static void wipe(void *p, size_t bytes)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (bytes--) {
        *v++ = 0;
    }
}

static uint8_t *alloc_tile(size_t bytes, bool *dma)
{
    uint8_t *p = rt_alloc_aligned(16, bytes,
                                  RT_MEM_INTERNAL | RT_MEM_8BIT | RT_MEM_DMA);
    if (p) {
        if (dma) {
            *dma = true;
        }
        return p;
    }
    p = rt_alloc_aligned(16, bytes, RT_MEM_INTERNAL | RT_MEM_8BIT);
    if (p && dma) {
        *dma = false;
    }
    return p;
}

static int load_small_regions(rt_sec_model_t *m, const rt_sec_crypto_ops_t *ops)
{
    uint32_t header_entry = 0;
    int rc = find_entry(&m->pkg, RT_SEC_ARTIFACT_M8, RT_SEC_KIND_RAW,
                        RT_SEC_QUANT_RAW, RT_SEC_TID_HEADER, &header_entry);
    if (rc != RT_SEC_OK) {
        return rc;
    }
    m->header = rt_alloc(4096, RT_MEM_SPIRAM | RT_MEM_8BIT);
    if (!m->header) {
        return RT_SEC_ERR_NOMEM;
    }
    m->header_bytes = 4096;
    // The header is reconstructed with the caller's backend, not a hard
    // coded one, so the host test can use its deterministic backend.
    rt_sec_out_t hout = {m->header, m->header_bytes, 0};
    uint8_t root[32];
    rc = rt_sec_entry_verify(&m->pkg, &m->keys, ops, &m->payload, header_entry,
                             m->verify_buf, m->verify_cap, &hout, root);
    if (rc != RT_SEC_OK || hout.len != m->header_bytes) {
        return rc != RT_SEC_OK ? rc : RT_SEC_ERR_BOUNDS;
    }
    int mrc = model_stage_header(m->header, m->header_bytes, &m->stage);
    if (mrc != MODEL_OK) {
        RT_LOGE(TAG, "header rejected: %s", model_strerror(mrc));
        return RT_SEC_ERR_FORMAT;
    }

    // Tokenizer: concatenate every raw tokenizer entry in manifest order.
    m->tokenizer_bytes = m->stage.tok_bytes;
    m->tokenizer = rt_alloc(m->tokenizer_bytes ? m->tokenizer_bytes : 1,
                            RT_MEM_SPIRAM | RT_MEM_8BIT);
    if (!m->tokenizer) {
        return RT_SEC_ERR_NOMEM;
    }
    size_t tok_total = 0;
    for (uint32_t i = 0; i < m->pkg.entry_count; i++) {
        const rt_sec_entry_t *e = &m->pkg.entries[i];
        if (e->artifact_id != RT_SEC_ARTIFACT_M8 ||
            e->kind != RT_SEC_KIND_RAW ||
            e->tensor_id != RT_SEC_TID_TOKENIZER) {
            continue;
        }
        if (tok_total >= m->tokenizer_bytes) {
            return RT_SEC_ERR_BOUNDS;
        }
        rt_sec_out_t out = {m->tokenizer + tok_total,
                            m->tokenizer_bytes - tok_total, 0};
        rc = rt_sec_entry_verify(&m->pkg, &m->keys, ops, &m->payload, i,
                                 m->verify_buf, m->verify_cap, &out, root);
        if (rc != RT_SEC_OK) {
            return rc;
        }
        tok_total += out.len;
    }
    if (tok_total != m->tokenizer_bytes) {
        return RT_SEC_ERR_BOUNDS;
    }

    // Norms: the .m8 layout is att, ffn, final.
    size_t norm_n = (size_t)2 * m->stage.layers * m->stage.dim +
                    m->stage.dim;
    m->norms_bytes = norm_n * sizeof(float);
    m->norms = rt_alloc(m->norms_bytes ? m->norms_bytes : 1,
                        RT_MEM_SPIRAM | RT_MEM_8BIT);
    if (!m->norms) {
        return RT_SEC_ERR_NOMEM;
    }
    const uint16_t norm_ids[3] = { 9, 10, 11 };
    const size_t norm_off[3] = {
        0,
        (size_t)m->stage.layers * m->stage.dim * sizeof(float),
        2u * (size_t)m->stage.layers * m->stage.dim * sizeof(float)
    };
    for (int k = 0; k < 3; k++) {
        uint32_t index = 0;
        rc = find_entry(&m->pkg, RT_SEC_ARTIFACT_M8, RT_SEC_KIND_TENSOR,
                        RT_SEC_QUANT_FP32, norm_ids[k], &index);
        if (rc != RT_SEC_OK) {
            return rc;
        }
        size_t want = m->pkg.entries[index].plaintext_bytes;
        if (norm_off[k] + want > m->norms_bytes) {
            return RT_SEC_ERR_BOUNDS;
        }
        rt_sec_out_t out = { (uint8_t *)m->norms + norm_off[k],
                             m->norms_bytes - norm_off[k], 0 };
        rc = rt_sec_entry_verify(&m->pkg, &m->keys, ops, &m->payload, index,
                                 m->verify_buf, m->verify_cap, &out, root);
        if (rc != RT_SEC_OK || out.len != want) {
            return rc != RT_SEC_OK ? rc : RT_SEC_ERR_BOUNDS;
        }
    }
    return RT_SEC_OK;
}

int rt_sec_model_open(rt_sec_model_t *m,
                      const uint8_t *manifest, size_t manifest_len,
                      const uint8_t *payload, size_t payload_len,
                      const char *publisher_pem, const char *device_pem,
                      const rt_sec_crypto_ops_t *ops, int ctx)
{
    return rt_sec_model_open_ex(m, manifest, manifest_len, payload, payload_len,
                                publisher_pem, device_pem, ops, ctx, 0);
}

int rt_sec_model_open_ex(rt_sec_model_t *m,
                         const uint8_t *manifest, size_t manifest_len,
                         const uint8_t *payload, size_t payload_len,
                         const char *publisher_pem, const char *device_pem,
                         const rt_sec_crypto_ops_t *ops, int ctx,
                         uint32_t bench)
{
    return rt_sec_model_open_impl(m, manifest, manifest_len, payload,
                                  payload_len, NULL, publisher_pem, device_pem,
                                  ops, ctx, bench);
}

int rt_sec_model_open_file_ex(rt_sec_model_t *m,
                              const uint8_t *manifest, size_t manifest_len,
                              const char *payload_path,
                              const char *publisher_pem, const char *device_pem,
                              const rt_sec_crypto_ops_t *ops, int ctx,
                              uint32_t bench)
{
    if (!payload_path) {
        return RT_SEC_ERR_ARG;
    }
    struct stat sb;
    if (stat(payload_path, &sb) != 0 || sb.st_size < 0) {
        return RT_SEC_ERR_IO;
    }
    return rt_sec_model_open_impl(m, manifest, manifest_len, NULL,
                                  (size_t)sb.st_size, payload_path,
                                  publisher_pem, device_pem, ops, ctx, bench);
}

static int rt_sec_model_open_impl(rt_sec_model_t *m,
                                  const uint8_t *manifest, size_t manifest_len,
                                  const uint8_t *payload, size_t payload_len,
                                  const char *payload_path,
                                  const char *publisher_pem,
                                  const char *device_pem,
                                  const rt_sec_crypto_ops_t *ops, int ctx,
                                  uint32_t bench)
{
    if (!m || !manifest || (!payload && !payload_path) || !publisher_pem ||
        !device_pem || !ops) {
        return RT_SEC_ERR_ARG;
    }
    memset(m, 0, sizeof(*m));
    m->payload.fd = -1;
    m->ops = ops;
    m->bench = bench;
    rt_sec_exposure_init(&m->exposure);
    m->ctx = ctx;

    int rc = rt_sec_package_parse(manifest, manifest_len, payload_len, &m->pkg);
    if (rc != RT_SEC_OK) {
        return rc;
    }
    m->pkg_open = true;
    rc = rt_sec_verify_publisher(&m->pkg, publisher_pem, ops);
    if (rc != RT_SEC_OK) {
        rt_sec_model_close(m);
        return rc;
    }
    rc = rt_sec_keys_open(&m->keys, &m->pkg, device_pem, ops);
    if (rc != RT_SEC_OK) {
        rt_sec_model_close(m);
        return rc;
    }
    m->keys_open = true;
    if (payload_path) {
        rc = rt_sec_payload_open_file(&m->payload, payload_path, payload_len);
    } else {
        rc = rt_sec_payload_open_mem(&m->payload, payload, payload_len);
    }
    if (rc != RT_SEC_OK) {
        rt_sec_model_close(m);
        return rc;
    }

    m->verify_cap = (size_t)m->pkg.tile_size + RT_SEC_TAG_BYTES;
    m->verify_buf = alloc_tile(m->verify_cap, &m->dma_used);
    m->q8_cap = (size_t)m->pkg.tile_size + RT_SEC_TAG_BYTES;
    m->scale_cap = m->q8_cap;
    m->q8_buf = alloc_tile(m->q8_cap, &m->dma_used);
    m->scale_buf = alloc_tile(m->scale_cap, &m->dma_used);

    // Size the shared scale-join buffer for the largest q8 tile in the
    // package. Every int8 entry has tile_bytes == pkg->tile_size, so the row
    // count is tile_size / row_stride and the join holds that many floats.
    uint32_t join_rows = 1;
    for (uint32_t i = 0; i < m->pkg.entry_count; i++) {
        const rt_sec_entry_t *e = &m->pkg.entries[i];
        if (e->quant != RT_SEC_QUANT_INT8 || e->row_stride == 0) {
            continue;
        }
        uint32_t rows = e->tile_bytes / e->row_stride;
        if (rows > join_rows) {
            join_rows = rows;
        }
    }
    m->scale_join_rows = join_rows;
    m->scale_join_bytes = (size_t)join_rows * sizeof(float);
    m->scale_join = rt_alloc_aligned(16, m->scale_join_bytes,
                                     RT_MEM_INTERNAL | RT_MEM_32BIT);
    if (!m->verify_buf || !m->q8_buf || !m->scale_buf || !m->scale_join) {
        rt_sec_model_close(m);
        return RT_SEC_ERR_NOMEM;
    }

    // Completeness before execution: every tile tag and entry root, folded
    // into the package root, with no decryption.
    rc = rt_sec_verify_package_root(&m->pkg, &m->keys, ops, &m->payload,
                                    m->verify_buf, m->verify_cap);
    if (rc != RT_SEC_OK) {
        rt_sec_model_close(m);
        return rc;
    }

    rc = load_small_regions(m, ops);
    if (rc != RT_SEC_OK) {
        rt_sec_model_close(m);
        return rc;
    }

    int erc = llm_init_config(&m->llm, m->stage.dim, m->stage.hidden,
                              m->stage.layers, m->stage.heads,
                              m->stage.kv_heads, m->stage.vocab,
                              m->stage.seq, ctx);
    if (erc != 0) {
        rt_sec_model_close(m);
        return RT_SEC_ERR_NOMEM;
    }
    m->llm_ready = true;

    size_t norm_n = (size_t)2 * m->stage.layers * m->stage.dim +
                    m->stage.dim;
    m->llm.rms_store = rt_alloc(norm_n * sizeof(float),
                                RT_MEM_SPIRAM | RT_MEM_8BIT);
    if (!m->llm.rms_store) {
        rt_sec_model_close(m);
        return RT_SEC_ERR_NOMEM;
    }
    memcpy(m->llm.rms_store, m->norms, norm_n * sizeof(float));
    m->llm.f_rms_att = m->llm.rms_store;
    m->llm.f_rms_ffn = m->llm.rms_store + (size_t)m->stage.layers *
                                            m->stage.dim;
    m->llm.f_rms_final = m->llm.rms_store + 2u * (size_t)m->stage.layers *
                                             m->stage.dim;

    for (uint16_t id = 1; id <= 8; id++) {
        uint32_t q8_entry = 0, scale_entry = 0;
        rc = find_entry(&m->pkg, RT_SEC_ARTIFACT_M8, RT_SEC_KIND_TENSOR,
                        RT_SEC_QUANT_INT8, id, &q8_entry);
        if (rc != RT_SEC_OK) {
            rt_sec_model_close(m);
            return rc;
        }
        rc = find_entry(&m->pkg, RT_SEC_ARTIFACT_M8, RT_SEC_KIND_TENSOR,
                        RT_SEC_QUANT_FP32, id, &scale_entry);
        if (rc != RT_SEC_OK) {
            rt_sec_model_close(m);
            return rc;
        }
        uint32_t slot = (uint32_t)id - 1u;
        rc = rt_sec_qmat_source_open_ex(&m->sources[slot], &m->pkg, &m->keys,
                                        ops, &m->payload, q8_entry,
                                        scale_entry, m->q8_buf, m->q8_cap,
                                        m->scale_buf, m->scale_cap,
                                        m->scale_join, m->scale_join_rows,
                                        &m->exposure, bench);
        if (rc != RT_SEC_OK) {
            rt_sec_model_close(m);
            return rc;
        }
        m->source_open[slot] = true;

        const m8_tensor_t *t = NULL;
        rc = find_tensor(&m->stage, id, &t);
        if (rc != RT_SEC_OK) {
            rt_sec_model_close(m);
            return rc;
        }
        qmat_t *q = qmat_for_id(&m->llm, id);
        if (!q) {
            rt_sec_model_close(m);
            return RT_SEC_ERR_FORMAT;
        }
        q->rows = (int)t->rows;
        q->cols = (int)t->cols;
        q->stride = (int)t->stride;
        q->q = NULL;
        q->scale = NULL;
        q->source = &m->sources[slot].api;
    }
    m->llm.int8_ready = true;

    if (tok_parse(&m->tok, m->tokenizer, m->tokenizer_bytes,
                  m->stage.vocab) != 0) {
        rt_sec_model_close(m);
        return RT_SEC_ERR_FORMAT;
    }
    m->tok_ready = true;

    RT_LOGI(TAG, "streaming model ready: dim=%d hidden=%d layers=%d tile=%u "
                 "dma=%d",
            m->stage.dim, m->stage.hidden, m->stage.layers,
            (unsigned)m->pkg.tile_size, m->dma_used ? 1 : 0);
    return RT_SEC_OK;
}

int rt_sec_model_forward(rt_sec_model_t *m, int token, int pos, float *logits)
{
    if (!m || !m->llm_ready) {
        return RT_SEC_ERR_ARG;
    }
    int rc = llm_forward_int8(&m->llm, token, pos, logits);
    if (rc == -4 && m->llm.stream_error != 0) {
        // Preserve the loader's specific error (tag, root, bounds) instead of
        // collapsing every streaming failure into one engine code.
        return m->llm.stream_error;
    }
    return rc == 0 ? RT_SEC_OK : rc;
}

int rt_sec_model_encode(const rt_sec_model_t *m, const char *text, int bos,
                        int *ids, int cap)
{
    if (!m || !m->tok_ready) {
        return RT_SEC_ERR_ARG;
    }
    return tok_encode(&m->tok, text, bos, ids, cap);
}

static int argmax(const float *v, int n)
{
    int best = 0;
    for (int i = 1; i < n; i++) {
        if (v[i] > v[best]) {
            best = i;
        }
    }
    return best;
}

int rt_sec_model_generate(rt_sec_model_t *m, const char *prompt, int bos,
                          int max_tokens, int *out, int cap)
{
    if (!m || !m->llm_ready || !prompt || !out || max_tokens <= 0) {
        return RT_SEC_ERR_ARG;
    }
    int ids[256];
    int n = tok_encode(&m->tok, prompt, bos, ids, 256);
    if (n <= 0) {
        return n;
    }
    int pos = 0;
    for (int i = 0; i < n; i++) {
        int rc = rt_sec_model_forward(m, ids[i], pos++, m->llm.logits);
        if (rc != RT_SEC_OK) {
            return rc;
        }
    }
    int produced = 0;
    while (produced < max_tokens && produced < cap && pos < m->llm.ctx) {
        int tok = argmax(m->llm.logits, m->llm.vocab_size);
        out[produced++] = tok;
        if (produced >= max_tokens || pos >= m->llm.ctx) {
            break;
        }
        int rc = rt_sec_model_forward(m, tok, pos++, m->llm.logits);
        if (rc != RT_SEC_OK) {
            return rc;
        }
    }
    return produced;
}

void rt_sec_model_close(rt_sec_model_t *m)
{
    if (!m) {
        return;
    }
    for (int i = 0; i < 8; i++) {
        if (m->source_open[i]) {
            rt_sec_qmat_source_close(&m->sources[i]);
            m->source_open[i] = false;
        }
    }
    if (m->tok_ready) {
        tok_free(&m->tok);
        m->tok_ready = false;
    }
    if (m->llm_ready) {
        llm_free_state(&m->llm);
        m->llm_ready = false;
    }
    if (m->header) {
        wipe(m->header, m->header_bytes);
        rt_free(m->header);
    }
    if (m->tokenizer) {
        wipe(m->tokenizer, m->tokenizer_bytes);
        rt_free(m->tokenizer);
    }
    if (m->norms) {
        wipe(m->norms, m->norms_bytes);
        rt_free(m->norms);
    }
    if (m->verify_buf) {
        wipe(m->verify_buf, m->verify_cap);
        rt_free(m->verify_buf);
    }
    if (m->q8_buf) {
        wipe(m->q8_buf, m->q8_cap);
        rt_free(m->q8_buf);
    }
    if (m->scale_buf) {
        wipe(m->scale_buf, m->scale_cap);
        rt_free(m->scale_buf);
    }
    if (m->scale_join) {
        wipe(m->scale_join, m->scale_join_bytes);
        rt_free(m->scale_join);
    }
    if (m->keys_open) {
        rt_sec_keys_wipe(&m->keys);
        m->keys_open = false;
    }
    rt_sec_payload_close(&m->payload);
    if (m->pkg_open) {
        rt_sec_package_free(&m->pkg);
        m->pkg_open = false;
    }
    memset(m, 0, sizeof(*m));
}
