// SPDX-License-Identifier: GPL-3.0-only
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

#include "platform/rt_platform.h"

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

// One slot in the bounded PSRAM hot set. The replacement unit is a whole
// expert block because the sidecar layout is per expert across all layers.
typedef struct {
    int expert;             // -1 when the slot is empty
    uint32_t last_used;     // cache tick, lower is older
    uint32_t uses;          // requests served while resident
} moe_slot_t;

typedef struct {
    uint8_t *arena;         // slots * slot_bytes, 16-byte aligned, or NULL
    uint32_t capacity_bytes;
    uint32_t slot_bytes;
    int slots;
    moe_slot_t slot[MOE_MAX_CACHE_SLOTS];
    uint32_t tick;
    uint64_t identity;      // sidecar the arena contents came from
    int prev_top;           // previous call's first expert, -1 when unknown
} moe_cache_t;

// Per-layer expert state plus lifetime counters. Small enough for internal
// SRAM; the sidecar payload itself stays in PSRAM.
typedef struct {
    moe_stage_t st;
    moe_config_t cfg;
    moe_cache_t cache;
    int force;                      // -1 router, 0..E-1 pinned
    bool round_robin;
    uint32_t rr_count[MOE_MAX_LAYERS];
    int cur[MOE_MAX_LAYERS];        // mode A: expert currently in the arena
    int prev_expert;                // last expert selected across calls, -1
    int ptr_expert;                 // mode B: expert the live pointers target
    // Mode B redirects the three arena qmat_t objects; these save the MoE
    // arena so mode A can restore it after a retarget and moe_unbind() can
    // release it.
    int8_t *arena_q[3];
    float *arena_s[3];
    // Backbone FFN backup (PSRAM). Mode A stages experts into the backbone
    // arena, so a layer disabled after a transfer restores its rows from here.
    void *dense_blob;
    int8_t *dense_q[3];
    float *dense_s[3];
    int64_t t_ffn0;                 // start of the current layer's FFN
    // Runtime experiment arms (one image, any configuration).
    int top_k;                      // 1..experts, selected-logit softmax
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
    uint32_t crc = rt_crc32(0, hdr, OFF_HEADER_CRC);
    crc = rt_crc32(crc, zero4, sizeof(zero4));
    crc = rt_crc32(crc, hdr + OFF_PAYLOAD_SHA,
                           MOE_HEADER_BYTES - OFF_PAYLOAD_SHA);
    return crc;
}

static int sha256_payload(const uint8_t *p, size_t n, uint8_t out[32])
{
    return rt_sha256(p, n, out);
}

// Validate the header and every derived range. `st->file_bytes` and `blob`
// must already be set. When `verify_sha` is true the payload is hashed too.
// A streamed stage maps only the header at this point, so it cannot hash the
// payload; version 3 replaces that check with a per-expert CRC on each fetch.
static int parse_sidecar(moe_stage_t *st, bool verify_sha, bool log)
{
    uint8_t *h = st->blob;
    if (st->file_bytes < MOE_HEADER_BYTES || st->file_bytes > MOE_MAX_BYTES ||
        st->blob_bytes < MOE_HEADER_BYTES) {
        return MOE_ERR_SIZE;
    }
    if (memcmp(h + OFF_MAGIC, MOE_MAGIC, 4) != 0) {
        RT_LOGE(TAG, "bad magic %02x%02x%02x%02x", h[0], h[1], h[2], h[3]);
        return MOE_ERR_MAGIC;
    }
    if (rd16(h + OFF_HEADER_BYTES) != MOE_HEADER_BYTES) {
        RT_LOGE(TAG, "unsupported header %u", rd16(h + OFF_HEADER_BYTES));
        return MOE_ERR_VERSION;
    }
    uint16_t version = rd16(h + OFF_VERSION);
    if (version < 1 || version > MOE_VERSION_MAX) {
        RT_LOGE(TAG, "unsupported version %u", version);
        return MOE_ERR_VERSION;
    }
    if (st->streamed && version < 3) {
        RT_LOGE(TAG, "streamed reads need sidecar version 3, got %u",
                 (unsigned)version);
        return MOE_ERR_UNSUPPORTED;
    }
    uint32_t file_bytes = rd32(h + OFF_FILE_BYTES);
    uint32_t payload_bytes = rd32(h + OFF_PAYLOAD_BYTES);
    if (file_bytes != st->file_bytes ||
        payload_bytes != st->file_bytes - MOE_HEADER_BYTES) {
        RT_LOGE(TAG, "size mismatch header=%u actual=%u payload=%u",
                 (unsigned)file_bytes, (unsigned)st->file_bytes,
                 (unsigned)payload_bytes);
        return MOE_ERR_SIZE;
    }
    uint32_t flags = rd32(h + OFF_FLAGS);
    if ((flags & MOE_FLAG_ROUTER_F32) == 0) {
        RT_LOGE(TAG, "router is not float32");
        return MOE_ERR_VERSION;
    }
    if (rd32(h + OFF_HEADER_CRC) != header_crc(h)) {
        RT_LOGE(TAG, "header CRC32 mismatch");
        return MOE_ERR_HEADER_CRC;
    }

    uint16_t dim = rd16(h + OFF_DIM);
    uint16_t hidden = rd16(h + OFF_HIDDEN);
    uint16_t layers = rd16(h + OFF_LAYERS);
    uint16_t experts = rd16(h + OFF_EXPERTS);
    if (dim == 0 || hidden == 0 || layers == 0 || layers > MOE_MAX_LAYERS ||
        experts == 0 || experts > MOE_MAX_EXPERTS) {
        RT_LOGE(TAG, "bad geometry dim=%u hidden=%u layers=%u experts=%u",
                 dim, hidden, layers, experts);
        return MOE_ERR_SHAPE;
    }
    if (h[OFF_ROW_ALIGN] != 16) {
        RT_LOGE(TAG, "row_align %u != 16", h[OFF_ROW_ALIGN]);
        return MOE_ERR_SHAPE;
    }

    st->version = version;
    st->dim = dim;
    st->hidden = hidden;
    st->layers = layers;
    st->experts = experts;
    if (version >= 2) {
        uint32_t mask = rd32(h + MOE_OFF_LAYER_MASK);
        // Bits at or above `layers` would silently never run. Reject them
        // instead of masking them off, so a malformed mask is visible.
        if (layers < 32 && (mask >> layers) != 0) {
            RT_LOGE(TAG, "layer_mask 0x%08x has bits above layer %u",
                     (unsigned)mask, (unsigned)(layers - 1));
            return MOE_ERR_SHAPE;
        }
        st->layer_mask = mask;
    } else {
        st->layer_mask = (layers >= 32) ? 0xFFFFFFFFu
                                        : ((1u << layers) - 1u);
    }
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
        RT_LOGE(TAG, "tensor sizes do not match %ux%ux%u",
                 (unsigned)dim, (unsigned)hidden, (unsigned)layers);
        return MOE_ERR_SHAPE;
    }
    uint32_t qoff[3] = { st->w1q_off, st->w2q_off, st->w3q_off };
    uint32_t qlen[3] = { st->w1q_bytes, st->w2q_bytes, st->w3q_bytes };
    uint32_t soff[3] = { st->w1s_off, st->w2s_off, st->w3s_off };
    uint32_t slen[3] = { st->w1s_bytes, st->w2s_bytes, st->w3s_bytes };
    for (int i = 0; i < 3; i++) {
        if (qoff[i] % 16 != 0 || soff[i] % 4 != 0) {
            RT_LOGE(TAG, "tensor %d misaligned", i);
            return MOE_ERR_SHAPE;
        }
        if ((uint64_t)qoff[i] + qlen[i] > st->expert_bytes ||
            (uint64_t)soff[i] + slen[i] > st->expert_bytes) {
            RT_LOGE(TAG, "tensor %d outside the expert block", i);
            return MOE_ERR_SHAPE;
        }
    }
    if (st->expert_off % 16 != 0 || st->expert_bytes % 16 != 0 ||
        (uint64_t)st->expert_off +
            (uint64_t)experts * st->expert_bytes > payload_bytes) {
        RT_LOGE(TAG, "expert table outside the payload or misaligned");
        return MOE_ERR_SHAPE;
    }
    if (st->router_off % 4 != 0 ||
        st->router_bytes != (uint32_t)layers * experts * dim * 4 ||
        (uint64_t)st->router_off + st->router_bytes > payload_bytes) {
        RT_LOGE(TAG, "router table outside the payload");
        return MOE_ERR_SHAPE;
    }

    if (verify_sha && !st->streamed) {
        uint8_t digest[32];
        if (sha256_payload(st->blob + MOE_HEADER_BYTES, payload_bytes,
                           digest) != 0) {
            RT_LOGE(TAG, "SHA-256 failed");
            return MOE_ERR_IO;
        }
        if (memcmp(digest, h + OFF_PAYLOAD_SHA, sizeof(digest)) != 0) {
            RT_LOGE(TAG, "payload SHA-256 mismatch");
            return MOE_ERR_SHA;
        }
        if (version >= 3) {
            // The whole payload is already resident, so checking the per-block
            // table here is cheap and catches a malformed table before bind.
            for (int e = 0; e < experts; e++) {
                const uint8_t *blk = st->blob + MOE_HEADER_BYTES +
                                     st->expert_off +
                                     (size_t)e * st->expert_bytes;
                uint32_t want = rd32(h + MOE_OFF_EXPERT_CRC + e * 4);
                uint32_t got = rt_crc32(0, blk, st->expert_bytes);
                if (got != want) {
                    RT_LOGE(TAG, "expert %d CRC mismatch", e);
                    return MOE_ERR_SHA;
                }
            }
        }
    }

    if (log) {
        RT_LOGI(TAG, "sidecar ok: %u B, name=\"%s\" build=\"%s\"",
                 (unsigned)st->file_bytes, st->name, st->build);
        RT_LOGI(TAG, "  cfg dim=%u hidden=%u layers=%u experts=%u "
                      "model_crc=0x%08x",
                 dim, hidden, layers, experts, (unsigned)st->model_sanity_crc);
        RT_LOGI(TAG, "  version %u, layer_mask 0x%08x",
                 (unsigned)version, (unsigned)st->layer_mask);
        RT_LOGI(TAG, "  router %u B, expert %u B x %u, w1q=%u w2q=%u w3q=%u",
                 (unsigned)st->router_bytes, (unsigned)st->expert_bytes,
                 experts, (unsigned)st->w1q_bytes, (unsigned)st->w2q_bytes,
                 (unsigned)st->w3q_bytes);
    }
    return MOE_OK;
}

