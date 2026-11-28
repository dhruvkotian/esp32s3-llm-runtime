// Synthetic MoE prototype: FFN-only experts swapped into the int8 arena.
//
// The sidecar format and the intent are described in moe.h. This file only
// touches the FFN row ranges of qmat_t; attention, embedding and norms stay
// with the active .m8 model. Nothing here allocates inside a forward pass: the
// sidecar is staged once in PSRAM and moe_bind() attaches it to llm_t.

#include "moe.h"

#include <fcntl.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "mbedtls/sha256.h"

static const char *TAG = "moe";

#define MOE_READ_CHUNK (64 * 1024)

#define OFF_MAGIC            0
#define OFF_VERSION          4
#define OFF_HEADER_BYTES     6
#define OFF_FILE_BYTES       8
#define OFF_PAYLOAD_BYTES    12
#define OFF_FLAGS            16
#define OFF_HEADER_CRC       20
#define OFF_PAYLOAD_SHA      24
#define OFF_DIM              56
#define OFF_HIDDEN           58
#define OFF_LAYERS           60
#define OFF_EXPERTS          62
#define OFF_ROW_ALIGN        64
#define OFF_MODEL_CRC        68
#define OFF_ROUTER_OFF       72
#define OFF_ROUTER_BYTES     76
#define OFF_EXPERT_BYTES     80
#define OFF_EXPERT_OFF       84
#define OFF_W1Q              88
#define OFF_W1S              96
#define OFF_W2Q              104
#define OFF_W2S              112
#define OFF_W3Q              120
#define OFF_W3S              128
#define OFF_NAME             136
#define OFF_BUILD            168

#define MOE_FLAG_ROUTER_F32  1u
#define MOE_FLAG_SYNTHETIC   2u

// Per-layer expert state plus lifetime counters. Small enough for internal
// SRAM; the sidecar payload itself stays in PSRAM.
typedef struct {
    moe_stage_t st;
    int force;                      // -1 router, 0..E-1 pinned
    bool round_robin;
    uint32_t rr_count[MOE_MAX_LAYERS];
    int cur[MOE_MAX_LAYERS];        // mode A: expert currently in the arena
    int prev_expert;                // last expert selected across calls, -1
    int ptr_expert;                 // mode B: expert the live pointers target
    // Mode B redirects the three arena qmat_t objects; these save the real
    // arena so moe_unbind() can put them back before the sidecar is freed.
    int8_t *arena_q[3];
    float *arena_s[3];
    int64_t t_ffn0;                 // start of the current layer's FFN
    // Runtime experiment arms (one image, four configurations).
    int top_k;                      // 1 = control, 2 = selected-logit softmax
    int access;                     // 1 = arena copy, 2 = direct PSRAM
    uint32_t layer_bytes;           // bytes in one layer slice
    float *buf0, *buf1;             // top-2 expert FFN outputs (dim floats)
    // Per-layer, per-token trace. PSRAM; dumped after the timed pass.
    moe_trace_rec_t *trace;
    uint32_t trace_n;
    int cur_prompt;
    int cur_token;
    moe_stats_t stats;
} moe_ctx_t;

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t align_up(uint32_t n, uint32_t a)
{
    return (n + a - 1) & ~(a - 1);
}

