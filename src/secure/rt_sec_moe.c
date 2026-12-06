// SPDX-License-Identifier: GPL-3.0-only
// M3: selective authenticated execution of sparse MoE experts. See
// rt_sec_moe.h and docs/ENCRYPTED-MOE.md.

#include "secure/rt_sec_moe.h"

#include <math.h>
#include <string.h>

#include "platform/rt_platform.h"
#include "secure/rt_sec_profile.h"

#define MOE_HEADER_BYTES 4096u

static void wipe(void *p, size_t bytes)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (bytes--) {
        *v++ = 0;
    }
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t align16(uint32_t v)
{
    return (v + 15u) & ~15u;
}

// Find exactly one entry with the given identity. A duplicate is a malformed
// directory, not a choice to make at runtime.
static int find_entry(const rt_sec_package_t *pkg, uint16_t artifact,
                      uint8_t kind, uint8_t quant, uint16_t expert_id,
                      uint16_t tensor_id, uint32_t *out)
{
    int found = -1;
    for (uint32_t i = 0; i < pkg->entry_count; i++) {
        const rt_sec_entry_t *e = &pkg->entries[i];
        if (e->artifact_id != artifact || e->kind != kind ||
            e->quant != quant || e->expert_id != expert_id ||
            e->tensor_id != tensor_id) {
            continue;
        }
        if (found >= 0) {
            return RT_SEC_ERR_FORMAT;
        }
        found = (int)i;
    }
    if (found < 0) {
        return RT_SEC_ERR_FORMAT;
    }
    *out = (uint32_t)found;
    return RT_SEC_OK;
}

static bool expert_geometry_ok(const rt_sec_entry_t *e, uint16_t tid,
                               uint32_t dim, uint32_t hidden, uint32_t layers)
{
    const uint32_t rows_ffn = layers * hidden;
    const uint32_t rows_proj = layers * dim;
    switch (tid) {
    case 1:
    case 5:
        return e->kind == RT_SEC_KIND_EXPERT &&
               e->quant == RT_SEC_QUANT_INT8 &&
               e->layer == RT_SEC_NO_LAYER &&
               e->rows == rows_ffn && e->cols == dim &&
               e->row_stride == align16(dim);
    case 2:
    case 6:
        return e->kind == RT_SEC_KIND_EXPERT &&
               e->quant == RT_SEC_QUANT_FP32 &&
               e->layer == RT_SEC_NO_LAYER &&
               e->rows == rows_ffn && e->cols == 1 && e->row_stride == 4;
    case 3:
        return e->kind == RT_SEC_KIND_EXPERT &&
               e->quant == RT_SEC_QUANT_INT8 &&
               e->layer == RT_SEC_NO_LAYER &&
               e->rows == rows_proj && e->cols == hidden &&
               e->row_stride == align16(hidden);
    case 4:
        return e->kind == RT_SEC_KIND_EXPERT &&
               e->quant == RT_SEC_QUANT_FP32 &&
               e->layer == RT_SEC_NO_LAYER &&
               e->rows == rows_proj && e->cols == 1 && e->row_stride == 4;
    default:
        return false;
    }
}

// Reconstruct the MOE1 header from every signed header entry. The packer may
// split the 4 KiB header when the tile size is smaller than 4 KiB.
static int load_moe_header(rt_sec_model_t *m, uint8_t *hdr, size_t cap,
                           size_t *out_len)
{
    size_t total = 0;
    uint8_t root[32];
    for (uint32_t i = 0; i < m->pkg.entry_count; i++) {
        const rt_sec_entry_t *e = &m->pkg.entries[i];
        if (e->artifact_id != RT_SEC_ARTIFACT_MOE ||
            e->kind != RT_SEC_KIND_RAW ||
            e->quant != RT_SEC_QUANT_RAW ||
            e->expert_id != RT_SEC_NO_EXPERT ||
            e->tensor_id != RT_SEC_TID_HEADER) {
            continue;
        }
        if (total >= cap) {
            return RT_SEC_ERR_BOUNDS;
        }
        rt_sec_out_t out = { hdr + total, cap - total, 0 };
        int rc = rt_sec_entry_verify(&m->pkg, &m->keys, m->ops, &m->payload,
                                     i, m->q8_buf, m->q8_cap, &out, root);
        if (rc != RT_SEC_OK) {
            return rc;
        }
        total += out.len;
    }
    if (total != MOE_HEADER_BYTES) {
        return RT_SEC_ERR_FORMAT;
    }
    *out_len = total;
    return RT_SEC_OK;
}

