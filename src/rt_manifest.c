// SPDX-License-Identifier: GPL-3.0-only
// Model manifest parser and model inspector. See rt_manifest.h.
//
// The parser is deliberately small and strict. It understands exactly the
// schema in docs/MANIFEST.md: objects, strings, unsigned integers, booleans
// and arrays of strings. It rejects unknown keys, duplicate keys, trailing
// data, negative or fractional numbers, and non-ASCII escapes. That turns a
// typo in a manifest into a clear error instead of a silently ignored field.

#include "rt_manifest.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/model_lib.h"
#include "platform/rt_platform.h"
#include "rt_envelope.h"

static const char *TAG = "manifest";

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// ---------------------------------------------------------------------------
// JSON cursor
// ---------------------------------------------------------------------------

typedef struct {
    const char *p;
    const char *end;
} jsp;

static void js_ws(jsp *j)
{
    while (j->p < j->end) {
        char c = *j->p;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            j->p++;
        } else {
            break;
        }
    }
}

static bool js_eat(jsp *j, char c)
{
    js_ws(j);
    if (j->p < j->end && *j->p == c) {
        j->p++;
        return true;
    }
    return false;
}

static bool js_peek(jsp *j, char c)
{
    js_ws(j);
    return j->p < j->end && *j->p == c;
}
static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Parse a JSON string into `out`. Truncation is an error, not a silent cut,
// because a truncated id or licence string is a different value.
static bool js_string(jsp *j, char *out, size_t cap)
{
    js_ws(j);
    if (j->p >= j->end || *j->p != '"') {
        return false;
    }
    j->p++;
    size_t n = 0;
    while (j->p < j->end) {
        unsigned char c = (unsigned char)*j->p++;
        if (c == '"') {
            if (n >= cap) {
                return false;
            }
            out[n] = '\0';
            return true;
        }
        if (c < 0x20) {
            return false;
        }
        if (c == '\\') {
            if (j->p >= j->end) {
                return false;
            }
            char e = *j->p++;
            switch (e) {
            case '"':  c = '"';  break;
            case '\\': c = '\\'; break;
            case '/':  c = '/';  break;
            case 'b':  c = '\b'; break;
            case 'f':  c = '\f'; break;
            case 'n':  c = '\n'; break;
            case 'r':  c = '\r'; break;
            case 't':  c = '\t'; break;
            case 'u': {
                // ASCII only. A manifest field is an id, path or licence
                // name; accepting multi-byte escapes would add encoding
                // surface for no benefit.
                if (j->end - j->p < 4) {
                    return false;
                }
                int h0 = hexval(j->p[0]), h1 = hexval(j->p[1]);
                int h2 = hexval(j->p[2]), h3 = hexval(j->p[3]);
                if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) {
                    return false;
                }
                unsigned v = (unsigned)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                if (v > 0x7F) {
                    return false;
                }
                c = (unsigned char)v;
                j->p += 4;
                break;
            }
            default:
                return false;
            }
        }
        if (n >= cap) {
            return false;
        }
        out[n++] = (char)c;
    }
    return false;
}

static bool js_uint(jsp *j, uint32_t *out)
{
    js_ws(j);
    const char *s = j->p;
    if (s >= j->end || *s < '0' || *s > '9') {
        return false;
    }
    uint32_t v = 0;
    while (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
        unsigned d = (unsigned)(*j->p - '0');
        if (v > (UINT32_MAX - d) / 10u) {
            return false;
        }
        v = v * 10u + d;
        j->p++;
    }
    // Reject 1.5, 1e3 and 1x.
    if (j->p < j->end) {
        char c = *j->p;
        if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') {
            return false;
        }
    }
    *out = v;
    return true;
}

// Read a `"0x1a2b3c4d"` string or a plain number.
static bool js_crc32(jsp *j, uint32_t *out)
{
    js_ws(j);
    if (j->p < j->end && *j->p == '"') {
        char s[16];
        if (!js_string(j, s, sizeof(s))) {
            return false;
        }
        size_t n = strlen(s);
        if (n < 3 || s[0] != '0' || (s[1] != 'x' && s[1] != 'X')) {
            return false;
        }
        uint32_t v = 0;
        for (size_t i = 2; i < n; i++) {
            int h = hexval(s[i]);
            if (h < 0) {
                return false;
            }
            v = (v << 4) | (uint32_t)h;
        }
        *out = v;
        return true;
    }
    return js_uint(j, out);
}