static void copy_str(char *dst, size_t cap, const uint8_t *src, size_t n)
{
    if (n > cap - 1) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static uint32_t header_crc(const uint8_t *hdr)
{
    static const uint8_t zero4[4] = { 0, 0, 0, 0 };
    uint32_t crc = esp_rom_crc32_le(0, hdr, OFF_HEADER_CRC);
    crc = esp_rom_crc32_le(crc, zero4, sizeof(zero4));
    crc = esp_rom_crc32_le(crc, hdr + OFF_PAYLOAD_SHA,
                           MOE_HEADER_BYTES - OFF_PAYLOAD_SHA);
    return crc;
}

static int sha256_payload(const uint8_t *p, size_t n, uint8_t out[32])
{
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    int rc = mbedtls_sha256_starts(&ctx, 0);
    if (rc == 0) {
        rc = mbedtls_sha256_update(&ctx, p, n);
    }
    if (rc == 0) {
        rc = mbedtls_sha256_finish(&ctx, out);
    }
    mbedtls_sha256_free(&ctx);
    return rc;
}

// Validate the header and every derived range. `st->file_bytes` and `blob`
// must already be set. When `verify_sha` is true the payload is hashed too.
static int parse_sidecar(moe_stage_t *st, bool verify_sha, bool log)
{
    uint8_t *h = st->blob;
    if (st->file_bytes < MOE_HEADER_BYTES || st->file_bytes > MOE_MAX_BYTES) {
        return MOE_ERR_SIZE;
    }
    if (memcmp(h + OFF_MAGIC, MOE_MAGIC, 4) != 0) {
        ESP_LOGE(TAG, "bad magic %02x%02x%02x%02x", h[0], h[1], h[2], h[3]);
        return MOE_ERR_MAGIC;
    }
    if (rd16(h + OFF_VERSION) != MOE_VERSION ||
        rd16(h + OFF_HEADER_BYTES) != MOE_HEADER_BYTES) {
        ESP_LOGE(TAG, "unsupported version/header %u/%u",
                 rd16(h + OFF_VERSION), rd16(h + OFF_HEADER_BYTES));
        return MOE_ERR_VERSION;
    }
    uint32_t file_bytes = rd32(h + OFF_FILE_BYTES);
    uint32_t payload_bytes = rd32(h + OFF_PAYLOAD_BYTES);
    if (file_bytes != st->file_bytes ||
        payload_bytes != st->file_bytes - MOE_HEADER_BYTES) {
        ESP_LOGE(TAG, "size mismatch header=%u actual=%u payload=%u",
                 (unsigned)file_bytes, (unsigned)st->file_bytes,
                 (unsigned)payload_bytes);
        return MOE_ERR_SIZE;
    }
    uint32_t flags = rd32(h + OFF_FLAGS);
    if ((flags & MOE_FLAG_ROUTER_F32) == 0) {
        ESP_LOGE(TAG, "router is not float32");
        return MOE_ERR_VERSION;
    }
    if (rd32(h + OFF_HEADER_CRC) != header_crc(h)) {
        ESP_LOGE(TAG, "header CRC32 mismatch");
        return MOE_ERR_HEADER_CRC;
    }

    uint16_t dim = rd16(h + OFF_DIM);
    uint16_t hidden = rd16(h + OFF_HIDDEN);
    uint16_t layers = rd16(h + OFF_LAYERS);
    uint16_t experts = rd16(h + OFF_EXPERTS);
    if (dim == 0 || hidden == 0 || layers == 0 || layers > MOE_MAX_LAYERS ||
        experts == 0 || experts > MOE_MAX_EXPERTS) {
        ESP_LOGE(TAG, "bad geometry dim=%u hidden=%u layers=%u experts=%u",
                 dim, hidden, layers, experts);
        return MOE_ERR_SHAPE;
    }
    if (h[OFF_ROW_ALIGN] != 16) {
        ESP_LOGE(TAG, "row_align %u != 16", h[OFF_ROW_ALIGN]);
        return MOE_ERR_SHAPE;
    }

    st->dim = dim;
    st->hidden = hidden;
    st->layers = layers;
    st->experts = experts;
    st->model_sanity_crc = rd32(h + OFF_MODEL_CRC);
    st->router_off = rd32(h + OFF_ROUTER_OFF);
    st->router_bytes = rd32(h + OFF_ROUTER_BYTES);
    st->expert_bytes = rd32(h + OFF_EXPERT_BYTES);
    st->expert_off = rd32(h + OFF_EXPERT_OFF);
    st->w1q_off = rd32(h + OFF_W1Q + 0);
    st->w1q_bytes = rd32(h + OFF_W1Q + 4);
    st->w1s_off = rd32(h + OFF_W1S + 0);
    st->w1s_bytes = rd32(h + OFF_W1S + 4);
    st->w2q_off = rd32(h + OFF_W2Q + 0);
    st->w2q_bytes = rd32(h + OFF_W2Q + 4);
    st->w2s_off = rd32(h + OFF_W2S + 0);
    st->w2s_bytes = rd32(h + OFF_W2S + 4);
    st->w3q_off = rd32(h + OFF_W3Q + 0);
    st->w3q_bytes = rd32(h + OFF_W3Q + 4);
    st->w3s_off = rd32(h + OFF_W3S + 0);
    st->w3s_bytes = rd32(h + OFF_W3S + 4);
    copy_str(st->name, sizeof(st->name), h + OFF_NAME, 32);
    copy_str(st->build, sizeof(st->build), h + OFF_BUILD, 32);

    // Expected tensor sizes for the declared geometry.
    uint32_t stride1 = align_up(dim, 16);
    uint32_t stride2 = align_up(hidden, 16);
    uint64_t rows1 = (uint64_t)layers * hidden;
    uint64_t rows2 = (uint64_t)layers * dim;
    if (st->w1q_bytes != rows1 * stride1 || st->w3q_bytes != rows1 * stride1 ||
        st->w2q_bytes != rows2 * stride2 ||
        st->w1s_bytes != rows1 * 4 || st->w3s_bytes != rows1 * 4 ||
        st->w2s_bytes != rows2 * 4) {
        ESP_LOGE(TAG, "tensor sizes do not match %ux%ux%u",
                 (unsigned)dim, (unsigned)hidden, (unsigned)layers);
        return MOE_ERR_SHAPE;
    }
    uint32_t qoff[3] = { st->w1q_off, st->w2q_off, st->w3q_off };
    uint32_t qlen[3] = { st->w1q_bytes, st->w2q_bytes, st->w3q_bytes };
    uint32_t soff[3] = { st->w1s_off, st->w2s_off, st->w3s_off };
    uint32_t slen[3] = { st->w1s_bytes, st->w2s_bytes, st->w3s_bytes };
    for (int i = 0; i < 3; i++) {
        if (qoff[i] % 16 != 0 || soff[i] % 4 != 0) {
            ESP_LOGE(TAG, "tensor %d misaligned", i);
            return MOE_ERR_SHAPE;
        }
        if ((uint64_t)qoff[i] + qlen[i] > st->expert_bytes ||
            (uint64_t)soff[i] + slen[i] > st->expert_bytes) {
            ESP_LOGE(TAG, "tensor %d outside the expert block", i);
            return MOE_ERR_SHAPE;
        }
    }
    if (st->expert_off % 16 != 0 ||
        (uint64_t)st->expert_off +
            (uint64_t)experts * st->expert_bytes > payload_bytes) {
        ESP_LOGE(TAG, "expert table outside the payload");
        return MOE_ERR_SHAPE;
    }
    if (st->router_off % 4 != 0 ||
        st->router_bytes != (uint32_t)layers * experts * dim * 4 ||
        (uint64_t)st->router_off + st->router_bytes > payload_bytes) {
        ESP_LOGE(TAG, "router table outside the payload");
        return MOE_ERR_SHAPE;
    }

    if (verify_sha) {
        uint8_t digest[32];
        if (sha256_payload(st->blob + MOE_HEADER_BYTES, payload_bytes,
                           digest) != 0) {
            ESP_LOGE(TAG, "SHA-256 failed");
            return MOE_ERR_IO;
        }
        if (memcmp(digest, h + OFF_PAYLOAD_SHA, sizeof(digest)) != 0) {
            ESP_LOGE(TAG, "payload SHA-256 mismatch");
            return MOE_ERR_SHA;
        }
    }

    if (log) {
        ESP_LOGI(TAG, "sidecar ok: %u B, name=\"%s\" build=\"%s\"",
                 (unsigned)st->file_bytes, st->name, st->build);
        ESP_LOGI(TAG, "  cfg dim=%u hidden=%u layers=%u experts=%u "
                      "model_crc=0x%08x",
                 dim, hidden, layers, experts, (unsigned)st->model_sanity_crc);
        ESP_LOGI(TAG, "  router %u B, expert %u B x %u, w1q=%u w2q=%u w3q=%u",
                 (unsigned)st->router_bytes, (unsigned)st->expert_bytes,
                 experts, (unsigned)st->w1q_bytes, (unsigned)st->w2q_bytes,
                 (unsigned)st->w3q_bytes);
    }
    return MOE_OK;
}

int moe_stage_file(const char *path, moe_stage_t *st)
{
    memset(st, 0, sizeof(*st));
    snprintf(st->path, sizeof(st->path), "%s", path);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        ESP_LOGE(TAG, "open %s failed", path);
        return MOE_ERR_IO;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0 || sb.st_size < MOE_HEADER_BYTES ||
        sb.st_size > MOE_MAX_BYTES) {
        close(fd);
        return MOE_ERR_SIZE;
    }
    size_t sz = (size_t)sb.st_size;
    // The S3 vector kernels use vld.128, so the expert blocks must stay
    // 16-byte aligned. Mode A copied into an aligned arena and hid this;
    // mode B hands the sidecar bytes to the kernel directly.
    uint8_t *blob = heap_caps_aligned_alloc(16, sz,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!blob) {
        close(fd);
        return MOE_ERR_NOMEM;
    }
    size_t got = 0;
    while (got < sz) {
        ssize_t n = read(fd, blob + got, sz - got);
        if (n <= 0) {
            close(fd);
            free(blob);
            return MOE_ERR_IO;
        }
        got += (size_t)n;
    }
    close(fd);

    st->blob = blob;
    st->file_bytes = sz;
    int rc = parse_sidecar(st, true, true);
    if (rc != MOE_OK) {
        moe_stage_free(st);
    }
    return rc;
}