// Read `n` bytes at sidecar-relative offset `off` from the staged source.
// Resident stages copy from the mapped blob; streamed stages read the file or
// partition. A short read is an error, never a partial expert.
static int source_read(const moe_stage_t *st, uint32_t off, void *dst, size_t n)
{
    if (!st || !dst || (uint64_t)off + n > st->file_bytes) {
        return -1;
    }
    if (!st->streamed) {
        memcpy(dst, st->blob + off, n);
        return 0;
    }
    if (st->mapped) {
        // The mapping is read-only and owns the bytes; a copy is the only
        // transfer. Bounds were checked against file_bytes above.
        memcpy(dst, st->map + off, n);
        return 0;
    }
    if (st->from_partition) {
        // The partition stores a 16-byte aligned prefix before the image.
        return rt_partition_read(st->partition, MOE_PART_PREFIX + off, dst, n);
    }
    if (st->fd < 0) {
        return -1;
    }
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(st->fd, (uint8_t *)dst + got, n - got,
                          (off_t)(off + got));
        if (r <= 0) {
            return -1;
        }
        got += (size_t)r;
    }
    return 0;
}

int moe_stage_file_ex(const char *path, moe_stage_t *st, bool streamed)
{
    memset(st, 0, sizeof(*st));
    st->fd = -1;
    snprintf(st->path, sizeof(st->path), "%s", path);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        RT_LOGE(TAG, "open %s failed", path);
        return MOE_ERR_IO;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0 || sb.st_size < MOE_HEADER_BYTES ||
        sb.st_size > MOE_MAX_BYTES) {
        close(fd);
        return MOE_ERR_SIZE;
    }
    size_t sz = (size_t)sb.st_size;
    if (!streamed) {
        // The S3 vector kernels use vld.128, so the expert blocks must stay
        // 16-byte aligned. Mode A copied into an aligned arena and hid this;
        // mode B hands the sidecar bytes to the kernel directly.
        uint8_t *blob = rt_alloc_aligned(16, sz,
                                        RT_MEM_SPIRAM | RT_MEM_8BIT);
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
        st->blob_bytes = sz;
        st->file_bytes = sz;
        int rc = parse_sidecar(st, true, true);
        if (rc != MOE_OK) {
            moe_stage_free(st);
            return rc;
        }
        st->router = st->blob + MOE_HEADER_BYTES + st->router_off;
        return MOE_OK;
    }

    // Streamed: keep the header and router, leave the file open. The expert
    // blocks are fetched later, one whole block at a time.
    uint8_t *hdr = rt_alloc_aligned(16, MOE_HEADER_BYTES,
                                    RT_MEM_SPIRAM | RT_MEM_8BIT);
    if (!hdr) {
        close(fd);
        return MOE_ERR_NOMEM;
    }
    size_t got = 0;
    while (got < MOE_HEADER_BYTES) {
        ssize_t n = read(fd, hdr + got, MOE_HEADER_BYTES - got);
        if (n <= 0) {
            close(fd);
            free(hdr);
            return MOE_ERR_IO;
        }
        got += (size_t)n;
    }
    st->blob = hdr;
    st->blob_bytes = MOE_HEADER_BYTES;
    st->file_bytes = sz;
    st->streamed = true;
    st->fd = fd;
    int rc = parse_sidecar(st, false, true);
    if (rc != MOE_OK) {
        moe_stage_free(st);
        return rc;
    }
    size_t need = MOE_HEADER_BYTES + st->router_bytes;
    uint8_t *blob = rt_alloc_aligned(16, need, RT_MEM_SPIRAM | RT_MEM_8BIT);
    if (!blob) {
        moe_stage_free(st);
        return MOE_ERR_NOMEM;
    }
    memcpy(blob, hdr, MOE_HEADER_BYTES);
    free(hdr);
    st->blob = blob;
    st->blob_bytes = need;
    if (source_read(st, MOE_HEADER_BYTES + st->router_off,
                    blob + MOE_HEADER_BYTES, st->router_bytes) != 0) {
        RT_LOGE(TAG, "streamed router read failed");
        moe_stage_free(st);
        return MOE_ERR_IO;
    }
    st->router = blob + MOE_HEADER_BYTES;
    return MOE_OK;
}

int moe_stage_file(const char *path, moe_stage_t *st)
{
    return moe_stage_file_ex(path, st, false);
}