static int parse_header(const uint8_t *h, const rt_sec_model_t *m,
                        uint16_t *dim_out, uint16_t *hidden_out,
                        uint16_t *layers_out, uint16_t *experts_out,
                        uint16_t *version_out, uint32_t *mask_out)
{
    if (memcmp(h, "MOE1", 4) != 0) {
        return RT_SEC_ERR_FORMAT;
    }
    uint16_t version = rd16(h + 4);
    if (version < 1 || version > 3) {
        return RT_SEC_ERR_FORMAT;
    }
    if (rd16(h + 6) != MOE_HEADER_BYTES) {
        return RT_SEC_ERR_FORMAT;
    }
    uint16_t dim = rd16(h + 56);
    uint16_t hidden = rd16(h + 58);
    uint16_t layers = rd16(h + 60);
    uint16_t experts = rd16(h + 62);
    if (dim != m->stage.dim || hidden != m->stage.hidden ||
        layers != m->stage.layers) {
        return RT_SEC_ERR_FORMAT;
    }
    if (layers == 0 || layers > RT_SEC_MOE_MAX_LAYERS ||
        experts == 0 || experts > RT_SEC_MOE_MAX_EXPERTS) {
        return RT_SEC_ERR_FORMAT;
    }
    uint32_t mask;
    if (version >= 2) {
        mask = rd32(h + 256);
    } else {
        mask = (layers == 32) ? 0xFFFFFFFFu : ((1u << layers) - 1u);
    }
    // A 32-layer model uses every bit, so shifting by the layer count would be
    // undefined. Above 32 layers is already rejected above.
    if (layers < 32 && (mask >> layers) != 0) {
        return RT_SEC_ERR_FORMAT;
    }

    uint32_t payload_bytes = rd32(h + 12);
    uint32_t router_off = rd32(h + 72);
    uint32_t router_bytes = rd32(h + 76);
    uint32_t expert_bytes = rd32(h + 80);
    uint32_t expert_off = rd32(h + 84);
    uint32_t w1q_off = rd32(h + 88), w1q_bytes = rd32(h + 92);
    uint32_t w1s_off = rd32(h + 96), w1s_bytes = rd32(h + 100);
    uint32_t w2q_off = rd32(h + 104), w2q_bytes = rd32(h + 108);
    uint32_t w2s_off = rd32(h + 112), w2s_bytes = rd32(h + 116);
    uint32_t w3q_off = rd32(h + 120), w3q_bytes = rd32(h + 124);
    uint32_t w3s_off = rd32(h + 128), w3s_bytes = rd32(h + 132);

    uint64_t want_router = (uint64_t)layers * experts * dim * 4u;
    uint64_t want_w1q = (uint64_t)layers * hidden * align16(dim);
    uint64_t want_w1s = (uint64_t)layers * hidden * 4u;
    uint64_t want_w2q = (uint64_t)layers * dim * align16(hidden);
    uint64_t want_w2s = (uint64_t)layers * dim * 4u;
    if (router_bytes != want_router ||
        (uint64_t)router_off + router_bytes > payload_bytes) {
        return RT_SEC_ERR_FORMAT;
    }
    if (expert_bytes == 0 ||
        (uint64_t)expert_off + (uint64_t)experts * expert_bytes >
            payload_bytes) {
        return RT_SEC_ERR_FORMAT;
    }
    if (w1q_bytes != want_w1q || w1s_bytes != want_w1s ||
        w2q_bytes != want_w2q || w2s_bytes != want_w2s ||
        w3q_bytes != want_w1q || w3s_bytes != want_w1s) {
        return RT_SEC_ERR_FORMAT;
    }
    if ((uint64_t)w1q_off + w1q_bytes > expert_bytes ||
        (uint64_t)w1s_off + w1s_bytes > expert_bytes ||
        (uint64_t)w2q_off + w2q_bytes > expert_bytes ||
        (uint64_t)w2s_off + w2s_bytes > expert_bytes ||
        (uint64_t)w3q_off + w3q_bytes > expert_bytes ||
        (uint64_t)w3s_off + w3s_bytes > expert_bytes) {
        return RT_SEC_ERR_FORMAT;
    }

    *dim_out = dim;
    *hidden_out = hidden;
    *layers_out = layers;
    *experts_out = experts;
    *version_out = version;
    *mask_out = mask;
    return RT_SEC_OK;
}