int moe_stage_partition(const char *label, moe_stage_t *st)
{
    memset(st, 0, sizeof(*st));
    snprintf(st->path, sizeof(st->path), "partition:%s", label);
    const esp_partition_t *p = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, 0x40, label);
    if (!p || p->size < 4) {
        ESP_LOGW(TAG, "partition %s not found", label);
        return MOE_ERR_IO;
    }
    uint32_t len = 0;
    if (esp_partition_read(p, 0, &len, sizeof(len)) != ESP_OK) {
        return MOE_ERR_IO;
    }
    if (len < MOE_HEADER_BYTES || len > MOE_MAX_BYTES || len > p->size - 4) {
        ESP_LOGW(TAG, "partition %s: bad length %u", label, (unsigned)len);
        return MOE_ERR_SIZE;
    }
    uint8_t *blob = heap_caps_aligned_alloc(16, len,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!blob) {
        return MOE_ERR_NOMEM;
    }
    if (esp_partition_read(p, 4, blob, len) != ESP_OK) {
        free(blob);
        return MOE_ERR_IO;
    }
    st->blob = blob;
    st->file_bytes = len;
    int rc = parse_sidecar(st, true, true);
    if (rc != MOE_OK) {
        moe_stage_free(st);
    }
    return rc;
}

int moe_stage_save(const moe_stage_t *st, const char *path)
{
    if (!st || !st->blob) {
        return MOE_ERR_UNBOUND;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        ESP_LOGE(TAG, "create %s failed", path);
        return MOE_ERR_IO;
    }
    size_t off = 0;
    while (off < st->file_bytes) {
        size_t want = st->file_bytes - off;
        if (want > MOE_READ_CHUNK) {
            want = MOE_READ_CHUNK;
        }
        ssize_t n = write(fd, st->blob + off, want);
        if (n <= 0) {
            ESP_LOGE(TAG, "short write at %u/%u", (unsigned)off,
                     (unsigned)st->file_bytes);
            close(fd);
            return MOE_ERR_IO;
        }
        off += (size_t)n;
    }
    close(fd);
    return MOE_OK;
}