// Read and validate the header and router for a stage that does not own the
// whole sidecar. The caller has set file_bytes and the read backend.
static int stage_streamed_meta(moe_stage_t *st)
{
    uint8_t *hdr = rt_alloc_aligned(16, MOE_HEADER_BYTES,
                                    RT_MEM_SPIRAM | RT_MEM_8BIT);
    if (!hdr) {
        return MOE_ERR_NOMEM;
    }
    st->blob = hdr;
    st->blob_bytes = MOE_HEADER_BYTES;
    if (source_read(st, 0, hdr, MOE_HEADER_BYTES) != 0) {
        moe_stage_free(st);
        return MOE_ERR_IO;
    }
    int rc = parse_sidecar(st, false, true);
    if (rc != MOE_OK) {
        moe_stage_free(st);
        return rc;
    }
    size_t need = MOE_HEADER_BYTES + st->router_bytes;
    uint8_t *blob = rt_alloc_aligned(16, need, RT_MEM_SPIRAM | RT_MEM_8BIT);
    if (!blob) {
        moe_stage_free(st);
        return MOE_ERR_NOMEM;
    }
    memcpy(blob, hdr, MOE_HEADER_BYTES);
    free(hdr);
    st->blob = blob;
    st->blob_bytes = need;
    if (source_read(st, MOE_HEADER_BYTES + st->router_off,
                    blob + MOE_HEADER_BYTES, st->router_bytes) != 0) {
        RT_LOGE(TAG, "streamed router read failed");
        moe_stage_free(st);
        return MOE_ERR_IO;
    }
    st->router = blob + MOE_HEADER_BYTES;
    return MOE_OK;
}

int moe_stage_partition_ex(const char *label, moe_stage_t *st, bool streamed)
{
    memset(st, 0, sizeof(*st));
    st->fd = -1;
    st->from_partition = true;
    snprintf(st->path, sizeof(st->path), "partition:%s", label);
    snprintf(st->partition, sizeof(st->partition), "%s", label);
    size_t psize = 0;
    if (rt_partition_size(label, &psize) != 0 || psize < MOE_PART_PREFIX) {
        RT_LOGW(TAG, "partition %s not found", label);
        return MOE_ERR_IO;
    }
    uint32_t len = 0;
    if (rt_partition_read(label, 0, &len, sizeof(len)) != 0) {
        return MOE_ERR_IO;
    }
    if (len < MOE_HEADER_BYTES || len > MOE_MAX_BYTES ||
        len > psize - MOE_PART_PREFIX) {
        RT_LOGW(TAG, "partition %s: bad length %u", label, (unsigned)len);
        return MOE_ERR_SIZE;
    }
    if (!streamed) {
        uint8_t *blob = rt_alloc_aligned(16, len,
                                        RT_MEM_SPIRAM | RT_MEM_8BIT);
        if (!blob) {
            return MOE_ERR_NOMEM;
        }
        if (rt_partition_read(label, MOE_PART_PREFIX, blob, len) != 0) {
            free(blob);
            return MOE_ERR_IO;
        }
        st->blob = blob;
        st->blob_bytes = len;
        st->file_bytes = len;
        int rc = parse_sidecar(st, true, true);
        if (rc != MOE_OK) {
            moe_stage_free(st);
            return rc;
        }
        st->router = st->blob + MOE_HEADER_BYTES + st->router_off;
        return MOE_OK;
    }

    st->streamed = true;
    st->file_bytes = len;
    return stage_streamed_meta(st);
}

int moe_stage_partition(const char *label, moe_stage_t *st)
{
    return moe_stage_partition_ex(label, st, false);
}

int moe_stage_partition_map(const char *label, moe_stage_t *st)
{
    memset(st, 0, sizeof(*st));
    st->fd = -1;
    st->streamed = true;
    st->from_partition = true;
    st->mapped = true;
    snprintf(st->path, sizeof(st->path), "partition:%s", label);
    snprintf(st->partition, sizeof(st->partition), "%s", label);
    size_t psize = 0;
    if (rt_partition_size(label, &psize) != 0 || psize < MOE_PART_PREFIX) {
        RT_LOGW(TAG, "partition %s not found", label);
        return MOE_ERR_IO;
    }
    uint32_t len = 0;
    if (rt_partition_read(label, 0, &len, sizeof(len)) != 0) {
        return MOE_ERR_IO;
    }
    if (len < MOE_HEADER_BYTES || len > MOE_MAX_BYTES ||
        len > psize - MOE_PART_PREFIX) {
        RT_LOGW(TAG, "partition %s: bad length %u", label, (unsigned)len);
        return MOE_ERR_SIZE;
    }
    const void *ptr = NULL;
    void *handle = NULL;
    if (rt_partition_map(label, MOE_PART_PREFIX, len, &ptr, &handle) != 0 ||
        !ptr) {
        RT_LOGW(TAG, "partition %s: map %u bytes failed", label,
                (unsigned)len);
        return MOE_ERR_IO;
    }
    st->map = (const uint8_t *)ptr;
    st->map_bytes = len;
    st->map_handle = handle;
    st->file_bytes = len;
    return stage_streamed_meta(st);
}