// Deterministic top-k selection, identical to the rule frozen in docs/MOE.md:
// descending score, then ascending expert id. The gate is a softmax over the
// selected logits only.
static void select_top_k(const float *rlog, int experts, int k, int *sel,
                         float *gate)
{
    if (k <= 0 || experts <= 0) {
        return;
    }
    if (k > experts) {
        k = experts;
    }
    int n = 0;
    for (int i = 0; i < experts; i++) {
        int pos = n;
        for (int j = 0; j < n; j++) {
            if (rlog[i] > rlog[sel[j]] ||
                (rlog[i] == rlog[sel[j]] && i < sel[j])) {
                pos = j;
                break;
            }
        }
        if (n < k) {
            for (int j = n; j > pos; j--) {
                sel[j] = sel[j - 1];
            }
            sel[pos] = i;
            n++;
        } else if (pos < k) {
            for (int j = k - 1; j > pos; j--) {
                sel[j] = sel[j - 1];
            }
            sel[pos] = i;
        }
    }
    if (k == 1) {
        gate[0] = 1.0f;
        return;
    }
    float mx = rlog[sel[0]];
    for (int j = 1; j < k; j++) {
        if (rlog[sel[j]] > mx) {
            mx = rlog[sel[j]];
        }
    }
    float sum = 0.0f;
    for (int j = 0; j < k; j++) {
        gate[j] = expf(rlog[sel[j]] - mx);
        sum += gate[j];
    }
    for (int j = 0; j < k; j++) {
        gate[j] /= sum;
    }
}

// All expert logits for one layer from the authenticated router entry. The dot
// product is the same sequential float32 sum the dense MoE path uses.
static int router_logits(rt_sec_moe_t *mm, int layer, const float *xb,
                         float *out)
{
    const uint32_t experts = mm->experts;
    const uint32_t dim = mm->dim;
    const uint32_t per = mm->router.rows_per_tile;
    if (per == 0) {
        return RT_SEC_ERR_FORMAT;
    }
    const uint32_t first = (uint32_t)layer * experts;
    const uint32_t last = first + experts;
    uint32_t r = first;
    while (r < last) {
        uint32_t tile = r / per;
        uint32_t tile_start = tile * per;
        rt_sec_tile_view_t v;
        int rc = rt_sec_tile_reader_fetch(&mm->router, tile, &v);
        if (rc != RT_SEC_OK) {
            return rc;
        }
        uint32_t from = r - tile_start;
        if (!v.plain || from >= v.rows) {
            rt_sec_tile_reader_release(&mm->router);
            return RT_SEC_ERR_BOUNDS;
        }
        uint32_t n = v.rows - from;
        if (n > last - r) {
            n = last - r;
        }
        for (uint32_t i = 0; i < n; i++) {
            const float *row = (const float *)(v.plain +
                (size_t)(from + i) * (size_t)v.row_stride);
            float s = 0.0f;
            for (uint32_t d = 0; d < dim; d++) {
                s += row[d] * xb[d];
            }
            out[(r - first) + i] = s;
        }
        rt_sec_tile_reader_release(&mm->router);
        r += n;
    }
    return RT_SEC_OK;
}

static qmat_t qmat_from_source(rt_sec_qmat_source_t *s)
{
    qmat_t q;
    memset(&q, 0, sizeof(q));
    q.rows = (int)s->rows;
    q.cols = (int)s->cols;
    q.stride = (int)s->stride;
    q.source = &s->api;
    return q;
}