void moe_stage_free(moe_stage_t *st)
{
    if (!st) {
        return;
    }
    free(st->blob);
    memset(st, 0, sizeof(*st));
}

// All expert logits for one layer, using the same sequential float32 dot as the
// top-1 control. The array must hold c->st.experts values.
static void route_logits(const moe_ctx_t *c, int layer, const float *xb,
                         float *out)
{
    const int experts = c->st.experts, dim = c->st.dim;
    const float *r = (const float *)(c->st.blob + MOE_HEADER_BYTES +
                                     c->st.router_off) +
                     (size_t)layer * experts * dim;
    for (int i = 0; i < experts; i++) {
        const float *ri = r + (size_t)i * dim;
        float s = 0.0f;
        for (int d = 0; d < dim; d++) {
            s += ri[d] * xb[d];
        }
        out[i] = s;
    }
}

// Make expert `e` the one the FFN kernels will read for `layer`. Returns true
// when no transfer was needed (Mode A: the arena already holds it; Mode B: the
// live pointers already target it). *copy_us receives the transfer time.
static bool ensure_expert(llm_t *m, moe_ctx_t *c, int layer, int e,
                          uint64_t *copy_us)
{
    const int hid = c->st.hidden, dim = c->st.dim;
    const uint8_t *blk = c->st.blob + MOE_HEADER_BYTES + c->st.expert_off +
                         (size_t)e * c->st.expert_bytes;
    const size_t s1 = (size_t)m->w1.stride;
    const size_t s2 = (size_t)m->w2.stride;
    const size_t r1 = (size_t)layer * hid;
    const size_t r2 = (size_t)layer * dim;
    int64_t t0 = esp_timer_get_time();
    *copy_us = 0;

    if (c->access == 2) {
        // Direct PSRAM: retarget the three qmat_t objects at this expert's
        // block. The block holds all layers for the expert, so the kernel's
        // layer-row offset still selects the right slice.
        c->stats.direct_bytes += c->layer_bytes;
        if (c->ptr_expert == e) {
            return true;
        }
        m->w1.q = (int8_t *)(blk + c->st.w1q_off);
        m->w1.scale = (float *)(blk + c->st.w1s_off);
        m->w3.q = (int8_t *)(blk + c->st.w3q_off);
        m->w3.scale = (float *)(blk + c->st.w3s_off);
        m->w2.q = (int8_t *)(blk + c->st.w2q_off);
        m->w2.scale = (float *)(blk + c->st.w2s_off);
        c->ptr_expert = e;
        c->stats.direct_calls++;
        *copy_us = (uint64_t)(esp_timer_get_time() - t0);
        return false;
    }

    // Mode A: one slot per layer. Copy the selected expert's layer slice.
    if (c->cur[layer] == e) {
        return true;
    }
    memcpy(m->w1.q + r1 * s1, blk + c->st.w1q_off + r1 * s1,
           (size_t)hid * s1);
    memcpy(m->w3.q + r1 * s1, blk + c->st.w3q_off + r1 * s1,
           (size_t)hid * s1);
    memcpy(m->w2.q + r2 * s2, blk + c->st.w2q_off + r2 * s2,
           (size_t)dim * s2);
    memcpy(m->w1.scale + r1, blk + c->st.w1s_off + r1 * 4,
           (size_t)hid * 4);
    memcpy(m->w3.scale + r1, blk + c->st.w3s_off + r1 * 4,
           (size_t)hid * 4);
    memcpy(m->w2.scale + r2, blk + c->st.w2s_off + r2 * 4,
           (size_t)dim * 4);
    c->cur[layer] = e;
    c->stats.copies++;
    c->stats.copy_bytes += c->layer_bytes;
    *copy_us = (uint64_t)(esp_timer_get_time() - t0);
    c->stats.copy_us += *copy_us;
    return false;
}