static bool js_hex64(jsp *j, uint8_t out[32])
{
    char s[65];
    if (!js_string(j, s, sizeof(s)) || strlen(s) != 64) {
        return false;
    }
    for (int i = 0; i < 32; i++) {
        int hi = hexval(s[2 * i]);
        int lo = hexval(s[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static bool js_version(jsp *j, uint32_t out[3])
{
    char s[24];
    if (!js_string(j, s, sizeof(s))) {
        return false;
    }
    unsigned a, b, c;
    char tail;
    if (sscanf(s, "%u.%u.%u%c", &a, &b, &c, &tail) != 3) {
        return false;
    }
    if (a > 999 || b > 999 || c > 999) {
        return false;
    }
    out[0] = a;
    out[1] = b;
    out[2] = c;
    return true;
}

// Object iteration. `first` is caller state. Returns false on syntax error,
// sets *done when the closing brace was consumed.
static bool obj_key(jsp *j, bool *first, char *key, size_t cap, bool *done)
{
    js_ws(j);
    if (j->p < j->end && *j->p == '}') {
        j->p++;
        *done = true;
        return true;
    }
    if (!*first) {
        if (!js_eat(j, ',')) {
            return false;
        }
        // No trailing comma before the closing brace.
        if (js_peek(j, '}')) {
            return false;
        }
    }
    *first = false;
    if (!js_string(j, key, cap)) {
        return false;
    }
    if (!js_eat(j, ':')) {
        return false;
    }
    *done = false;
    return true;
}

static bool obj_begin(jsp *j)
{
    return js_eat(j, '{');
}

static bool arr_begin(jsp *j)
{
    return js_eat(j, '[');
}

// Array of feature names. Empty arrays are allowed. An unknown name is
// unsupported, not malformed: a future manifest may name a feature this
// runtime has never heard of.
static int parse_features(jsp *j, uint32_t *out)
{
    if (!arr_begin(j)) {
        return RT_ERR_MANIFEST;
    }
    uint32_t bits = 0;
    js_ws(j);
    if (js_eat(j, ']')) {
        *out = bits;
        return RT_OK;
    }
    for (;;) {
        char name[24];
        if (!js_string(j, name, sizeof(name))) {
            return RT_ERR_MANIFEST;
        }
        uint32_t bit = rt_feature_from_name(name);
        if (bit == 0) {
            RT_LOGE(TAG, "unknown feature \"%s\"", name);
            return RT_ERR_UNSUPPORTED;
        }
        bits |= bit;
        if (js_eat(j, ']')) {
            break;
        }
        if (!js_eat(j, ',')) {
            return RT_ERR_MANIFEST;
        }
    }
    *out = bits;
    return RT_OK;
}

// Array of exactly two unsigned integers: [min, max].
static bool parse_topk(jsp *j, uint32_t *lo, uint32_t *hi)
{
    if (!arr_begin(j)) {
        return false;
    }
    if (!js_uint(j, lo) || !js_eat(j, ',') || !js_uint(j, hi)) {
        return false;
    }
    return js_eat(j, ']');
}

// ---------------------------------------------------------------------------
// Schema
// ---------------------------------------------------------------------------

static bool id_ok(const char *id)
{
    size_t n = strlen(id);
    if (n == 0 || n > RT_MANIFEST_MAX_ID) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = id[i];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (i == 0 && !alnum) {
            return false;
        }
        if (!alnum && c != '.' && c != '_' && c != '-') {
            return false;
        }
    }
    return true;
}

static bool text_ok(const char *s)
{
    return s[0] != '\0';
}

#define KEY(name) (strcmp(key, name) == 0)

static int parse_container(jsp *j, rt_manifest_t *m)
{
    if (!obj_begin(j)) {
        return RT_ERR_MANIFEST;
    }
    char format[8] = { 0 };
    uint32_t version = 0, bytes = 0;
    bool have_format = false, have_version = false, have_bytes = false;
    bool have_sha = false;
    bool first = true, done = false;
    while (!done) {
        char key[32];
        if (!obj_key(j, &first, key, sizeof(key), &done)) {
            return RT_ERR_MANIFEST;
        }
        if (done) {
            break;
        }
        if (KEY("format")) {
            if (have_format || !js_string(j, format, sizeof(format))) {
                return RT_ERR_MANIFEST;
            }
            have_format = true;
        } else if (KEY("version")) {
            if (have_version || !js_uint(j, &version)) {
                return RT_ERR_MANIFEST;
            }
            have_version = true;
        } else if (KEY("bytes")) {
            if (have_bytes || !js_uint(j, &bytes)) {
                return RT_ERR_MANIFEST;
            }
            have_bytes = true;
        } else if (KEY("sha256")) {
            if (have_sha || !js_hex64(j, m->container_sha256)) {
                return RT_ERR_MANIFEST;
            }
            have_sha = true;
        } else {
            RT_LOGE(TAG, "container: unknown key \"%s\"", key);
            return RT_ERR_MANIFEST;
        }
    }
    if (!have_format || !have_version || !have_bytes) {
        return RT_ERR_MANIFEST;
    }
    if (strcmp(format, "m8") != 0) {
        RT_LOGE(TAG, "container format \"%s\" is not supported", format);
        return RT_ERR_UNSUPPORTED;
    }
    if (version > 1) {
        RT_LOGE(TAG, "container v%u needs a newer runtime", (unsigned)version);
        return RT_ERR_RUNTIME_TOO_OLD;
    }
    m->container_version = version;
    m->container_bytes = bytes;
    m->has_container_sha256 = have_sha;
    return RT_OK;
}

static int parse_config(jsp *j, rt_manifest_t *m)
{
    if (!obj_begin(j)) {
        return RT_ERR_MANIFEST;
    }
    enum {
        C_DIM = 1u << 0, C_HID = 1u << 1, C_LAYERS = 1u << 2,
        C_HEADS = 1u << 3, C_KV = 1u << 4, C_VOCAB = 1u << 5,
        C_SEQ = 1u << 6, C_CTX = 1u << 7, C_W = 1u << 8, C_KVQ = 1u << 9,
        C_ALL = (1u << 10) - 1,
    };
    uint32_t seen = 0;
    uint32_t v[8] = { 0 };
    bool first = true, done = false;
    while (!done) {
        char key[24];
        if (!obj_key(j, &first, key, sizeof(key), &done)) {
            return RT_ERR_MANIFEST;
        }
        if (done) {
            break;
        }
        uint32_t bit = 0;
        char *str = NULL;
        size_t cap = 0;
        int slot = -1;
        if (KEY("dim")) { bit = C_DIM; slot = 0; }
        else if (KEY("hidden")) { bit = C_HID; slot = 1; }
        else if (KEY("layers")) { bit = C_LAYERS; slot = 2; }
        else if (KEY("heads")) { bit = C_HEADS; slot = 3; }
        else if (KEY("kv_heads")) { bit = C_KV; slot = 4; }
        else if (KEY("vocab")) { bit = C_VOCAB; slot = 5; }
        else if (KEY("seq")) { bit = C_SEQ; slot = 6; }
        else if (KEY("ctx")) { bit = C_CTX; slot = 7; }
        else if (KEY("weights")) {
            bit = C_W;
            str = m->weights_quant;
            cap = sizeof(m->weights_quant);
        } else if (KEY("kv")) {
            bit = C_KVQ;
            str = m->kv_quant;
            cap = sizeof(m->kv_quant);
        } else {
            RT_LOGE(TAG, "config: unknown key \"%s\"", key);
            return RT_ERR_MANIFEST;
        }
        if (seen & bit) {
            return RT_ERR_MANIFEST;
        }
        seen |= bit;
        if (slot >= 0) {
            if (!js_uint(j, &v[slot]) || v[slot] == 0 || v[slot] > 0x7FFF) {
                return RT_ERR_MANIFEST;
            }
        } else if (!js_string(j, str, cap)) {
            return RT_ERR_MANIFEST;
        }
    }
    if (seen != C_ALL) {
        return RT_ERR_MANIFEST;
    }
    m->dim = (int)v[0];
    m->hidden = (int)v[1];
    m->layers = (int)v[2];
    m->heads = (int)v[3];
    m->kv_heads = (int)v[4];
    m->vocab = (int)v[5];
    m->seq = (int)v[6];
    m->ctx = (int)v[7];
    if (strcmp(m->weights_quant, "int8") != 0 ||
        strcmp(m->kv_quant, "int8") != 0) {
        RT_LOGE(TAG, "quantisation %s/%s is not supported",
                m->weights_quant, m->kv_quant);
        return RT_ERR_UNSUPPORTED;
    }
    if (m->ctx > m->seq || m->heads % m->kv_heads != 0 ||
        m->dim % m->heads != 0) {
        RT_LOGE(TAG, "config is not internally consistent");
        return RT_ERR_MANIFEST;
    }
    return RT_OK;
}

static int parse_tokenizer(jsp *j, rt_manifest_t *m)
{
    if (!obj_begin(j)) {
        return RT_ERR_MANIFEST;
    }
    char source[16] = { 0 };
    bool have_source = false, have_crc = false;
    bool first = true, done = false;
    while (!done) {
        char key[24];
        if (!obj_key(j, &first, key, sizeof(key), &done)) {
            return RT_ERR_MANIFEST;
        }
        if (done) {
            break;
        }
        if (KEY("source")) {
            if (have_source || !js_string(j, source, sizeof(source))) {
                return RT_ERR_MANIFEST;
            }
            have_source = true;
        } else if (KEY("crc32")) {
            if (have_crc || !js_crc32(j, &m->tokenizer_crc)) {
                return RT_ERR_MANIFEST;
            }
            have_crc = true;
        } else {
            RT_LOGE(TAG, "tokenizer: unknown key \"%s\"", key);
            return RT_ERR_MANIFEST;
        }
    }
    if (!have_source || strcmp(source, "embedded") != 0) {
        RT_LOGE(TAG, "tokenizer source is not \"embedded\"");
        return RT_ERR_UNSUPPORTED;
    }
    m->has_tokenizer_crc = have_crc;
    return RT_OK;
}

static int parse_memory(jsp *j, rt_manifest_t *m)
{
    if (!obj_begin(j)) {
        return RT_ERR_MANIFEST;
    }
    uint32_t seen = 0;
    bool first = true, done = false;
    enum {
        M_W = 1u << 0, M_KV = 1u << 1, M_INT = 1u << 2, M_PS = 1u << 3,
    };
    while (!done) {
        char key[32];
        if (!obj_key(j, &first, key, sizeof(key), &done)) {
            return RT_ERR_MANIFEST;
        }
        if (done) {
            break;
        }
        uint32_t *dst = NULL;
        uint32_t bit = 0;
        if (KEY("weights_bytes")) { dst = &m->mem_weights_bytes; bit = M_W; }
        else if (KEY("kv_bytes")) { dst = &m->mem_kv_bytes; bit = M_KV; }
        else if (KEY("measured_internal_bytes")) {
            dst = &m->mem_internal_bytes;
            bit = M_INT;
        } else if (KEY("measured_psram_bytes")) {
            dst = &m->mem_psram_bytes;
            bit = M_PS;
        } else {
            RT_LOGE(TAG, "memory: unknown key \"%s\"", key);
            return RT_ERR_MANIFEST;
        }
        if (seen & bit) {
            return RT_ERR_MANIFEST;
        }
        seen |= bit;
        if (!js_uint(j, dst)) {
            return RT_ERR_MANIFEST;
        }
    }
    if (!(seen & M_W) || !(seen & M_KV)) {
        return RT_ERR_MANIFEST;
    }
    return RT_OK;
}

static int parse_moe(jsp *j, rt_manifest_t *m)
{
    if (!obj_begin(j)) {
        return RT_ERR_MANIFEST;
    }
    char format[8] = { 0 };
    uint32_t seen = 0;
    bool first = true, done = false;
    enum {
        E_FORMAT = 1u << 0, E_VERSION = 1u << 1, E_FILE = 1u << 2,
        E_BYTES = 1u << 3, E_EXPERTS = 1u << 4, E_TOPK = 1u << 5,
        E_SHA = 1u << 6,
        E_REQ = (1u << 6) - 1,
    };
    uint32_t version = 0;
    while (!done) {
        char key[24];
        if (!obj_key(j, &first, key, sizeof(key), &done)) {
            return RT_ERR_MANIFEST;
        }
        if (done) {
            break;
        }
        uint32_t bit = 0;
        if (KEY("format")) {
            bit = E_FORMAT;
            if (seen & bit || !js_string(j, format, sizeof(format))) {
                return RT_ERR_MANIFEST;
            }
        } else if (KEY("version")) {
            bit = E_VERSION;
            if (seen & bit || !js_uint(j, &version)) {
                return RT_ERR_MANIFEST;
            }
        } else if (KEY("file")) {
            bit = E_FILE;
            if (seen & bit || !js_string(j, m->moe_file, sizeof(m->moe_file))) {
                return RT_ERR_MANIFEST;
            }
        } else if (KEY("bytes")) {
            bit = E_BYTES;
            if (seen & bit || !js_uint(j, &m->moe_bytes)) {
                return RT_ERR_MANIFEST;
            }
        } else if (KEY("experts")) {
            bit = E_EXPERTS;
            if (seen & bit || !js_uint(j, &m->moe_experts)) {
                return RT_ERR_MANIFEST;
            }
        } else if (KEY("top_k")) {
            bit = E_TOPK;
            if (seen & bit ||
                !parse_topk(j, &m->moe_top_k_min, &m->moe_top_k_max)) {
                return RT_ERR_MANIFEST;
            }
        } else if (KEY("sha256")) {
            bit = E_SHA;
            if (seen & bit || !js_hex64(j, m->moe_sha256)) {
                return RT_ERR_MANIFEST;
            }
            m->has_moe_sha256 = true;
        } else {
            RT_LOGE(TAG, "moe: unknown key \"%s\"", key);
            return RT_ERR_MANIFEST;
        }
        seen |= bit;
    }
    if ((seen & E_REQ) != E_REQ) {
        return RT_ERR_MANIFEST;
    }
    if (strcmp(format, "moe1") != 0) {
        RT_LOGE(TAG, "moe format \"%s\" is not supported", format);
        return RT_ERR_UNSUPPORTED;
    }
    if (version < 1 || version > 3) {
        return RT_ERR_RUNTIME_TOO_OLD;
    }
    if (m->moe_experts == 0 || m->moe_experts > 64 ||
        m->moe_top_k_min == 0 || m->moe_top_k_max < m->moe_top_k_min ||
        m->moe_top_k_max > m->moe_experts) {
        return RT_ERR_MANIFEST;
    }
    if (m->moe_file[0] == '/' || strstr(m->moe_file, "..") != NULL) {
        RT_LOGE(TAG, "moe file must be relative and inside the model directory");
        return RT_ERR_MANIFEST;
    }
    m->has_moe = true;
    return RT_OK;
}

static int parse_integrity(jsp *j, rt_manifest_t *m)
{
    (void)m;
    if (!obj_begin(j)) {
        return RT_ERR_MANIFEST;
    }
    char algorithm[16] = { 0 };
    char signature[16] = { 0 };
    bool have_alg = false;
    bool first = true, done = false;
    while (!done) {
        char key[24];
        if (!obj_key(j, &first, key, sizeof(key), &done)) {
            return RT_ERR_MANIFEST;
        }
        if (done) {
            break;
        }
        if (KEY("algorithm")) {
            if (have_alg || !js_string(j, algorithm, sizeof(algorithm))) {
                return RT_ERR_MANIFEST;
            }
            have_alg = true;
        } else if (KEY("signature")) {
            if (!js_string(j, signature, sizeof(signature))) {
                return RT_ERR_MANIFEST;
            }
        } else {
            RT_LOGE(TAG, "integrity: unknown key \"%s\"", key);
            return RT_ERR_MANIFEST;
        }
    }
    if (!have_alg || strcmp(algorithm, "sha256") != 0) {
        RT_LOGE(TAG, "integrity algorithm is not \"sha256\"");
        return RT_ERR_UNSUPPORTED;
    }
    // Integrity and authenticity are separate capabilities. Only "none" is
    // implemented; a declared signature scheme is refused rather than ignored.
    if (signature[0] != '\0' && strcmp(signature, "none") != 0) {
        RT_LOGE(TAG, "signature \"%s\" is not implemented", signature);
        return RT_ERR_UNSUPPORTED;
    }
    return RT_OK;
}

static int parse_licenses(jsp *j, rt_manifest_t *m)
{
    if (!obj_begin(j)) {
        return RT_ERR_MANIFEST;
    }
    uint32_t seen = 0;
    bool first = true, done = false;
    enum {
        L_RT = 1u << 0, L_W = 1u << 1, L_TOK = 1u << 2,
        L_ALL = (1u << 3) - 1,
    };
    while (!done) {
        char key[24];
        if (!obj_key(j, &first, key, sizeof(key), &done)) {
            return RT_ERR_MANIFEST;
        }
        if (done) {
            break;
        }
        char *dst = NULL;
        uint32_t bit = 0;
        if (KEY("runtime")) { dst = m->license_runtime; bit = L_RT; }
        else if (KEY("weights")) { dst = m->license_weights; bit = L_W; }
        else if (KEY("tokenizer")) { dst = m->license_tokenizer; bit = L_TOK; }
        else {
            RT_LOGE(TAG, "licenses: unknown key \"%s\"", key);
            return RT_ERR_MANIFEST;
        }
        if (seen & bit ||
            !js_string(j, dst, RT_MANIFEST_MAX_LICENSE + 1)) {
            return RT_ERR_MANIFEST;
        }
        seen |= bit;
    }
    if (seen != L_ALL) {
        return RT_ERR_MANIFEST;
    }
    if (!text_ok(m->license_runtime) || !text_ok(m->license_weights) ||
        !text_ok(m->license_tokenizer)) {
        return RT_ERR_MANIFEST;
    }
    return RT_OK;
}

int rt_manifest_parse(const char *text, size_t bytes, rt_manifest_t *out)
{
    if (!text || !out) {
        return RT_ERR_ARG;
    }
    memset(out, 0, sizeof(*out));

    jsp j = { text, text + bytes };
    if (!obj_begin(&j)) {
        RT_LOGE(TAG, "manifest is not a JSON object");
        return RT_ERR_MANIFEST;
    }

    uint32_t seen = 0;
    bool first = true, done = false;
    enum {
        T_SCHEMA = 1u << 0, T_ID = 1u << 1, T_NAME = 1u << 2,
        T_RUNTIME = 1u << 3, T_CONTAINER = 1u << 4, T_CONFIG = 1u << 5,
        T_TOK = 1u << 6, T_MEM = 1u << 7, T_MOE = 1u << 8,
        T_FEAT = 1u << 9, T_INT = 1u << 10, T_LIC = 1u << 11,
        T_REQ = T_SCHEMA | T_ID | T_CONTAINER | T_CONFIG | T_TOK | T_MEM |
                T_INT | T_LIC,
    };

    while (!done) {
        char key[32];
        if (!obj_key(&j, &first, key, sizeof(key), &done)) {
            RT_LOGE(TAG, "manifest syntax error near offset %u",
                    (unsigned)(j.p - text));
            return RT_ERR_MANIFEST;
        }
        if (done) {
            break;
        }

        uint32_t bit = 0;
        int rc = RT_OK;
        if (KEY("manifest_version")) {
            bit = T_SCHEMA;
            if (seen & bit || !js_uint(&j, &out->schema)) {
                return RT_ERR_MANIFEST;
            }
        } else if (KEY("id")) {
            bit = T_ID;
            if (seen & bit || !js_string(&j, out->id, sizeof(out->id))) {
                return RT_ERR_MANIFEST;
            }
        } else if (KEY("name")) {
            bit = T_NAME;
            if (seen & bit || !js_string(&j, out->name, sizeof(out->name))) {
                return RT_ERR_MANIFEST;
            }
        } else if (KEY("runtime_min")) {
            bit = T_RUNTIME;
            if (seen & bit || !js_version(&j, out->runtime_min)) {
                return RT_ERR_MANIFEST;
            }
            out->has_runtime_min = true;
        } else if (KEY("container")) {
            bit = T_CONTAINER;
            if (seen & bit || (rc = parse_container(&j, out)) != RT_OK) {
                return rc ? rc : RT_ERR_MANIFEST;
            }
        } else if (KEY("config")) {
            bit = T_CONFIG;
            if (seen & bit || (rc = parse_config(&j, out)) != RT_OK) {
                return rc ? rc : RT_ERR_MANIFEST;
            }
        } else if (KEY("tokenizer")) {
            bit = T_TOK;
            if (seen & bit || (rc = parse_tokenizer(&j, out)) != RT_OK) {
                return rc ? rc : RT_ERR_MANIFEST;
            }
        } else if (KEY("memory")) {
            bit = T_MEM;
            if (seen & bit || (rc = parse_memory(&j, out)) != RT_OK) {
                return rc ? rc : RT_ERR_MANIFEST;
            }
        } else if (KEY("moe")) {
            bit = T_MOE;
            if (seen & bit || (rc = parse_moe(&j, out)) != RT_OK) {
                return rc ? rc : RT_ERR_MANIFEST;
            }
        } else if (KEY("features")) {
            bit = T_FEAT;
            if (seen & bit ||
                (rc = parse_features(&j, &out->features)) != RT_OK) {
                return rc ? rc : RT_ERR_MANIFEST;
            }
        } else if (KEY("integrity")) {
            bit = T_INT;
            if (seen & bit || (rc = parse_integrity(&j, out)) != RT_OK) {
                return rc ? rc : RT_ERR_MANIFEST;
            }
        } else if (KEY("licenses")) {
            bit = T_LIC;
            if (seen & bit || (rc = parse_licenses(&j, out)) != RT_OK) {
                return rc ? rc : RT_ERR_MANIFEST;
            }
        } else {
            RT_LOGE(TAG, "unknown top-level key \"%s\"", key);
            return RT_ERR_MANIFEST;
        }
        if (seen & bit) {
            RT_LOGE(TAG, "duplicate key \"%s\"", key);
            return RT_ERR_MANIFEST;
        }
        seen |= bit;
    }

    if ((seen & T_REQ) != T_REQ) {
        RT_LOGE(TAG, "manifest is missing required sections");
        return RT_ERR_MANIFEST;
    }
    js_ws(&j);
    if (j.p != j.end) {
        RT_LOGE(TAG, "trailing data after the manifest object");
        return RT_ERR_MANIFEST;
    }
    if (out->schema != RT_MANIFEST_SCHEMA) {
        RT_LOGE(TAG, "manifest schema %u, runtime supports %u",
                (unsigned)out->schema, (unsigned)RT_MANIFEST_SCHEMA);
        return out->schema > RT_MANIFEST_SCHEMA ? RT_ERR_RUNTIME_TOO_OLD
                                                : RT_ERR_MANIFEST;
    }
    if (!id_ok(out->id)) {
        RT_LOGE(TAG, "id \"%s\" is not [a-z0-9._-] with an alphanumeric start",
                out->id);
        return RT_ERR_MANIFEST;
    }
    if (out->name[0] == '\0') {
        snprintf(out->name, sizeof(out->name), "%s", out->id);
    }
    if (out->features & ~RT_FEATURES_SUPPORTED) {
        RT_LOGE(TAG, "manifest requires features this runtime lacks (0x%x)",
                (unsigned)(out->features & ~RT_FEATURES_SUPPORTED));
        return RT_ERR_UNSUPPORTED;
    }
    if (out->has_runtime_min &&
        rt_version_check((int)out->runtime_min[0], (int)out->runtime_min[1],
                         (int)out->runtime_min[2]) < 0) {
        RT_LOGE(TAG, "manifest needs runtime %u.%u.%u, this is %s",
                (unsigned)out->runtime_min[0],
                (unsigned)out->runtime_min[1],
                (unsigned)out->runtime_min[2], RT_VERSION_STRING);
        return RT_ERR_RUNTIME_TOO_OLD;
    }
    return RT_OK;
}

// ---------------------------------------------------------------------------
// File helpers
// ---------------------------------------------------------------------------

static int read_file(const char *path, size_t max, uint8_t **out, size_t *len)
{
    *out = NULL;
    *len = 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return RT_ERR_NO_MODEL;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0 || sb.st_size <= 0 ||
        (uint64_t)sb.st_size > max) {
        close(fd);
        return RT_ERR_MANIFEST;
    }
    size_t n = (size_t)sb.st_size;
    uint8_t *buf = rt_alloc(n + 1, RT_MEM_SPIRAM | RT_MEM_8BIT);
    if (!buf) {
        close(fd);
        return RT_ERR_NO_MEMORY;
    }
    size_t off = 0;
    while (off < n) {
        ssize_t got = read(fd, buf + off, n - off);
        if (got <= 0) {
            rt_free(buf);
            close(fd);
            return RT_ERR_MANIFEST;
        }
        off += (size_t)got;
    }
    close(fd);
    buf[n] = '\0';
    *out = buf;
    *len = n;
    return RT_OK;
}

int rt_manifest_load(const char *path, rt_manifest_t *out)
{
    if (!path || !out) {
        return RT_ERR_ARG;
    }
    uint8_t *buf = NULL;
    size_t n = 0;
    int rc = read_file(path, RT_MANIFEST_MAX_BYTES, &buf, &n);
    if (rc != RT_OK) {
        RT_LOGE(TAG, "%s: cannot read manifest", path);
        return rc;
    }
    rc = rt_manifest_parse((const char *)buf, n, out);
    rt_free(buf);
    return rc;
}

int rt_manifest_path_for(const char *model_path, char *out, size_t cap)
{
    if (!model_path || !out) {
        return RT_ERR_ARG;
    }
    size_t n = strlen(model_path);
    const char *suffix = ".m8";
    size_t keep = n;
    if (n >= 3 && strcmp(model_path + n - 3, suffix) == 0) {
        keep = n - 3;
    }
    int w = snprintf(out, cap, "%.*s.manifest.json", (int)keep, model_path);
    if (w < 0 || (size_t)w >= cap) {
        return RT_ERR_ARG;
    }
    return RT_OK;
}

// ---------------------------------------------------------------------------
// Cross-checks
// ---------------------------------------------------------------------------

static int map_model_error(int rc, const char *path)
{
    switch (rc) {
    case MODEL_OK:             return RT_OK;
    case MODEL_ERR_NOMEM:      return RT_ERR_NO_MEMORY;
    case MODEL_ERR_VERSION:    return RT_ERR_RUNTIME_TOO_OLD;
    case MODEL_ERR_IO:
        return access(path, R_OK) == 0 ? RT_ERR_CORRUPT : RT_ERR_NO_MODEL;
    default:                   return RT_ERR_CORRUPT;
    }
}

static int hash_file(const char *path, uint8_t out[32])
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return RT_ERR_NO_MODEL;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0 || sb.st_size <= 0) {
        close(fd);
        return RT_ERR_CORRUPT;
    }
    size_t n = (size_t)sb.st_size;
    uint8_t *buf = rt_alloc(n, RT_MEM_SPIRAM | RT_MEM_8BIT);
    if (!buf) {
        close(fd);
        return RT_ERR_NO_MEMORY;
    }
    size_t off = 0;
    while (off < n) {
        ssize_t got = read(fd, buf + off, n - off);
        if (got <= 0) {
            rt_free(buf);
            close(fd);
            return RT_ERR_CORRUPT;
        }
        off += (size_t)got;
    }
    close(fd);
    int rc = rt_sha256(buf, n, out) == 0 ? RT_OK : RT_ERR_CORRUPT;
    rt_free(buf);
    return rc;
}