static void sec_moe_ffn(llm_t *m, int layer, const float *xb, float *out)
{
    rt_sec_moe_t *mm = (rt_sec_moe_t *)m->moe;
    if (!mm || !mm->active || layer < 0 || (uint32_t)layer >= mm->layers) {
        // The hook is only installed with a valid context, so this is a
        // defensive fail-closed path. Never leave `out` uninitialised.
        if (m && out) {
            memset(out, 0, (size_t)m->dim * sizeof(float));
        }
        if (m) {
            m->moe_error = RT_SEC_ERR_ARG;
        }
        return;
    }
    const int64_t t0 = rt_now_us();
    RT_SEC_PROF_T0();
    const int experts = (int)mm->experts;
    const int dim = (int)mm->dim;

    int k = mm->top_k;
    if (k < 1) {
        k = 1;
    }
    if (k > experts) {
        k = experts;
    }
    int sel[RT_SEC_MOE_MAX_EXPERTS] = { 0 };
    float gate[RT_SEC_MOE_MAX_EXPERTS] = { 0.0f };

    if (mm->force >= 0 && mm->force < experts) {
        k = 1;
        sel[0] = mm->force;
        gate[0] = 1.0f;
    } else {
        float rlog[RT_SEC_MOE_MAX_EXPERTS];
        memset(rlog, 0, sizeof(rlog));
        int rc = router_logits(mm, layer, xb, rlog);
        if (rc != RT_SEC_OK) {
            m->stream_error = rc;
            m->moe_error = rc;
            memset(out, 0, (size_t)dim * sizeof(float));
            mm->inference_us += (uint64_t)(rt_now_us() - t0);
            return;
        }
        if (k == 1) {
            int best = 0;
            for (int i = 1; i < experts; i++) {
                if (rlog[i] > rlog[best]) {
                    best = i;
                }
            }
            sel[0] = best;
            gate[0] = 1.0f;
        } else {
            select_top_k(rlog, experts, k, sel, gate);
        }
    }
    RT_SEC_PROF_ADD(RT_SEC_PROF_ROUTER);

    mm->route_calls++;
    mm->selected_experts += (uint32_t)k;
    mm->unselected_experts += (uint32_t)(experts - k);
    for (int j = 0; j < k; j++) {
        mm->route_count[sel[j]]++;
        if (!mm->seen_expert[sel[j]]) {
            mm->seen_expert[sel[j]] = true;
            mm->distinct_selected++;
        }
    }

    bool first_out = true;
    for (int j = 0; j < k; j++) {
        const int e = sel[j];
        if (!mm->expert_present[e] || !mm->src_open[e][0] ||
            !mm->src_open[e][1] || !mm->src_open[e][2]) {
            m->moe_error = RT_SEC_ERR_FORMAT;
            memset(out, 0, (size_t)dim * sizeof(float));
            mm->inference_us += (uint64_t)(rt_now_us() - t0);
            return;
        }
        qmat_t save1 = m->w1, save2 = m->w2, save3 = m->w3;
        m->w1 = qmat_from_source(&mm->src[e][0]);
        m->w2 = qmat_from_source(&mm->src[e][1]);
        m->w3 = qmat_from_source(&mm->src[e][2]);
        RT_SEC_PROF_RESTART();
        llm_ffn_int8(m, layer, xb, mm->scratch);
        RT_SEC_PROF_ADD(RT_SEC_PROF_EXPERT);
        const int err = m->stream_error;
        m->w1 = save1;
        m->w2 = save2;
        m->w3 = save3;
        if (err != 0) {
            m->moe_error = err;
            memset(out, 0, (size_t)dim * sizeof(float));
            mm->inference_us += (uint64_t)(rt_now_us() - t0);
            return;
        }
        RT_SEC_PROF_RESTART();
        if (first_out) {
            for (int i = 0; i < dim; i++) {
                out[i] = gate[j] * mm->scratch[i];
            }
            first_out = false;
        } else {
            for (int i = 0; i < dim; i++) {
                out[i] += gate[j] * mm->scratch[i];
            }
        }
        RT_SEC_PROF_ADD(RT_SEC_PROF_ACCUM);
    }
    if (first_out) {
        memset(out, 0, (size_t)dim * sizeof(float));
    }
    mm->inference_us += (uint64_t)(rt_now_us() - t0);
}

int rt_sec_moe_open(rt_sec_moe_t *mm, rt_sec_model_t *m)
{
    return rt_sec_moe_open_ex(mm, m, 0);
}