static void trace_push(moe_ctx_t *c, const moe_trace_rec_t *rec)
{
    if (c->trace && c->trace_n < MOE_TRACE_MAX) {
        c->trace[c->trace_n++] = *rec;
    }
}

// MoE FFN callback. Runs inside llm_forward_int8(), so it must not allocate,
// log, or take a lock. `xb` is read-only; `out` receives the contribution and
// the caller adds the residual.
static void moe_ffn(llm_t *m, int layer, const float *xb, float *out)
{
    moe_ctx_t *c = (moe_ctx_t *)m->moe;
    if (!c || layer < 0 || layer >= c->st.layers) {
        return;
    }
    const int experts = c->st.experts;
    const int dim = c->st.dim;
    const int k = c->top_k;
    c->t_ffn0 = esp_timer_get_time();

    float rlog[MOE_MAX_EXPERTS];
    memset(rlog, 0, sizeof(rlog));
    int e1 = 0, e2 = -1;
    float g1 = 1.0f, g2 = 0.0f;
    const bool learned = (c->force < 0 && !c->round_robin);

    // Top-2 always uses the learned router; pinned/round-robin are top-1
    // experiment controls only.
    if (k > 1 || learned) {
        route_logits(c, layer, xb, rlog);
    }

    if (k > 1) {
        int i1 = 0;
        for (int i = 1; i < experts; i++) {
            if (rlog[i] > rlog[i1]) {
                i1 = i;
            }
        }
        int i2 = -1;
        for (int i = 0; i < experts; i++) {
            if (i == i1) {
                continue;
            }
            if (i2 < 0 || rlog[i] > rlog[i2]) {
                i2 = i;
            }
        }
        // Softmax over the two selected logits only, matching moe4/model.py.
        const float mx = rlog[i1] > rlog[i2] ? rlog[i1] : rlog[i2];
        const float a = expf(rlog[i1] - mx);
        const float b = expf(rlog[i2] - mx);
        const float sum = a + b;
        e1 = i1;
        e2 = i2;
        g1 = a / sum;
        g2 = b / sum;
    } else if (c->force >= 0) {
        e1 = c->force;
    } else if (c->round_robin) {
        e1 = (int)(c->rr_count[layer]++ % (uint32_t)experts);
    } else {
        float best = -FLT_MAX;
        e1 = 0;
        for (int i = 0; i < experts; i++) {
            if (rlog[i] > best) {
                best = rlog[i];
                e1 = i;
            }
        }
    }

    c->stats.route_calls++;
    if (e1 >= 0 && e1 < experts) {
        c->stats.route_count[e1]++;
        c->stats.layer_count[layer][e1]++;
    }
    if (k > 1 && e2 >= 0 && e2 < experts) {
        c->stats.route_count[e2]++;
        c->stats.layer_count[layer][e2]++;
    }
    if (c->prev_expert >= 0) {
        if (e1 == c->prev_expert) {
            c->stats.repeats++;
        } else {
            c->stats.switches++;
        }
    }
    c->prev_expert = e1;
    c->stats.last_expert[layer] = e1;

    moe_trace_rec_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.prompt = (uint16_t)c->cur_prompt;
    rec.token = (uint16_t)c->cur_token;
    rec.layer = (uint8_t)layer;
    rec.e1 = (int8_t)e1;
    rec.e2 = (int8_t)e2;
    rec.g1 = g1;
    rec.g2 = g2;
    rec.top_k = (uint8_t)k;
    rec.access = (uint8_t)c->access;
    if (k > 1 || learned) {
        memcpy(rec.router, rlog, sizeof(rlog));
    }

    if (k == 1) {
        const int resident = (c->access == 2) ? c->ptr_expert : c->cur[layer];
        uint64_t cpy = 0;
        const bool hit = ensure_expert(m, c, layer, e1, &cpy);
        const int64_t t1 = esp_timer_get_time();
        llm_ffn_int8(m, layer, xb, out);
        const uint64_t comp = (uint64_t)(esp_timer_get_time() - t1);
        const int after = (c->access == 2) ? c->ptr_expert : c->cur[layer];

        rec.resident_before = (int8_t)resident;
        rec.resident_after = (int8_t)after;
        rec.order = 2;
        if (c->access == 2) {
            rec.refills = 0;
            rec.retargets = hit ? 0 : 1;
            rec.bytes_copied = 0;
            rec.psram_bytes = c->layer_bytes;
        } else {
            rec.refills = hit ? 0 : 1;
            rec.retargets = 0;
            rec.bytes_copied = hit ? 0 : c->layer_bytes;
            rec.psram_bytes = hit ? 0 : c->layer_bytes;
        }
        rec.copy_us = (uint32_t)cpy;
        rec.compute_us = (uint32_t)comp;
        rec.ffn_us = (uint32_t)(esp_timer_get_time() - c->t_ffn0);
        trace_push(c, &rec);
        return;
    }

    // Top-2, order-aware. If the resident expert is one of the two selected,
    // execute it first (no copy) and copy the other. On a full miss copy both
    // and keep the higher-gate expert resident.
    const int resident = (c->access == 2) ? c->ptr_expert : c->cur[layer];
    int first, second;
    bool hit = true;
    if (resident == e1) {
        first = e1;
        second = e2;
    } else if (resident == e2) {
        first = e2;
        second = e1;
    } else if (g1 >= g2) {
        first = e2;
        second = e1;
        hit = false;
    } else {
        first = e1;
        second = e2;
        hit = false;
    }

    uint64_t cpy0 = 0, cpy1 = 0;
    const bool h0 = ensure_expert(m, c, layer, first, &cpy0);
    int64_t t1 = esp_timer_get_time();
    llm_ffn_int8(m, layer, xb, c->buf0);
    const uint64_t comp0 = (uint64_t)(esp_timer_get_time() - t1);
    const bool h1 = ensure_expert(m, c, layer, second, &cpy1);
    t1 = esp_timer_get_time();
    llm_ffn_int8(m, layer, xb, c->buf1);
    const uint64_t comp1 = (uint64_t)(esp_timer_get_time() - t1);

    float *ff1 = (first == e1) ? c->buf0 : c->buf1;
    float *ff2 = (first == e1) ? c->buf1 : c->buf0;
    for (int i = 0; i < dim; i++) {
        out[i] = g1 * ff1[i] + g2 * ff2[i];
    }

    const int after = (c->access == 2) ? c->ptr_expert : c->cur[layer];
    const uint32_t refills = (uint32_t)((h0 ? 0 : 1) + (h1 ? 0 : 1));
    c->stats.pairs++;
    if (hit) {
        c->stats.hits++;
    } else {
        c->stats.misses++;
    }
    if (c->access == 2) {
        c->stats.retargets += refills;
    }
    c->stats.last_pair[layer][0] = e1;
    c->stats.last_pair[layer][1] = e2;
    c->stats.last_gates[layer][0] = g1;
    c->stats.last_gates[layer][1] = g2;
    c->stats.last_resident[layer] = resident;
    c->stats.last_order[layer] = (first == e1) ? 0 : 1;
    c->stats.last_refills[layer] = (c->access == 2) ? 0 : refills;
    c->stats.last_retargets[layer] = (c->access == 2) ? refills : 0;

    rec.resident_before = (int8_t)resident;
    rec.resident_after = (int8_t)after;
    rec.order = (uint8_t)((first == e1) ? 0 : 1);
    rec.refills = (uint8_t)((c->access == 2) ? 0 : refills);
    rec.retargets = (uint8_t)((c->access == 2) ? refills : 0);
    rec.bytes_copied = (c->access == 2) ? 0 : refills * c->layer_bytes;
    rec.psram_bytes = (c->access == 2) ? 2 * c->layer_bytes
                                       : refills * c->layer_bytes;
    rec.copy_us = (uint32_t)(cpy0 + cpy1);
    rec.compute_us = (uint32_t)(comp0 + comp1);
    rec.ffn_us = (uint32_t)(esp_timer_get_time() - c->t_ffn0);
    trace_push(c, &rec);
}