static void log_info(bool verbose, const char *fmt, ...)
{
    if (!verbose) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    char line[160];
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    RT_LOGI(TAG, "%s", line);
}

// Structural check of the sidecar header. The full MOE1 validation still
// happens in moe_stage_file() at bind time; this only answers whether the
// declared sidecar is the file the manifest describes.
static int check_moe_header(const char *path, rt_manifest_t *m,
                            bool verbose)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        RT_LOGE(TAG, "sidecar %s is missing", path);
        return RT_ERR_NO_MODEL;
    }
    uint8_t h[96];
    size_t got = 0;
    while (got < sizeof(h)) {
        ssize_t n = read(fd, h + got, sizeof(h) - got);
        if (n <= 0) {
            close(fd);
            return RT_ERR_CORRUPT;
        }
        got += (size_t)n;
    }
    struct stat sb;
    bool stat_ok = fstat(fd, &sb) == 0;
    close(fd);

    if (memcmp(h, "MOE1", 4) != 0) {
        RT_LOGE(TAG, "sidecar %s has bad magic", path);
        return RT_ERR_CORRUPT;
    }
    uint16_t version = le16(h + 4);
    if (version < 1 || version > 3) {
        return RT_ERR_RUNTIME_TOO_OLD;
    }
    uint16_t header_bytes = le16(h + 6);
    uint32_t file_bytes = le32(h + 8);
    uint32_t router_off = le32(h + 72);
    uint32_t router_bytes = le32(h + 76);
    uint32_t expert_bytes = le32(h + 80);
    uint32_t expert_off = le32(h + 84);
    uint16_t dim = le16(h + 56);
    uint16_t layers = le16(h + 60);
    uint16_t experts = le16(h + 62);
    if (!stat_ok || file_bytes != (uint32_t)sb.st_size ||
        file_bytes != m->moe_bytes) {
        RT_LOGE(TAG, "sidecar size %u, manifest says %u",
                (unsigned)file_bytes, (unsigned)m->moe_bytes);
        return RT_ERR_CORRUPT;
    }
    if (dim != (uint16_t)m->dim || layers != (uint16_t)m->layers ||
        experts != (uint16_t)m->moe_experts) {
        RT_LOGE(TAG, "sidecar config does not match the manifest");
        return RT_ERR_MANIFEST;
    }
    if (header_bytes != 4096 || file_bytes < header_bytes ||
        expert_bytes == 0) {
        RT_LOGE(TAG, "sidecar header geometry is invalid");
        return RT_ERR_CORRUPT;
    }
    uint32_t payload_bytes = file_bytes - header_bytes;
    if ((uint64_t)router_off + router_bytes > payload_bytes ||
        (uint64_t)expert_off + (uint64_t)experts * expert_bytes >
            payload_bytes) {
        RT_LOGE(TAG, "sidecar router or expert table is outside the payload");
        return RT_ERR_CORRUPT;
    }
    m->moe_header_bytes = header_bytes;
    m->moe_router_bytes = router_bytes;
    m->moe_expert_bytes = expert_bytes;
    log_info(verbose, "sidecar ok: %u B, %u experts, %u B each",
             (unsigned)file_bytes, (unsigned)experts,
             (unsigned)expert_bytes);
    return RT_OK;
}