int rt_sec_moe_open_ex(rt_sec_moe_t *mm, rt_sec_model_t *m, uint32_t bench)
{
    if (!mm || !m || !m->llm_ready || !m->llm.int8_ready || !m->ops) {
        return RT_SEC_ERR_ARG;
    }
    if (m->llm.moe_ffn) {
        // A sidecar is already bound. M3 does not silently replace it.
        return RT_SEC_ERR_ARG;
    }
    memset(mm, 0, sizeof(*mm));
    mm->model = m;
    mm->top_k = 1;
    mm->force = -1;
    rt_sec_exposure_init(&mm->expert_exposure);
    rt_sec_exposure_init(&mm->router_exposure);

    uint8_t *hdr = rt_alloc(MOE_HEADER_BYTES, RT_MEM_INTERNAL | RT_MEM_8BIT);
    if (!hdr) {
        return RT_SEC_ERR_NOMEM;
    }
    size_t hdr_len = 0;
    int rc = load_moe_header(m, hdr, MOE_HEADER_BYTES, &hdr_len);
    if (rc != RT_SEC_OK) {
        wipe(hdr, MOE_HEADER_BYTES);
        rt_free(hdr);
        return rc;
    }
    uint16_t dim = 0, hidden = 0, layers = 0, experts = 0, version = 0;
    uint32_t mask = 0;
    rc = parse_header(hdr, m, &dim, &hidden, &layers, &experts, &version,
                      &mask);
    wipe(hdr, MOE_HEADER_BYTES);
    rt_free(hdr);
    if (rc != RT_SEC_OK) {
        return rc;
    }
    mm->dim = dim;
    mm->hidden = hidden;
    mm->layers = layers;
    mm->experts = experts;
    mm->version = version;
    mm->layer_mask = mask;

    rc = find_entry(&m->pkg, RT_SEC_ARTIFACT_MOE, RT_SEC_KIND_ROUTER,
                    RT_SEC_QUANT_FP32, RT_SEC_NO_EXPERT, RT_SEC_TID_ROUTER,
                    &mm->router_entry);
    if (rc != RT_SEC_OK) {
        return rc;
    }
    const rt_sec_entry_t *re = &m->pkg.entries[mm->router_entry];
    if (re->layer != RT_SEC_NO_LAYER ||
        re->rows != (uint32_t)layers * experts ||
        re->cols != dim || re->row_stride != (uint32_t)dim * 4u) {
        return RT_SEC_ERR_FORMAT;
    }

    for (uint16_t e = 0; e < experts; e++) {
        for (uint16_t tid = 1; tid <= 6; tid++) {
            uint8_t quant = (tid & 1u) ? RT_SEC_QUANT_INT8
                                       : RT_SEC_QUANT_FP32;
            rc = find_entry(&m->pkg, RT_SEC_ARTIFACT_MOE, RT_SEC_KIND_EXPERT,
                            quant, e, tid, &mm->expert_entry[e][tid - 1]);
            if (rc != RT_SEC_OK) {
                return rc;
            }
            const rt_sec_entry_t *ee =
                &m->pkg.entries[mm->expert_entry[e][tid - 1]];
            if (!expert_geometry_ok(ee, tid, dim, hidden, layers)) {
                return RT_SEC_ERR_FORMAT;
            }
        }
        mm->expert_present[e] = true;
    }

    // The router reader borrows the model's verify buffer. It is idle after
    // model open, and the MoE context must be closed before the model.
    rc = rt_sec_tile_reader_open_ex(&mm->router, &m->pkg, &m->keys, m->ops,
                                    &m->payload, mm->router_entry,
                                    m->verify_buf, m->verify_cap,
                                    &mm->router_exposure, bench);
    if (rc != RT_SEC_OK) {
        rt_sec_moe_close(mm);
        return rc;
    }
    mm->router_open = true;

    for (uint16_t e = 0; e < experts; e++) {
        for (uint16_t r = 0; r < 3; r++) {
            uint16_t q8_tid = (uint16_t)(1u + 2u * r);
            uint16_t scale_tid = (uint16_t)(q8_tid + 1u);
            rc = rt_sec_qmat_source_open_ex(
                &mm->src[e][r], &m->pkg, &m->keys, m->ops, &m->payload,
                mm->expert_entry[e][q8_tid - 1],
                mm->expert_entry[e][scale_tid - 1],
                m->q8_buf, m->q8_cap, m->scale_buf, m->scale_cap,
                m->scale_join, m->scale_join_rows, &mm->expert_exposure,
                bench);
            if (rc != RT_SEC_OK) {
                rt_sec_moe_close(mm);
                return rc;
            }
            mm->src_open[e][r] = true;
        }
    }

    mm->scratch_bytes = (size_t)dim * sizeof(float);
    mm->scratch = rt_alloc_aligned(4, mm->scratch_bytes,
                                   RT_MEM_INTERNAL | RT_MEM_32BIT);
    if (!mm->scratch) {
        rt_sec_moe_close(mm);
        return RT_SEC_ERR_NOMEM;
    }

    m->llm.moe_ffn = sec_moe_ffn;
    m->llm.moe_ffn_done = NULL;
    m->llm.moe = mm;
    m->llm.moe_layer_mask = mask;
    mm->installed = true;
    mm->active = true;
    return RT_SEC_OK;
}