// Called by llm.c after the layer's FFN and residual add. Instrumentation
// only: it records elapsed time and never touches the weights.
static void moe_ffn_done(llm_t *m, int layer)
{
    moe_ctx_t *c = (moe_ctx_t *)m->moe;
    if (!c || layer < 0 || layer >= c->st.layers) {
        return;
    }
    c->stats.ffn_us[layer] += (uint64_t)(esp_timer_get_time() - c->t_ffn0);
    c->stats.ffn_calls[layer]++;
}

int moe_bind(llm_t *m, moe_stage_t *st)
{
    if (!m || !st || !st->blob) {
        if (st) {
            moe_stage_free(st);
        }
        return MOE_ERR_UNBOUND;
    }
    if (!m->int8_ready || m->moe) {
        moe_stage_free(st);
        return MOE_ERR_UNBOUND;
    }
    const int dim = st->dim, hid = st->hidden, layers = st->layers;
    const int experts = st->experts;
    if (m->dim != dim || m->hidden_dim != hid || m->n_layers != layers) {
        ESP_LOGE(TAG, "sidecar %dx%dx%d does not match model %dx%dx%d",
                 dim, hid, layers, m->dim, m->hidden_dim, m->n_layers);
        moe_stage_free(st);
        return MOE_ERR_SHAPE;
    }
    const int stride1 = (dim + 15) & ~15;
    const int stride2 = (hid + 15) & ~15;
    // Mode B gives the sidecar bytes to the vector kernels directly, so the
    // blob must be 16-byte aligned (vld.128 requirement). Mode A hid this by
    // copying into the aligned arena.
    if (((uintptr_t)st->blob & 15) != 0) {
        ESP_LOGE(TAG, "sidecar blob %p is not 16-byte aligned", st->blob);
        moe_stage_free(st);
        return MOE_ERR_SHAPE;
    }
    if (m->w1.rows != layers * hid || m->w1.cols != dim ||
        m->w1.stride != stride1 || m->w3.rows != layers * hid ||
        m->w3.cols != dim || m->w3.stride != stride1 ||
        m->w2.rows != layers * dim || m->w2.cols != hid ||
        m->w2.stride != stride2 ||
        !m->w1.q || !m->w1.scale || !m->w2.q || !m->w2.scale ||
        !m->w3.q || !m->w3.scale) {
        ESP_LOGE(TAG, "arena layout does not match the sidecar");
        moe_stage_free(st);
        return MOE_ERR_SHAPE;
    }

    moe_ctx_t *c = heap_caps_calloc(1, sizeof(*c),
                                    MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!c) {
        moe_stage_free(st);
        return MOE_ERR_NOMEM;
    }
    c->st = *st;
    memset(st, 0, sizeof(*st));
    c->force = -1;
    c->prev_expert = -1;
    c->ptr_expert = -1;
    c->top_k = 1;
    c->access = MOE_ACCESS_MODE;
    c->layer_bytes = (uint32_t)(2 * hid * stride1 + dim * stride2 +
                                (2 * hid + dim) * 4);
    c->buf0 = heap_caps_aligned_alloc(16, (size_t)dim * sizeof(float),
                                      MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    c->buf1 = heap_caps_aligned_alloc(16, (size_t)dim * sizeof(float),
                                      MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!c->buf0 || !c->buf1) {
        free(c->buf0);
        free(c->buf1);
        moe_stage_free(&c->st);
        free(c);
        return MOE_ERR_NOMEM;
    }
    // Optional: the four-way experiment needs it, the published build does
    // not. A failed allocation disables tracing but not the MoE path.
    c->trace = heap_caps_calloc(MOE_TRACE_MAX, sizeof(moe_trace_rec_t),
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    c->trace_n = 0;
    c->cur_prompt = 0;
    c->cur_token = 0;
    c->arena_q[0] = m->w1.q;
    c->arena_q[1] = m->w2.q;
    c->arena_q[2] = m->w3.q;
    c->arena_s[0] = m->w1.scale;
    c->arena_s[1] = m->w2.scale;
    c->arena_s[2] = m->w3.scale;
    for (int i = 0; i < layers; i++) {
        c->cur[i] = -1;
    }
    c->stats.experts = experts;
    c->stats.layers = layers;
    c->stats.mode = MOE_ACCESS_MODE;
    c->stats.top_k = 1;
    m->moe = c;
    m->moe_ffn = moe_ffn;
    m->moe_ffn_done = moe_ffn_done;
    ESP_LOGI(TAG, "bound %d experts to %d layers (access mode %d: %s); "
                  "arena w1 %dx%d/%d w2 %dx%d/%d w3 %dx%d/%d",
             experts, layers, MOE_ACCESS_MODE,
             MOE_ACCESS_MODE == 2 ? "direct PSRAM" : "arena copy",
             m->w1.rows, m->w1.cols, m->w1.stride,
             m->w2.rows, m->w2.cols, m->w2.stride,
             m->w3.rows, m->w3.cols, m->w3.stride);
    return MOE_OK;
}

void moe_unbind(llm_t *m)
{
    if (!m) {
        return;
    }
    moe_ctx_t *c = (moe_ctx_t *)m->moe;
    m->moe_ffn = NULL;
    m->moe_ffn_done = NULL;
    m->moe = NULL;
    if (!c) {
        return;
    }
    // Mode B leaves the qmat_t pointing into the sidecar, which is freed
    // below. Restore the real arena first so the model stays usable.
    m->w1.q = c->arena_q[0];
    m->w1.scale = c->arena_s[0];
    m->w2.q = c->arena_q[1];
    m->w2.scale = c->arena_s[1];
    m->w3.q = c->arena_q[2];
    m->w3.scale = c->arena_s[2];
    free(c->buf0);
    free(c->buf1);
    free(c->trace);
    moe_stage_free(&c->st);
    free(c);
}

void moe_force_expert(llm_t *m, int expert)
{
    moe_ctx_t *c = m ? (moe_ctx_t *)m->moe : NULL;
    if (!c || expert < -1 || expert >= c->st.experts) {
        return;
    }
    c->force = expert;
    if (expert >= 0) {
        c->round_robin = false;
    }
}

void moe_set_round_robin(llm_t *m, bool on)
{
    moe_ctx_t *c = m ? (moe_ctx_t *)m->moe : NULL;
    if (!c) {
        return;
    }
    c->round_robin = on;
    if (on) {
        c->force = -1;
    }
}

void moe_set_top_k(llm_t *m, int k)
{
    moe_ctx_t *c = m ? (moe_ctx_t *)m->moe : NULL;
    if (!c || (k != 1 && k != 2) || k > c->st.experts) {
        return;
    }
    c->top_k = k;
    c->stats.top_k = k;
}

void moe_set_access(llm_t *m, int mode)
{
    moe_ctx_t *c = m ? (moe_ctx_t *)m->moe : NULL;
    if (!c || (mode != 1 && mode != 2) || mode == c->access) {
        return;
    }
    if (mode == 1) {
        // Leaving direct PSRAM: put the arena pointers back before Mode A
        // writes into them, and invalidate the per-layer resident slots.
        m->w1.q = c->arena_q[0];
        m->w1.scale = c->arena_s[0];
        m->w2.q = c->arena_q[1];
        m->w2.scale = c->arena_s[1];
        m->w3.q = c->arena_q[2];
        m->w3.scale = c->arena_s[2];
        for (int i = 0; i < c->st.layers; i++) {
            c->cur[i] = -1;
        }
    }
    c->ptr_expert = -1;
    c->access = mode;
    c->stats.mode = mode;
}

int moe_get_top_k(const llm_t *m)
{
    const moe_ctx_t *c = m ? (const moe_ctx_t *)m->moe : NULL;
    return c ? c->top_k : 1;
}

int moe_get_access(const llm_t *m)
{
    const moe_ctx_t *c = m ? (const moe_ctx_t *)m->moe : NULL;
    return c ? c->access : MOE_ACCESS_MODE;
}

void moe_set_token(llm_t *m, int prompt, int token)
{
    moe_ctx_t *c = m ? (moe_ctx_t *)m->moe : NULL;
    if (!c) {
        return;
    }
    c->cur_prompt = prompt;
    c->cur_token = token;
}

void moe_trace_reset(llm_t *m)
{
    moe_ctx_t *c = m ? (moe_ctx_t *)m->moe : NULL;
    if (c) {
        c->trace_n = 0;
    }
}

uint32_t moe_trace_count(const llm_t *m)
{
    const moe_ctx_t *c = m ? (const moe_ctx_t *)m->moe : NULL;
    return c ? c->trace_n : 0;
}

int moe_trace_get(const llm_t *m, uint32_t i, moe_trace_rec_t *out)
{
    const moe_ctx_t *c = m ? (const moe_ctx_t *)m->moe : NULL;
    if (!c || !out || !c->trace || i >= c->trace_n) {
        return -1;
    }
    *out = c->trace[i];
    return 0;
}

void moe_get_stats(const llm_t *m, moe_stats_t *out)
{
    const moe_ctx_t *c = m ? (const moe_ctx_t *)m->moe : NULL;
    if (!out) {
        return;
    }
    if (!c) {
        memset(out, 0, sizeof(*out));
        return;
    }
    *out = c->stats;
}

void moe_reset_stats(llm_t *m)
{
    moe_ctx_t *c = m ? (moe_ctx_t *)m->moe : NULL;
    if (!c) {
        return;
    }
    memset(&c->stats, 0, sizeof(c->stats));
    c->stats.experts = c->st.experts;
    c->stats.layers = c->st.layers;
    c->stats.mode = c->access;
    c->stats.top_k = c->top_k;
    c->prev_expert = -1;
}

// Drop the resident state so the next forward starts cold. Used between
// prompts in the four-way run, matching the PC trace simulator's cold start.
void moe_cache_reset(llm_t *m)
{
    moe_ctx_t *c = m ? (moe_ctx_t *)m->moe : NULL;
    if (!c) {
        return;
    }
    for (int i = 0; i < c->st.layers; i++) {
        c->cur[i] = -1;
    }
    c->ptr_expert = -1;
    c->prev_expert = -1;
}

const char *moe_strerror(int rc)
{
    switch (rc) {
    case MOE_OK:            return "ok";
    case MOE_ERR_IO:        return "io";
    case MOE_ERR_SIZE:      return "size";
    case MOE_ERR_MAGIC:     return "magic";
    case MOE_ERR_VERSION:   return "version";
    case MOE_ERR_HEADER_CRC:return "header-crc";
    case MOE_ERR_SHA:       return "sha256";
    case MOE_ERR_SHAPE:     return "shape";
    case MOE_ERR_NOMEM:     return "nomem";
    case MOE_ERR_UNBOUND:   return "unbound";
    default:                return "unknown";
    }
}