static int cross_check(rt_model_info_t *info, const model_info_t *probe,
                       unsigned flags)
{
    rt_manifest_t *m = &info->manifest;
    bool verbose = (flags & RT_INSPECT_VERBOSE) != 0;

    if (m->container_bytes != probe->file_bytes) {
        RT_LOGE(TAG, "container is %u B, manifest says %u",
                (unsigned)probe->file_bytes, (unsigned)m->container_bytes);
        return RT_ERR_CORRUPT;
    }
    if (m->dim != probe->dim || m->hidden != probe->hidden ||
        m->layers != probe->layers || m->heads != probe->heads ||
        m->kv_heads != probe->kv_heads || m->vocab != probe->vocab ||
        m->seq != probe->seq || m->ctx != probe->ctx) {
        RT_LOGE(TAG, "config does not match the container header");
        return RT_ERR_MANIFEST;
    }
    if (m->has_tokenizer_crc && m->tokenizer_crc != probe->tok_crc) {
        RT_LOGE(TAG, "tokenizer crc 0x%08x, manifest says 0x%08x",
                (unsigned)probe->tok_crc, (unsigned)m->tokenizer_crc);
        return RT_ERR_CORRUPT;
    }
    // The KV figure is derivable from the config, so a mismatch is a manifest
    // bug. The weights figure is advisory until the v0.4.0 planner exists; it
    // only has to be plausible (no larger than the container itself).
    int kv_dim = m->dim * m->kv_heads / m->heads;
    uint64_t kv = 2ull * (uint64_t)m->layers * (uint64_t)m->ctx *
                  (uint64_t)kv_dim;
    kv += 2ull * (uint64_t)m->layers * (uint64_t)m->ctx *
          (uint64_t)m->kv_heads * sizeof(float);
    if ((uint64_t)m->mem_kv_bytes != kv) {
        RT_LOGE(TAG, "kv_bytes %u, config implies %u",
                (unsigned)m->mem_kv_bytes, (unsigned)kv);
        return RT_ERR_MANIFEST;
    }
    if (m->mem_weights_bytes > m->container_bytes) {
        RT_LOGE(TAG, "weights_bytes exceeds the container size");
        return RT_ERR_MANIFEST;
    }

    if (m->has_moe) {
        int rc = check_moe_header(info->moe_path, m, verbose);
        if (rc != RT_OK) {
            return rc;
        }
        if (!(m->features & RT_FEAT_MOE)) {
            RT_LOGE(TAG, "manifest declares a sidecar but not the moe feature");
            return RT_ERR_MANIFEST;
        }
        if (m->moe_top_k_min <= 1 && !(m->features & RT_FEAT_TOP1)) {
            RT_LOGE(TAG, "sidecar allows top-1 but the top1 feature is missing");
            return RT_ERR_MANIFEST;
        }
        if (m->moe_top_k_max >= 2 && !(m->features & RT_FEAT_TOP2)) {
            RT_LOGE(TAG, "sidecar allows top-2 but the top2 feature is missing");
            return RT_ERR_MANIFEST;
        }
    }
    if ((flags & RT_INSPECT_HASH) != 0) {
        if (!m->has_container_sha256) {
            RT_LOGE(TAG, "hash requested but the manifest has no container sha256");
            return RT_ERR_INTEGRITY;
        }
        uint8_t digest[32];
        int rc = hash_file(info->model_path, digest);
        if (rc != RT_OK) {
            return rc;
        }
        if (memcmp(digest, m->container_sha256, sizeof(digest)) != 0) {
            RT_LOGE(TAG, "container sha256 mismatch");
            return RT_ERR_INTEGRITY;
        }
        if (m->has_moe) {
            if (!m->has_moe_sha256) {
                RT_LOGE(TAG, "hash requested but the manifest has no moe sha256");
                return RT_ERR_INTEGRITY;
            }
            rc = hash_file(info->moe_path, digest);
            if (rc != RT_OK) {
                return rc;
            }
            if (memcmp(digest, m->moe_sha256, sizeof(digest)) != 0) {
                RT_LOGE(TAG, "sidecar sha256 mismatch");
                return RT_ERR_INTEGRITY;
            }
        }
    }
    log_info(verbose, "manifest ok: id=%s name=\"%s\"", m->id, m->name);
    return RT_OK;
}