void rt_sec_moe_close(rt_sec_moe_t *mm)
{
    if (!mm) {
        return;
    }
    if (mm->installed && mm->model && mm->model->llm.moe == mm) {
        mm->model->llm.moe_ffn = NULL;
        mm->model->llm.moe_ffn_done = NULL;
        mm->model->llm.moe = NULL;
        mm->model->llm.moe_layer_mask = 0;
    }
    for (uint16_t e = 0; e < RT_SEC_MOE_MAX_EXPERTS; e++) {
        for (uint16_t r = 0; r < 3; r++) {
            if (mm->src_open[e][r]) {
                rt_sec_qmat_source_close(&mm->src[e][r]);
                mm->src_open[e][r] = false;
            }
        }
    }
    if (mm->router_open) {
        rt_sec_tile_reader_close(&mm->router);
        mm->router_open = false;
    }
    if (mm->scratch) {
        wipe(mm->scratch, mm->scratch_bytes);
        rt_free(mm->scratch);
    }
    memset(mm, 0, sizeof(*mm));
}

void rt_sec_moe_get_stats(const rt_sec_moe_t *mm, rt_sec_moe_stats_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!mm) {
        return;
    }
    out->route_calls = mm->route_calls;
    out->selected_experts = mm->selected_experts;
    out->unselected_experts = mm->unselected_experts;
    out->distinct_selected = mm->distinct_selected;
    out->distinct_unselected = mm->experts - mm->distinct_selected;
    memcpy(out->route_count, mm->route_count, sizeof(out->route_count));
    out->expert_ciphertext_bytes = mm->expert_exposure.ciphertext_bytes;
    out->expert_decrypted_bytes = mm->expert_exposure.decrypted_bytes;
    out->expert_distinct_bytes = mm->expert_exposure.distinct_bytes;
    out->expert_peak_bytes = mm->expert_exposure.peak_bytes;
    out->expert_integrated_byte_us = mm->expert_exposure.integrated_byte_us;
    out->router_ciphertext_bytes = mm->router_exposure.ciphertext_bytes;
    out->router_decrypted_bytes = mm->router_exposure.decrypted_bytes;
    out->inference_us = mm->inference_us;
    out->tokens = mm->tokens;
    out->top_k = mm->top_k;
    out->layers = mm->layers;
    out->experts = mm->experts;
}

int rt_sec_moe_set_top_k(rt_sec_moe_t *mm, int k)
{
    if (!mm || k < 1 || (uint32_t)k > mm->experts) {
        return RT_SEC_ERR_ARG;
    }
    mm->top_k = k;
    return RT_SEC_OK;
}

int rt_sec_moe_force_expert(rt_sec_moe_t *mm, int expert)
{
    if (!mm || expert < -1 || (expert >= 0 && (uint32_t)expert >= mm->experts)) {
        return RT_SEC_ERR_ARG;
    }
    mm->force = expert;
    return RT_SEC_OK;
}

int rt_sec_moe_verify_expert(rt_sec_moe_t *mm, uint32_t expert)
{
    if (!mm || !mm->model || expert >= mm->experts) {
        return RT_SEC_ERR_ARG;
    }
    rt_sec_model_t *m = mm->model;
    // The router reader borrows verify_buf; release any resident tile first.
    rt_sec_tile_reader_release(&mm->router);
    uint8_t root[32];
    for (uint32_t t = 0; t < 6; t++) {
        int rc = rt_sec_entry_verify(&m->pkg, &m->keys, m->ops, &m->payload,
                                     mm->expert_entry[expert][t],
                                     m->verify_buf, m->verify_cap, NULL, root);
        if (rc != RT_SEC_OK) {
            return rc;
        }
    }
    return RT_SEC_OK;
}

void rt_sec_moe_note_token(rt_sec_moe_t *mm)
{
    if (mm) {
        mm->tokens++;
    }
}