int moe_stage_save(const moe_stage_t *st, const char *path)
{
    if (!st || !st->blob) {
        return MOE_ERR_UNBOUND;
    }
    if (st->streamed) {
        // A streamed stage maps only the header and router, so it cannot be
        // written back as a whole sidecar.
        return MOE_ERR_UNSUPPORTED;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        RT_LOGE(TAG, "create %s failed", path);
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
            RT_LOGE(TAG, "short write at %u/%u", (unsigned)off,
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
    if (st->fd >= 0) {
        close(st->fd);
    }
    if (st->map_handle) {
        rt_partition_unmap(st->map_handle);
    }
    free(st->blob);
    memset(st, 0, sizeof(*st));
    st->fd = -1;
}

// All expert logits for one layer, using the same sequential float32 dot as the
// top-1 control. The array must hold c->st.experts values.
static void route_logits(const moe_ctx_t *c, int layer, const float *xb,
                         float *out)
{
    const int experts = c->st.experts, dim = c->st.dim;
    const float *r = (const float *)c->st.router +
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

// A stable identity for the bound sidecar. Every cache slot carries it, so a
// rebind that happens to reuse an expert index cannot reuse stale bytes. The
// payload SHA-256 is already in the header and covers the weights; the offsets
// and geometry cover the layout that interprets them.
static uint64_t sidecar_identity(const moe_stage_t *st)
{
    uint64_t h = 1469598103934665603ULL;
    const uint8_t *sha = st->blob + OFF_PAYLOAD_SHA;
    for (int i = 0; i < 32; i++) {
        h ^= sha[i];
        h *= 1099511628211ULL;
    }
    const uint32_t fields[] = {
        st->version, st->dim, st->hidden, st->layers, st->experts,
        st->expert_off, st->expert_bytes, st->router_off, st->router_bytes,
        st->w1q_off, st->w2q_off, st->w3q_off,
    };
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        uint32_t v = fields[i];
        for (int b = 0; b < 4; b++) {
            h ^= (uint8_t)(v >> (8 * b));
            h *= 1099511628211ULL;
        }
    }
    return h;
}

static void cache_note_occupancy(moe_ctx_t *c)
{
    uint32_t occ = 0;
    for (int i = 0; i < c->cache.slots; i++) {
        if (c->cache.slot[i].expert >= 0) {
            occ++;
        }
    }
    c->stats.cache_occupancy = occ;
    if (occ > c->stats.cache_peak_occupancy) {
        c->stats.cache_peak_occupancy = occ;
    }
}

// Recompute the number of resident experts and keep a high-water mark. This is
// instrumentation only: it never changes the replacement decision.
static void note_occupancy(moe_ctx_t *c)
{
    if (c->cfg.source == MOE_SOURCE_STREAMED) {
        cache_note_occupancy(c);
        return;
    }
    uint32_t occ = 0;
    if (c->access == 2) {
        occ = (c->ptr_expert >= 0) ? 1u : 0u;
    } else {
        for (int i = 0; i < c->st.layers; i++) {
            if (c->cur[i] >= 0) {
                occ++;
            }
        }
    }
    c->stats.occupancy = occ;
    if (occ > c->stats.peak_occupancy) {
        c->stats.peak_occupancy = occ;
    }
}

// Invalidate every hot-set entry. The arena stays allocated so a reset does
// not fragment PSRAM.
static void cache_invalidate(moe_ctx_t *c)
{
    for (int i = 0; i < c->cache.slots; i++) {
        c->cache.slot[i].expert = -1;
        c->cache.slot[i].last_used = 0;
        c->cache.slot[i].uses = 0;
    }
    c->cache.tick = 0;
    c->cache.prev_top = -1;
    cache_note_occupancy(c);
    c->stats.cache_peak_occupancy = c->stats.cache_occupancy;
}

// Size the hot set. Returns 0 on success, -1 when the capacity is smaller than
// one expert block, and -2 when the arena cannot be allocated.
static int cache_alloc(moe_ctx_t *c, uint32_t capacity_bytes)
{
    moe_cache_t nc;
    memset(&nc, 0, sizeof(nc));
    nc.identity = sidecar_identity(&c->st);

    if (c->cfg.source != MOE_SOURCE_STREAMED) {
        free(c->cache.arena);
        c->cache = nc;
        c->stats.cache_slots = 0;
        c->stats.cache_capacity_bytes = 0;
        return 0;
    }
    const uint32_t slot_bytes = c->st.expert_bytes;
    if (slot_bytes == 0) {
        return -1;
    }
    if (c->cfg.policy == MOE_POLICY_DISABLED) {
        // DISABLED keeps one staging block. It is not a reuse policy, but a
        // whole block is what carries the per-expert CRC, so every streamed
        // read is verified before a layer slice reaches a kernel.
        capacity_bytes = slot_bytes;
    } else if (capacity_bytes == 0) {
        capacity_bytes = slot_bytes * 2;
    }
    if (capacity_bytes < slot_bytes) {
        return -1;
    }
    int slots = (int)(capacity_bytes / slot_bytes);
    if (slots > MOE_MAX_CACHE_SLOTS) {
        slots = MOE_MAX_CACHE_SLOTS;
    }
    if (slots > c->st.experts) {
        slots = c->st.experts;
    }
    if (slots < 1) {
        return -1;
    }
    uint8_t *arena = rt_alloc_aligned(16, (size_t)slots * slot_bytes,
                                      RT_MEM_SPIRAM | RT_MEM_8BIT);
    if (!arena) {
        return -2;
    }
    nc.arena = arena;
    nc.slot_bytes = slot_bytes;
    nc.capacity_bytes = (uint32_t)slots * slot_bytes;
    nc.slots = slots;
    for (int i = 0; i < slots; i++) {
        nc.slot[i].expert = -1;
    }
    // Swap only after the new arena exists, so a failed resize keeps the old
    // hot set usable.
    free(c->cache.arena);
    c->cache = nc;
    c->stats.cache_slots = (uint32_t)slots;
    c->stats.cache_capacity_bytes = nc.capacity_bytes;
    return 0;
}

static void cache_free(moe_ctx_t *c)
{
    free(c->cache.arena);
    memset(&c->cache, 0, sizeof(c->cache));
}

// Pick a victim. The tuple is (pinned, kept, age), and the smallest wins. A
// pinned expert is avoided first, then an expert selected for this call or the
// previous call's top expert, then the oldest block. When every slot is pinned
// or kept the policy still makes progress by falling back to the oldest.
static int cache_victim(moe_ctx_t *c, uint32_t keep_mask)
{
    for (int i = 0; i < c->cache.slots; i++) {
        if (c->cache.slot[i].expert < 0) {
            return i;
        }
    }
    int best = 0;
    uint32_t best_key = UINT32_MAX;
    for (int i = 0; i < c->cache.slots; i++) {
        const int e = c->cache.slot[i].expert;
        bool pinned = (c->cfg.policy == MOE_POLICY_STATIC) &&
                      ((c->cfg.static_mask >> e) & 1u);
        bool keep = (c->cfg.policy == MOE_POLICY_ORDER_AWARE) &&
                    ((keep_mask >> e) & 1u);
        uint32_t key = (pinned ? 0x80000000u : 0u) |
                       (keep ? 0x40000000u : 0u) |
                       (c->cache.slot[i].last_used & 0x3FFFFFFFu);
        if (key < best_key) {
            best_key = key;
            best = i;
        }
    }
    return best;
}

// Look up or fetch one whole expert block. Returns 0 on success, -2 on a short
// read and -3 on a CRC mismatch. A failed fetch leaves the slot empty, so a
// later request retries instead of reading a partial block.
static int cache_fetch(moe_ctx_t *c, int e, uint32_t keep_mask,
                       uint8_t **out, uint64_t *read_us)
{
    *out = NULL;
    *read_us = 0;
    if (!c->cache.arena || c->cache.slots <= 0) {
        return -1;
    }
    // A slot is only valid for the sidecar it was read from. This is normally
    // guaranteed by rebinding into a fresh arena, but the check makes the
    // invariant local to the fetch path.
    if (c->cache.identity != sidecar_identity(&c->st)) {
        cache_invalidate(c);
        c->cache.identity = sidecar_identity(&c->st);
    }
    for (int i = 0; i < c->cache.slots; i++) {
        if (c->cache.slot[i].expert == e) {
            c->cache.slot[i].last_used = ++c->cache.tick;
            c->cache.slot[i].uses++;
            c->stats.cache_hits++;
            *out = c->cache.arena + (size_t)i * c->cache.slot_bytes;
            return 0;
        }
    }
    const int v = cache_victim(c, keep_mask);
    uint8_t *dst = c->cache.arena + (size_t)v * c->cache.slot_bytes;
    const bool was_valid = c->cache.slot[v].expert >= 0;
    const uint32_t off = MOE_HEADER_BYTES + c->st.expert_off +
                         (uint32_t)e * c->st.expert_bytes;
    int64_t t0 = rt_now_us();
    int rc = source_read(&c->st, off, dst, c->st.expert_bytes);
    uint64_t dt = (uint64_t)(rt_now_us() - t0);
    c->stats.cache_read_us += dt;
    *read_us = dt;
    if (rc != 0) {
        c->cache.slot[v].expert = -1;
        c->stats.cache_io_errors++;
        cache_note_occupancy(c);
        return -2;
    }
    c->stats.cache_bytes_read += c->st.expert_bytes;
    if (c->st.version >= 3) {
        uint32_t want = rd32(c->st.blob + MOE_OFF_EXPERT_CRC + e * 4);
        uint32_t got = rt_crc32(0, dst, c->st.expert_bytes);
        if (got != want) {
            c->cache.slot[v].expert = -1;
            c->stats.cache_io_errors++;
            cache_note_occupancy(c);
            return -3;
        }
    }
    if (was_valid) {
        c->stats.cache_evictions++;
    }
    c->cache.slot[v].expert = e;
    c->cache.slot[v].last_used = ++c->cache.tick;
    c->cache.slot[v].uses = 1;
    c->stats.cache_misses++;
    cache_note_occupancy(c);
    *out = dst;
    return 0;
}

// Make expert `e` the one the FFN kernels will read for `layer`. Returns true
// when no transfer was needed (Mode A: the arena already holds it; Mode B: the
// live pointers already target it). *copy_us receives the transfer time.
// Put one layer's backbone FFN rows back into the arena. Mode A copies an
// expert over exactly this layer's rows, so a layer that routed and is then
// disabled has to read the .m8 weights again. Cheap, and only on an API call.
static void dense_restore_layer(llm_t *m, moe_ctx_t *c, int layer)
{
    if (!c->dense_blob || layer < 0 || layer >= c->st.layers) {
        return;
    }
    const int hid = c->st.hidden, dim = c->st.dim;
    const size_t s1 = (size_t)m->w1.stride;
    const size_t s2 = (size_t)m->w2.stride;
    const size_t r1 = (size_t)layer * hid;
    const size_t r2 = (size_t)layer * dim;
    memcpy(c->arena_q[0] + r1 * s1, c->dense_q[0] + r1 * s1,
           (size_t)hid * s1);
    memcpy(c->arena_q[2] + r1 * s1, c->dense_q[2] + r1 * s1,
           (size_t)hid * s1);
    memcpy(c->arena_q[1] + r2 * s2, c->dense_q[1] + r2 * s2,
           (size_t)dim * s2);
    memcpy(c->arena_s[0] + r1, c->dense_s[0] + r1, (size_t)hid * 4);
    memcpy(c->arena_s[2] + r1, c->dense_s[2] + r1, (size_t)hid * 4);
    memcpy(c->arena_s[1] + r2, c->dense_s[1] + r2, (size_t)dim * 4);
    c->cur[layer] = -1;
    note_occupancy(c);
}

static void dense_restore_all(llm_t *m, moe_ctx_t *c)
{
    for (int i = 0; i < c->st.layers; i++) {
        dense_restore_layer(m, c, i);
    }
}

static bool ensure_expert(llm_t *m, moe_ctx_t *c, int layer, int e,
                          uint32_t keep_mask, uint64_t *copy_us)
{
    const int hid = c->st.hidden, dim = c->st.dim;
    const size_t s1 = (size_t)m->w1.stride;
    const size_t s2 = (size_t)m->w2.stride;
    const size_t r1 = (size_t)layer * hid;
    const size_t r2 = (size_t)layer * dim;
    int64_t t0 = rt_now_us();
    *copy_us = 0;

    if (c->cfg.source == MOE_SOURCE_STREAMED) {
        // Every streamed read goes through cache_fetch(), which reads a whole
        // expert block and verifies its CRC before any slice reaches a kernel.
        // DISABLED keeps a single staging slot rather than bypassing the
        // check, because a per-slice read cannot be covered by a per-block
        // CRC.
        uint8_t *blk = NULL;
        uint64_t read_us = 0;
        int frc = cache_fetch(c, e, keep_mask, &blk, &read_us);
        if (frc != 0) {
            m->moe_error = (frc == -2) ? MOE_ERR_IO : MOE_ERR_CACHE;
            return false;
        }
        if (c->access == 2) {
            // Point the kernels at the hot-set block. The block holds every
            // layer for this expert, so the kernel's row offset is unchanged.
            if (c->ptr_expert == e) {
                return true;
            }
            if (c->ptr_expert >= 0) {
                c->stats.evictions++;
            }
            m->w1.q = (int8_t *)(blk + c->st.w1q_off);
            m->w1.scale = (float *)(blk + c->st.w1s_off);
            m->w3.q = (int8_t *)(blk + c->st.w3q_off);
            m->w3.scale = (float *)(blk + c->st.w3s_off);
            m->w2.q = (int8_t *)(blk + c->st.w2q_off);
            m->w2.scale = (float *)(blk + c->st.w2s_off);
            c->ptr_expert = e;
            c->stats.direct_calls++;
            c->stats.direct_bytes += c->layer_bytes;
            *copy_us = read_us + (uint64_t)(rt_now_us() - t0);
            c->stats.direct_us += *copy_us;
            note_occupancy(c);
            return false;
        }

        // Mode A: the hot set avoids the storage read, then the layer slice
        // is copied into the internal arena exactly as in RESIDENT mode.
        if (c->cur[layer] == e) {
            return true;
        }
        if (c->cur[layer] >= 0) {
            c->stats.evictions++;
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
        *copy_us = read_us + (uint64_t)(rt_now_us() - t0);
        c->stats.copy_us += *copy_us;
        note_occupancy(c);
        return false;
    }

    const uint8_t *blk = c->st.blob + MOE_HEADER_BYTES + c->st.expert_off +
                         (size_t)e * c->st.expert_bytes;
    if (c->access == 2) {
        // Direct PSRAM: retarget the three qmat_t objects at this expert's
        // block. The block holds all layers for the expert, so the kernel's
        // layer-row offset still selects the right slice.
        if (c->ptr_expert == e) {
            return true;
        }
        if (c->ptr_expert >= 0) {
            c->stats.evictions++;
        }
        m->w1.q = (int8_t *)(blk + c->st.w1q_off);
        m->w1.scale = (float *)(blk + c->st.w1s_off);
        m->w3.q = (int8_t *)(blk + c->st.w3q_off);
        m->w3.scale = (float *)(blk + c->st.w3s_off);
        m->w2.q = (int8_t *)(blk + c->st.w2q_off);
        m->w2.scale = (float *)(blk + c->st.w2s_off);
        c->ptr_expert = e;
        c->stats.direct_calls++;
        c->stats.direct_bytes += c->layer_bytes;
        *copy_us = (uint64_t)(rt_now_us() - t0);
        c->stats.direct_us += *copy_us;
        note_occupancy(c);
        return false;
    }

    // Mode A: one slot per layer. Copy the selected expert's layer slice.
    if (c->cur[layer] == e) {
        return true;
    }
    if (c->cur[layer] >= 0) {
        c->stats.evictions++;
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
    *copy_us = (uint64_t)(rt_now_us() - t0);
    c->stats.copy_us += *copy_us;
    note_occupancy(c);
    return false;
}

static void trace_push(moe_ctx_t *c, const moe_trace_rec_t *rec)
{
    if (c->trace && c->trace_n < MOE_TRACE_MAX) {
        c->trace[c->trace_n++] = *rec;
    }
}

// Deterministic top-k selection: descending score, then ascending expert id.
// Fills sel[0..k-1] and gate[0..k-1]. The gate is a softmax over the selected
// logits only, matching the top-2 behaviour shipped in v0.2.0.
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
    int k = c->top_k;
    if (k < 1) {
        k = 1;
    }
    if (k > experts) {
        k = experts;
    }
    c->t_ffn0 = rt_now_us();

    float rlog[MOE_MAX_EXPERTS];
    memset(rlog, 0, sizeof(rlog));
    int sel[MOE_MAX_EXPERTS] = { 0 };
    float gate[MOE_MAX_EXPERTS] = { 0.0f };
    const bool learned = (c->force < 0 && !c->round_robin);

    // A pinned or round-robin control is a top-1 experiment only. Any k > 1
    // uses the learned router, as top-2 did in v0.2.0.
    if (k > 1 || learned) {
        route_logits(c, layer, xb, rlog);
    }

    if (k == 1) {
        int e1;
        if (c->force >= 0) {
            e1 = c->force;
        } else if (c->round_robin) {
            e1 = (int)(c->rr_count[layer]++ % (uint32_t)experts);
        } else {
            e1 = 0;
            for (int i = 1; i < experts; i++) {
                if (rlog[i] > rlog[e1]) {
                    e1 = i;
                }
            }
        }
        sel[0] = e1;
        gate[0] = 1.0f;
    } else {
        select_top_k(rlog, experts, k, sel, gate);
    }

    c->stats.route_calls++;
    for (int j = 0; j < k; j++) {
        c->stats.route_count[sel[j]]++;
        c->stats.layer_count[layer][sel[j]]++;
    }
    if (c->prev_expert >= 0) {
        if (sel[0] == c->prev_expert) {
            c->stats.repeats++;
        } else {
            c->stats.switches++;
        }
    }
    c->prev_expert = sel[0];
    c->stats.last_expert[layer] = sel[0];
    c->stats.last_k[layer] = k;
    c->stats.k_hist[k]++;
    if (k >= 2) {
        c->stats.pairs++;
    }

    const int resident = (c->access == 2) ? c->ptr_expert : c->cur[layer];
    c->stats.last_resident[layer] = resident;
    c->stats.last_pair[layer][0] = sel[0];
    c->stats.last_pair[layer][1] = (k >= 2) ? sel[1] : -1;
    c->stats.last_gates[layer][0] = gate[0];
    c->stats.last_gates[layer][1] = (k >= 2) ? gate[1] : 0.0f;

    // Execute the resident first when it is selected, so it costs no fetch.
    // Otherwise run in reverse score order, which leaves the highest-gate
    // expert resident. The top-2 arithmetic is unchanged: the weighted sum is
    // the same two terms, and float addition is commutative.
    int order[MOE_MAX_EXPERTS];
    int no = 0;
    bool resident_selected = false;
    for (int j = 0; j < k; j++) {
        if (sel[j] == resident) {
            resident_selected = true;
        }
    }
    if (resident_selected) {
        order[no++] = resident;
        for (int j = 0; j < k; j++) {
            if (sel[j] != resident) {
                order[no++] = sel[j];
            }
        }
    } else {
        for (int j = k - 1; j >= 0; j--) {
            order[no++] = sel[j];
        }
    }

    moe_trace_rec_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.prompt = (uint16_t)c->cur_prompt;
    rec.token = (uint16_t)c->cur_token;
    rec.layer = (uint8_t)layer;
    rec.e1 = (int8_t)sel[0];
    rec.e2 = (int8_t)((k >= 2) ? sel[1] : -1);
    rec.g1 = gate[0];
    rec.g2 = (k >= 2) ? gate[1] : 0.0f;
    rec.top_k = (uint8_t)k;
    rec.access = (uint8_t)c->access;
    rec.k = (uint8_t)k;
    for (int j = 0; j < k; j++) {
        rec.ek[j] = (int8_t)sel[j];
        rec.gk[j] = gate[j];
    }
    if (k > 1 || learned) {
        memcpy(rec.router, rlog, sizeof(rlog));
    }

    // ORDER_AWARE keeps the experts selected for this call and the previous
    // call's top expert when it chooses a victim. LRU ignores the mask.
    uint32_t keep_mask = 0;
    for (int j = 0; j < k; j++) {
        keep_mask |= 1u << sel[j];
    }
    if (c->cache.prev_top >= 0) {
        keep_mask |= 1u << c->cache.prev_top;
    }

    uint64_t fetch_us = 0;
    uint64_t compute_us = 0;
    uint32_t refills = 0;
    bool first_out = true;
    for (int oi = 0; oi < no; oi++) {
        const int e = order[oi];
        float g = 0.0f;
        for (int j = 0; j < k; j++) {
            if (sel[j] == e) {
                g = gate[j];
                break;
            }
        }
        uint64_t cpy = 0;
        const bool hit = ensure_expert(m, c, layer, e, keep_mask, &cpy);
        if (m->moe_error) {
            // A short read or a CRC mismatch means this expert's weights are
            // not available. Stop before the kernels see a partial block; the
            // forward returns an error and the KV position is not committed.
            return;
        }
        fetch_us += cpy;
        c->stats.expert_requests++;
        if (hit) {
            c->stats.hits++;
        } else {
            c->stats.misses++;
            refills++;
        }
        const int64_t t1 = rt_now_us();
        if (k == 1) {
            llm_ffn_int8(m, layer, xb, out);
        } else {
            llm_ffn_int8(m, layer, xb, c->buf0);
            if (first_out) {
                for (int i = 0; i < dim; i++) {
                    out[i] = g * c->buf0[i];
                }
                first_out = false;
            } else {
                for (int i = 0; i < dim; i++) {
                    out[i] += g * c->buf0[i];
                }
            }
        }
        compute_us += (uint64_t)(rt_now_us() - t1);
    }

    c->cache.prev_top = sel[0];
    const int after = (c->access == 2) ? c->ptr_expert : c->cur[layer];
    if (c->access == 2) {
        c->stats.retargets += refills;
    }
    uint8_t ord = 2;
    if (k > 1) {
        if (order[0] == sel[0]) {
            ord = 0;
        } else if (order[0] == sel[1]) {
            ord = 1;
        }
    }
    c->stats.last_order[layer] = ord;
    c->stats.last_refills[layer] = (c->access == 2) ? 0 : refills;
    c->stats.last_retargets[layer] = (c->access == 2) ? refills : 0;

    rec.resident_before = (int8_t)resident;
    rec.resident_after = (int8_t)after;
    rec.order = ord;
    rec.refills = (uint8_t)((c->access == 2) ? 0 : refills);
    rec.retargets = (uint8_t)((c->access == 2) ? refills : 0);
    rec.bytes_copied = (c->access == 2) ? 0 : refills * c->layer_bytes;
    rec.psram_bytes = (c->access == 2) ? (uint32_t)(no * c->layer_bytes)
                                       : refills * c->layer_bytes;
    rec.copy_us = (uint32_t)fetch_us;
    rec.compute_us = (uint32_t)compute_us;
    rec.ffn_us = (uint32_t)(rt_now_us() - c->t_ffn0);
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
    c->stats.ffn_us[layer] += (uint64_t)(rt_now_us() - c->t_ffn0);
    c->stats.ffn_calls[layer]++;
}

int moe_bind_ex(llm_t *m, moe_stage_t *st, const moe_config_t *cfg_in)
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
    moe_config_t cfg = cfg_in ? *cfg_in : (moe_config_t)MOE_CONFIG_DEFAULT;
    if (cfg.source != MOE_SOURCE_RESIDENT &&
        cfg.source != MOE_SOURCE_STREAMED) {
        moe_stage_free(st);
        return MOE_ERR_UNSUPPORTED;
    }
    if (cfg.policy < MOE_POLICY_DISABLED || cfg.policy > MOE_POLICY_STATIC) {
        moe_stage_free(st);
        return MOE_ERR_UNSUPPORTED;
    }
    if (cfg.source == MOE_SOURCE_RESIDENT && cfg.policy != MOE_POLICY_DISABLED) {
        // A hot set over a fully resident sidecar would cost more memory and
        // change no fetch, so it is refused instead of silently ignored.
        moe_stage_free(st);
        return MOE_ERR_UNSUPPORTED;
    }
    if (cfg.source == MOE_SOURCE_STREAMED && st->version < 3) {
        moe_stage_free(st);
        return MOE_ERR_UNSUPPORTED;
    }
    if (st->experts < 32 && (cfg.static_mask >> st->experts) != 0) {
        moe_stage_free(st);
        return MOE_ERR_SHAPE;
    }
    const int dim = st->dim, hid = st->hidden, layers = st->layers;
    const int experts = st->experts;
    if (m->dim != dim || m->hidden_dim != hid || m->n_layers != layers) {
        RT_LOGE(TAG, "sidecar %dx%dx%d does not match model %dx%dx%d",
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
        RT_LOGE(TAG, "sidecar blob %p is not 16-byte aligned", st->blob);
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
        RT_LOGE(TAG, "arena layout does not match the sidecar");
        moe_stage_free(st);
        return MOE_ERR_SHAPE;
    }

    moe_ctx_t *c = rt_calloc(1, sizeof(*c),
                                    RT_MEM_INTERNAL | RT_MEM_8BIT);
    if (!c) {
        moe_stage_free(st);
        return MOE_ERR_NOMEM;
    }
    c->st = *st;
    memset(st, 0, sizeof(*st));
    st->fd = -1;
    c->cfg = cfg;
    c->force = -1;
    c->prev_expert = -1;
    c->ptr_expert = -1;
    c->top_k = 1;
    c->access = MOE_ACCESS_MODE;
    // The sidecar declares which layers use MoE. Version 1 sets every bit;
    // version 2 can leave layers dense. llm.c tests the bit before calling
    // the hook, so a dense layer never routes or records MoE statistics.
    m->moe_layer_mask = c->st.layer_mask;
    c->layer_bytes = (uint32_t)(2 * hid * stride1 + dim * stride2 +
                                (2 * hid + dim) * 4);
    int crc = cache_alloc(c, cfg.capacity_bytes);
    if (crc != 0) {
        m->moe_layer_mask = 0;
        moe_stage_free(&c->st);
        free(c);
        return crc == -1 ? MOE_ERR_CACHE : MOE_ERR_NOMEM;
    }
    c->buf0 = rt_alloc_aligned(16, (size_t)dim * sizeof(float),
                                      RT_MEM_INTERNAL | RT_MEM_8BIT);
    c->buf1 = rt_alloc_aligned(16, (size_t)dim * sizeof(float),
                                      RT_MEM_INTERNAL | RT_MEM_8BIT);
    if (!c->buf0 || !c->buf1) {
        free(c->buf0);
        free(c->buf1);
        cache_free(c);
        m->moe_layer_mask = 0;
        moe_stage_free(&c->st);
        free(c);
        return MOE_ERR_NOMEM;
    }
    // Optional: the four-way experiment needs it, the published build does
    // not. A failed allocation disables tracing but not the MoE path.
    c->trace = rt_calloc(MOE_TRACE_MAX, sizeof(moe_trace_rec_t),
                                RT_MEM_SPIRAM | RT_MEM_8BIT);
    c->trace_n = 0;
    c->cur_prompt = 0;
    c->cur_token = 0;
    // Backbone FFN backup, taken before the first expert transfer. Mode A
    // stages experts into the backbone arena, so a layer disabled after a
    // transfer needs its rows back. PSRAM; one model FFN in size. This keeps
    // the hot arena in its original internal placement.
    const size_t q1 = (size_t)layers * hid * stride1;
    const size_t q2 = (size_t)layers * dim * stride2;
    const size_t s1b = (size_t)layers * hid * 4;
    const size_t s2b = (size_t)layers * dim * 4;
    const size_t btotal = 2 * q1 + q2 + 2 * s1b + s2b;
    c->dense_blob = rt_alloc_aligned(16, btotal, RT_MEM_SPIRAM | RT_MEM_8BIT);
    if (!c->dense_blob) {
        free(c->buf0);
        free(c->buf1);
        free(c->trace);
        cache_free(c);
        m->moe_layer_mask = 0;
        moe_stage_free(&c->st);
        free(c);
        return MOE_ERR_NOMEM;
    }
    uint8_t *db = (uint8_t *)c->dense_blob;
    c->dense_q[0] = (int8_t *)db;
    c->dense_q[1] = (int8_t *)(db + q1);
    c->dense_q[2] = (int8_t *)(db + q1 + q2);
    float *ds = (float *)(db + 2 * q1 + q2);
    c->dense_s[0] = ds;
    c->dense_s[1] = (float *)((uint8_t *)ds + s1b);
    c->dense_s[2] = (float *)((uint8_t *)ds + s1b + s2b);
    memcpy(c->dense_q[0], m->w1.q, q1);
    memcpy(c->dense_q[1], m->w2.q, q2);
    memcpy(c->dense_q[2], m->w3.q, q1);
    memcpy(c->dense_s[0], m->w1.scale, s1b);
    memcpy(c->dense_s[1], m->w2.scale, s2b);
    memcpy(c->dense_s[2], m->w3.scale, s1b);
    m->dense_w1 = m->w1;
    m->dense_w2 = m->w2;
    m->dense_w3 = m->w3;
    m->dense_saved = true;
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
    c->stats.source = cfg.source;
    c->stats.policy = cfg.policy;
    c->stats.cache_slots = c->cache.slots;
    c->stats.cache_capacity_bytes = c->cache.capacity_bytes;
    c->stats.top_k = 1;
    for (int i = 0; i < layers; i++) {
        if ((c->st.layer_mask >> i) & 1u) {
            c->stats.enabled_layers++;
            c->stats.layer_enabled[i] = true;
        }
    }
    m->moe = c;
    m->moe_ffn = moe_ffn;
    m->moe_ffn_done = moe_ffn_done;
    RT_LOGI(TAG, "bound %d experts to %d of %d layers (access mode %d: %s); "
                  "arena w1 %dx%d/%d w2 %dx%d/%d w3 %dx%d/%d",
             experts, (int)c->stats.enabled_layers, layers, MOE_ACCESS_MODE,
             MOE_ACCESS_MODE == 2 ? "direct PSRAM" : "arena copy",
             m->w1.rows, m->w1.cols, m->w1.stride,
             m->w2.rows, m->w2.cols, m->w2.stride,
             m->w3.rows, m->w3.cols, m->w3.stride);
    RT_LOGI(TAG, "source %s, policy %d, hot set %d x %u B = %u B",
             cfg.source == MOE_SOURCE_STREAMED ? "streamed" : "resident",
             cfg.policy, c->cache.slots, (unsigned)c->cache.slot_bytes,
             (unsigned)c->cache.capacity_bytes);
    return MOE_OK;
}

int moe_bind(llm_t *m, moe_stage_t *st)
{
    return moe_bind_ex(m, st, NULL);
}

size_t moe_ctx_size(void)
{
    return sizeof(moe_ctx_t);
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
    m->moe_layer_mask = 0;
    if (!c) {
        return;
    }
    // Mode A may have staged an expert over a layer's backbone rows. Put the
    // backbone back before the backup is freed, so a later bind starts clean.
    dense_restore_all(m, c);
    // Mode B leaves the qmat_t pointing into the sidecar, which is freed
    // below. Restore the backbone views so the model stays usable.
    if (m->dense_saved) {
        m->w1 = m->dense_w1;
        m->w2 = m->dense_w2;
        m->w3 = m->dense_w3;
        m->dense_saved = false;
    }
    free(c->dense_blob);
    free(c->buf0);
    free(c->buf1);
    free(c->trace);
    cache_free(c);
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

int moe_set_top_k(llm_t *m, int k)
{
    moe_ctx_t *c = m ? (moe_ctx_t *)m->moe : NULL;
    if (!c) {
        return MOE_ERR_UNBOUND;
    }
    if (k < 1 || k > c->st.experts) {
        return MOE_ERR_SHAPE;
    }
    c->top_k = k;
    c->stats.top_k = k;
    return MOE_OK;
}

int moe_expert_count(const llm_t *m)
{
    const moe_ctx_t *c = m ? (const moe_ctx_t *)m->moe : NULL;
    return c ? c->st.experts : 0;
}

int moe_set_layer_enabled(llm_t *m, int layer, bool on)
{
    moe_ctx_t *c = m ? (moe_ctx_t *)m->moe : NULL;
    if (!c) {
        return MOE_ERR_UNBOUND;
    }
    if (layer < 0 || layer >= c->st.layers) {
        return MOE_ERR_SHAPE;
    }
    const uint32_t bit = 1u << layer;
    if (on) {
        m->moe_layer_mask |= bit;
    } else {
        m->moe_layer_mask &= ~bit;
        // The arena may hold an expert for this layer. A dense layer must read
        // the backbone, so put the .m8 rows back.
        dense_restore_layer(m, c, layer);
    }
    c->stats.layer_enabled[layer] = on;
    uint32_t n = 0;
    for (int i = 0; i < c->st.layers; i++) {
        if ((m->moe_layer_mask >> i) & 1u) {
            n++;
        }
    }
    c->stats.enabled_layers = n;
    return MOE_OK;
}

bool moe_get_layer_enabled(const llm_t *m, int layer)
{
    const moe_ctx_t *c = m ? (const moe_ctx_t *)m->moe : NULL;
    if (!c || layer < 0 || layer >= c->st.layers) {
        return false;
    }
    return ((m->moe_layer_mask >> layer) & 1u) != 0;
}

int moe_enabled_layer_count(const llm_t *m)
{
    const moe_ctx_t *c = m ? (const moe_ctx_t *)m->moe : NULL;
    if (!c) {
        return 0;
    }
    int n = 0;
    for (int i = 0; i < c->st.layers; i++) {
        if ((m->moe_layer_mask >> i) & 1u) {
            n++;
        }
    }
    return n;
}

// Point the qmat_t objects back at the internal backbone arena and restore the
// dense rows of every disabled layer. Used when leaving Mode B, and before a
// hot-set resize frees the arena that Mode B was pointing into.
static void restore_backbone_views(llm_t *m, moe_ctx_t *c)
{
    m->w1.q = c->arena_q[0];
    m->w1.scale = c->arena_s[0];
    m->w2.q = c->arena_q[1];
    m->w2.scale = c->arena_s[1];
    m->w3.q = c->arena_q[2];
    m->w3.scale = c->arena_s[2];
    for (int i = 0; i < c->st.layers; i++) {
        c->cur[i] = -1;
    }
    // Mode B never wrote the arena, but a disabled layer may have been
    // clobbered before the switch. Restore those rows now.
    for (int i = 0; i < c->st.layers; i++) {
        if (((m->moe_layer_mask >> i) & 1u) == 0) {
            dense_restore_layer(m, c, i);
        }
    }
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
        restore_backbone_views(m, c);
    }
    c->ptr_expert = -1;
    c->access = mode;
    c->stats.mode = mode;
    note_occupancy(c);
}

int moe_set_cache_policy(llm_t *m, int policy, uint32_t capacity_bytes,
                         uint32_t static_mask)
{
    moe_ctx_t *c = m ? (moe_ctx_t *)m->moe : NULL;
    if (!c) {
        return MOE_ERR_UNBOUND;
    }
    if (c->cfg.source != MOE_SOURCE_STREAMED) {
        return MOE_ERR_UNSUPPORTED;
    }
    if (policy < MOE_POLICY_DISABLED || policy > MOE_POLICY_STATIC) {
        return MOE_ERR_UNSUPPORTED;
    }
    if (c->st.experts < 32 && (static_mask >> c->st.experts) != 0) {
        return MOE_ERR_SHAPE;
    }
    const moe_config_t old = c->cfg;
    // Mode B may point into the old cache arena, which the resize frees.
    if (c->access == 2) {
        restore_backbone_views(m, c);
        c->ptr_expert = -1;
    }
    c->cfg.policy = policy;
    c->cfg.capacity_bytes = capacity_bytes;
    c->cfg.static_mask = static_mask;
    int rc = cache_alloc(c, capacity_bytes);
    if (rc != 0) {
        c->cfg = old;
        return rc == -1 ? MOE_ERR_CACHE : MOE_ERR_NOMEM;
    }
    c->ptr_expert = -1;
    for (int i = 0; i < c->st.layers; i++) {
        c->cur[i] = -1;
    }
    c->stats.source = c->cfg.source;
    c->stats.policy = policy;
    c->stats.cache_slots = (uint32_t)c->cache.slots;
    c->stats.cache_capacity_bytes = c->cache.capacity_bytes;
    note_occupancy(c);
    return MOE_OK;
}

int moe_get_source(const llm_t *m)
{
    const moe_ctx_t *c = m ? (const moe_ctx_t *)m->moe : NULL;
    return c ? c->cfg.source : MOE_SOURCE_RESIDENT;
}

size_t moe_sidecar_bytes(const llm_t *m)
{
    const moe_ctx_t *c = m ? (const moe_ctx_t *)m->moe : NULL;
    return c ? c->st.file_bytes : 0;
}

int moe_get_policy(const llm_t *m)
{
    const moe_ctx_t *c = m ? (const moe_ctx_t *)m->moe : NULL;
    return c ? c->cfg.policy : MOE_POLICY_DISABLED;
}

uint32_t moe_cache_capacity(const llm_t *m)
{
    const moe_ctx_t *c = m ? (const moe_ctx_t *)m->moe : NULL;
    return c ? c->cache.capacity_bytes : 0;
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
    // Derived fields are recomputed so a caller never sees a stale rate.
    out->enabled_layers = 0;
    for (int i = 0; i < c->st.layers; i++) {
        out->layer_enabled[i] = ((m->moe_layer_mask >> i) & 1u) != 0;
        if (out->layer_enabled[i]) {
            out->enabled_layers++;
        }
    }
    out->hit_rate = out->expert_requests
                        ? (float)out->hits / (float)out->expert_requests
                        : 0.0f;
    out->source = c->cfg.source;
    out->policy = c->cfg.policy;
    out->cache_slots = (uint32_t)c->cache.slots;
    out->cache_capacity_bytes = c->cache.capacity_bytes;
    if (c->cfg.source == MOE_SOURCE_STREAMED) {
        // The fetch view is the storage read, not the arena copy. A Mode A
        // cache hit still copies into the arena, but it did not touch storage.
        out->expert_fetches = c->stats.cache_misses;
        out->expert_fetch_bytes = c->stats.cache_bytes_read;
        out->expert_fetch_us = c->stats.cache_read_us;
    } else {
        out->expert_fetches = (c->access == 2) ? c->stats.direct_calls
                                               : c->stats.copies;
        out->expert_fetch_bytes = (c->access == 2) ? c->stats.direct_bytes
                                                   : c->stats.copy_bytes;
        out->expert_fetch_us = (c->access == 2) ? c->stats.direct_us
                                                : c->stats.copy_us;
    }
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
    c->stats.source = c->cfg.source;
    c->stats.policy = c->cfg.policy;
    c->stats.cache_slots = (uint32_t)c->cache.slots;
    c->stats.cache_capacity_bytes = c->cache.capacity_bytes;
    c->stats.top_k = c->top_k;
    for (int i = 0; i < c->st.layers; i++) {
        c->stats.layer_enabled[i] = ((m->moe_layer_mask >> i) & 1u) != 0;
        if (c->stats.layer_enabled[i]) {
            c->stats.enabled_layers++;
        }
    }
    c->prev_expert = -1;
    // A reset starts a new measurement window: occupancy is whatever is
    // resident now, and the high-water mark starts there, not at the previous
    // window's peak.
    note_occupancy(c);
    if (c->cfg.source == MOE_SOURCE_STREAMED) {
        c->stats.cache_peak_occupancy = c->stats.cache_occupancy;
    } else {
        c->stats.peak_occupancy = c->stats.occupancy;
    }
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
    if (c->cfg.source == MOE_SOURCE_STREAMED) {
        cache_invalidate(c);
    } else {
        note_occupancy(c);
    }
}

#ifdef RT_TEST_FAULTS
// Test-only: expose the deterministic selection so the host can check the
// ordering and gate math without depending on model activations.
void moe_test_select(const float *logits, int experts, int k, int *sel,
                     float *gate)
{
    select_top_k(logits, experts, k, sel, gate);
}
#endif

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
    case MOE_ERR_UNSUPPORTED:return "unsupported";
    case MOE_ERR_CACHE:     return "cache";
    default:                return "unknown";
    }
}