// ---------------------------------------------------------------------------
// Inspect
// ---------------------------------------------------------------------------

int rt_model_inspect(const char *model_path, unsigned flags,
                     rt_model_info_t *out)
{
    if (!model_path || !out) {
        return RT_ERR_ARG;
    }
    memset(out, 0, sizeof(*out));
    snprintf(out->model_path, sizeof(out->model_path), "%s", model_path);

    model_info_t probe;
    int rc = model_probe_file(model_path, &probe);
    if (rc != MODEL_OK) {
        return map_model_error(rc, model_path);
    }
    out->probed_bytes = probe.file_bytes;
    out->probed_tokenizer_crc = probe.tok_crc;
    out->probed_tok_bytes = probe.tok_bytes;
    out->probed_q_bytes = probe.q_bytes;
    out->probed_scale_bytes = probe.scale_bytes;
    out->probed_norm_bytes = probe.norm_bytes;
    out->probed_max_token_length = probe.max_token_length;
    out->shape.dim = probe.dim;
    out->shape.hidden = probe.hidden;
    out->shape.layers = probe.layers;
    out->shape.heads = probe.heads;
    out->shape.kv_heads = probe.kv_heads;
    out->shape.vocab = probe.vocab;
    out->shape.seq = probe.seq;
    out->shape.ctx = probe.ctx;

    // Shape envelope, from the header alone. A legacy model is still checked:
    // the envelope is about this build, not about the manifest.
    out->shape_supported =
        rt_shape_check(probe.dim, probe.hidden, probe.layers, probe.heads,
                       probe.kv_heads, probe.vocab, probe.seq, probe.ctx,
                       out->shape_reason, sizeof(out->shape_reason)) == RT_OK;

    rc = rt_manifest_path_for(model_path, out->manifest_path,
                              sizeof(out->manifest_path));
    if (rc != RT_OK) {
        return rc;
    }

    struct stat sb;
    if (stat(out->manifest_path, &sb) != 0) {
        // Legacy model: valid, loadable, not described by a manifest.
        log_info((flags & RT_INSPECT_VERBOSE) != 0,
                 "no manifest at %s", out->manifest_path);
        return RT_OK;
    }

    rc = rt_manifest_load(out->manifest_path, &out->manifest);
    if (rc != RT_OK) {
        return rc;
    }
    out->manifest_present = true;

    if (out->manifest.has_moe) {
        const char *slash = strrchr(out->manifest_path, '/');
        size_t dir = slash ? (size_t)(slash - out->manifest_path) + 1 : 0;
        int w = snprintf(out->moe_path, sizeof(out->moe_path), "%.*s%s",
                         (int)dir, out->manifest_path, out->manifest.moe_file);
        if (w < 0 || (size_t)w >= sizeof(out->moe_path)) {
            return RT_ERR_MANIFEST;
        }
    }

    rc = cross_check(out, &probe, flags);
    if (rc != RT_OK) {
        return rc;
    }
    out->hash_checked = (flags & RT_INSPECT_HASH) != 0;
    return RT_OK;
}

int rt_model_inspect_manifest(const char *manifest_path, unsigned flags,
                              rt_model_info_t *out)
{
    if (!manifest_path || !out) {
        return RT_ERR_ARG;
    }
    memset(out, 0, sizeof(*out));
    snprintf(out->manifest_path, sizeof(out->manifest_path), "%s",
             manifest_path);
    int rc = rt_manifest_load(manifest_path, &out->manifest);
    if (rc != RT_OK) {
        return rc;
    }
    out->manifest_present = true;

    // Derive the container path: strip ".manifest.json", add ".m8". Copy it
    // out of `out` first: rt_model_inspect() zeroes the struct on entry.
    size_t n = strlen(manifest_path);
    const char *suffix = ".manifest.json";
    size_t sl = strlen(suffix);
    if (n < sl || strcmp(manifest_path + n - sl, suffix) != 0) {
        RT_LOGE(TAG, "%s does not end in %s", manifest_path, suffix);
        return RT_ERR_MANIFEST;
    }
    char model_path[RT_MANIFEST_MAX_PATH + 1];
    int w = snprintf(model_path, sizeof(model_path), "%.*s.m8",
                     (int)(n - sl), manifest_path);
    if (w < 0 || (size_t)w >= sizeof(model_path)) {
        return RT_ERR_ARG;
    }
    return rt_model_inspect(model_path, flags, out);
}

// ---------------------------------------------------------------------------
// Discovery
// ---------------------------------------------------------------------------

int rt_model_find(const char *dir, const char *id, rt_model_info_t *out)
{
    if (!dir || !id || !out) {
        return RT_ERR_ARG;
    }
    DIR *d = opendir(dir);
    if (!d) {
        return RT_ERR_NO_MODEL;
    }
    // One pass with constant stack. This used to collect up to 32 names of 97
    // bytes each, about 3 KB, and the default Arduino loop stack is 8 KB, so
    // the first on-device call overflowed it. Keep only the lexicographically
    // first matching manifest, which is the same choice the sorted scan made.
    char best[RT_MANIFEST_MAX_PATH + 1];
    best[0] = '\0';
    struct dirent *e;
    const char *suffix = ".manifest.json";
    size_t sl = strlen(suffix);
    while ((e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        if (n <= sl || strcmp(e->d_name + n - sl, suffix) != 0) {
            continue;
        }
        char path[RT_MANIFEST_MAX_PATH + 1];
        int w = snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (w < 0 || (size_t)w >= sizeof(path)) {
            continue;
        }
        rt_manifest_t m;
        if (rt_manifest_load(path, &m) != RT_OK) {
            continue;
        }
        if (strcmp(m.id, id) != 0) {
            continue;
        }
        if (best[0] == '\0' || strcmp(path, best) < 0) {
            snprintf(best, sizeof(best), "%s", path);
        }
    }
    closedir(d);
    if (best[0] == '\0') {
        return RT_ERR_NOTFOUND;
    }
    return rt_model_inspect_manifest(best, RT_INSPECT_DEFAULT, out);
}

// ---------------------------------------------------------------------------
// Errors and feature names
// ---------------------------------------------------------------------------

const char *rt_manifest_strerror(int rc)
{
    switch (rc) {
    case RT_OK:                 return "ok";
    case RT_ERR_ARG:            return "bad argument";
    case RT_ERR_NOT_READY:      return "not ready";
    case RT_ERR_UNSUPPORTED:    return "unsupported feature or format";
    case RT_ERR_NO_PSRAM:       return "no PSRAM";
    case RT_ERR_NO_MODEL:       return "no model";
    case RT_ERR_NO_MEMORY:      return "out of memory";
    case RT_ERR_CORRUPT:        return "corrupt model";
    case RT_ERR_RUNTIME_TOO_OLD:return "needs a newer runtime";
    case RT_ERR_MANIFEST:       return "bad manifest";
    case RT_ERR_INTEGRITY:      return "integrity check failed";
    case RT_ERR_NOTFOUND:       return "no such model id";
    default:                    return "?";
    }
}

uint32_t rt_feature_from_name(const char *name)
{
    if (!name) {
        return 0;
    }
    if (strcmp(name, "moe") == 0) return RT_FEAT_MOE;
    if (strcmp(name, "top1") == 0) return RT_FEAT_TOP1;
    if (strcmp(name, "top2") == 0) return RT_FEAT_TOP2;
    if (strcmp(name, "streaming") == 0) return RT_FEAT_STREAMING;
    if (strcmp(name, "prefix_kv") == 0) return RT_FEAT_PREFIX_KV;
    return 0;
}

const char *rt_feature_name(uint32_t bit)
{
    switch (bit) {
    case RT_FEAT_MOE:       return "moe";
    case RT_FEAT_TOP1:      return "top1";
    case RT_FEAT_TOP2:      return "top2";
    case RT_FEAT_STREAMING: return "streaming";
    case RT_FEAT_PREFIX_KV: return "prefix_kv";
    default:                return "?";
    }
}
