// SPDX-License-Identifier: GPL-3.0-only
// Deterministic untrusted-input regression.
//
// The fuzz targets explore; this suite pins the cases that matter. It is
// built with AddressSanitizer and UndefinedBehaviorSanitizer by
// check_untrusted.sh, so a memory error or signed overflow aborts the run.
//
// Two real defects came out of fuzzing and are pinned here:
//   - a vocabulary smaller than 259 let tok_encode() index past vocab[];
//   - an attacker-controlled max_token_length became a huge allocation.
// It also pins the geometry overflow (dim * kv_heads) that UBSan found.
//
// Usage: untrusted_probe <valid.m8>

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "core/model_lib.h"
#include "core/tokenizer.h"
#include "platform/rt_platform.h"
#include "rt_manifest.h"

static int checks;
static int fails;

static void check(const char *name, int ok)
{
    checks++;
    if (ok) {
        printf("PASS  %s\n", name);
    } else {
        fails++;
        printf("FAIL  %s\n", name);
    }
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

// Build a small valid tokenizer image: three specials, the 256 byte fallbacks
// and deterministic multi-byte entries for the rest of the vocabulary.
static uint8_t *build_tokenizer(int vocab, size_t *out_n)
{
    size_t cap = 4 + (size_t)vocab * 24;
    uint8_t *b = malloc(cap);
    if (!b) {
        return NULL;
    }
    int maxlen = 8;
    memcpy(b, &maxlen, 4);
    size_t off = 4;
    const char *special[3] = { "<unk>", "<s>", "</s>" };
    for (int i = 0; i < vocab; i++) {
        char tmp[16];
        const char *s;
        float score;
        if (i < 3) {
            s = special[i];
            score = 10.0f - (float)i;
        } else if (i < 259) {
            tmp[0] = (char)(unsigned char)(i - 3);
            tmp[1] = '\0';
            s = tmp;
            score = 100.0f;
        } else {
            unsigned x = (unsigned)i * 2654435761u;
            snprintf(tmp, sizeof(tmp), "%c%c%c%c",
                     'a' + (x & 15), 'a' + ((x >> 4) & 15),
                     'a' + ((x >> 8) & 15), 'a' + ((x >> 12) & 15));
            s = tmp;
            score = -(float)i * 0.001f;
        }
        int len = (int)strlen(s);
        if (off + 8 + (size_t)len > cap) {
            free(b);
            return NULL;
        }
        uint32_t bits;
        memcpy(&bits, &score, 4);
        wr32(b + off, bits);
        off += 4;
        wr32(b + off, (uint32_t)len);
        off += 4;
        memcpy(b + off, s, (size_t)len);
        off += (size_t)len;
    }
    *out_n = off;
    return b;
}

// Recompute the header CRC and payload SHA so the parser reaches the field
// validation instead of stopping at the checksum.
static void repair(uint8_t *b, size_t n)
{
    wr16(b + 6, M8_HEADER_BYTES);
    wr32(b + 8, (uint32_t)n);
    wr32(b + 12, (uint32_t)(n - M8_HEADER_BYTES));
    wr32(b + 16, rd32(b + 16) | 1u);
    wr32(b + 20, 0);
    uint8_t sha[32];
    if (rt_sha256(b + M8_HEADER_BYTES, n - M8_HEADER_BYTES, sha) == 0) {
        memcpy(b + 24, sha, 32);
    }
    wr32(b + 20, rt_crc32(0, b, M8_HEADER_BYTES));
}

static int load_blob(const uint8_t *b, size_t n)
{
    int fd = memfd_create("untrusted-probe", 0);
    if (fd < 0) {
        return -999;
    }
    if (write(fd, b, n) != (ssize_t)n) {
        close(fd);
        return -999;
    }
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    model_stage_t st;
    int rc = model_stage_file(path, &st);
    if (rc == MODEL_OK) {
        model_stage_free(&st);
    }
    close(fd);
    return rc;
}

struct mutation {
    const char *name;
    uint32_t off;
    int width;       // 1, 2 or 4 bytes
    uint32_t value;
    int do_repair;   // repair checksums after the patch
};

static void run_mutations(const uint8_t *base, size_t n)
{
    static const struct mutation muts[] = {
        // Checksum barriers: no repair, the parser must reject these.
        {"bad magic", 0, 4, 0x31423238u, 0},
        {"bad version", 4, 2, 2, 0},
        {"bad header bytes", 6, 2, 8192, 0},
        {"bad header crc", 20, 4, 0xDEADBEEFu, 0},
        {"bad payload sha", 24, 1, 0xFF, 0},
        {"flags: tokenizer not embedded", 16, 4, 0, 0},
        // Geometry, with checksums repaired so the shape checks run.
        {"dim overflow case", 56, 2, 65535, 1},
        {"hidden zero", 58, 2, 0, 1},
        {"layers zero", 60, 2, 0, 1},
        {"heads zero", 62, 2, 0, 1},
        {"kv_heads zero", 64, 2, 0, 1},
        {"heads not divisible by kv_heads", 64, 2, 3, 1},
        {"dim not divisible by heads", 62, 2, 3, 1},
        {"vocab zero", 66, 2, 0, 1},
        {"seq zero", 68, 2, 0, 1},
        {"ctx greater than seq", 70, 2, 65535, 1},
        {"quant bits", 72, 1, 4, 1},
        {"row align", 73, 1, 8, 1},
        // Tensor table.
        {"tensor count zero", 74, 2, 0, 1},
        {"tensor count too large", 74, 2, 17, 1},
        {"tensor id zero", 256 + 0, 2, 0, 1},
        {"tensor id out of range", 256 + 0, 2, 12, 1},
        {"tensor duplicate id", 256 + 36, 2, 1, 1},
        {"tensor rows zero", 256 + 4, 4, 0, 1},
        {"tensor stride unaligned", 256 + 12, 4, 15, 1},
        {"tensor data offset unaligned", 256 + 16, 4, 1, 1},
        {"tensor data bytes huge", 256 + 20, 4, 0xFFFFFFFFu, 1},
        {"tensor scale offset none", 256 + 24, 4, 0xFFFFFFFFu, 1},
        {"tensor flags none", 256 + 2, 2, 0, 1},
        // Byte totals and tokenizer range.
        {"q bytes mismatch", 76, 4, 0xFFFFFFFFu, 1},
        {"scale bytes mismatch", 80, 4, 0xFFFFFFFFu, 1},
        {"norm bytes mismatch", 84, 4, 0xFFFFFFFFu, 1},
        {"tokenizer offset unaligned", 88, 4, 1, 1},
        {"tokenizer bytes zero", 92, 4, 0, 1},
        {"tokenizer offset out of range", 88, 4, 0xFFFFFFF0u, 1},
        // Sanity header.
        {"sanity prompt length", 96, 1, 9, 1},
    };

    uint8_t *buf = malloc(n);
    if (!buf) {
        check("allocate mutation buffer", 0);
        return;
    }
    for (size_t i = 0; i < sizeof(muts) / sizeof(muts[0]); i++) {
        memcpy(buf, base, n);
        const struct mutation *m = &muts[i];
        if (m->width == 1) {
            buf[m->off] = (uint8_t)m->value;
        } else if (m->width == 2) {
            wr16(buf + m->off, (uint16_t)m->value);
        } else {
            wr32(buf + m->off, m->value);
        }
        if (m->do_repair) {
            repair(buf, n);
        }
        int rc = load_blob(buf, n);
        char label[96];
        snprintf(label, sizeof(label), "%s rejected (rc=%d)", m->name, rc);
        check(label, rc != MODEL_OK);
    }
    free(buf);
}

// A sanity fingerprint with a prompt but top-k 0 is inconsistent; the
// synthetic fixture has no fingerprint, so both fields must be set.
static void sanity_case(const uint8_t *base, size_t n)
{
    uint8_t *buf = malloc(n);
    if (!buf) {
        check("allocate sanity case", 0);
        return;
    }
    memcpy(buf, base, n);
    buf[96] = 1;  // sanity_prompt_len
    buf[97] = 0;  // sanity_topk
    repair(buf, n);
    int rc = load_blob(buf, n);
    char label[96];
    snprintf(label, sizeof(label), "sanity topk zero rejected (rc=%d)", rc);
    check(label, rc != MODEL_OK);
    free(buf);
}

// The overflow needs three fields set together: dim=heads=kv_heads=65535
// passes the divisibility checks and makes dim * kv_heads exceed INT_MAX.
static void overflow_case(const uint8_t *base, size_t n)
{
    uint8_t *buf = malloc(n);
    if (!buf) {
        check("allocate overflow case", 0);
        return;
    }
    memcpy(buf, base, n);
    wr16(buf + 56, 65535);  // dim
    wr16(buf + 62, 65535);  // heads
    wr16(buf + 64, 65535);  // kv_heads
    repair(buf, n);
    int rc = load_blob(buf, n);
    char label[96];
    snprintf(label, sizeof(label), "geometry overflow rejected (rc=%d)", rc);
    check(label, rc != MODEL_OK);
    free(buf);
}

static void tokenizer_checks(void)
{
    uint8_t blob[64];
    memset(blob, 0, sizeof(blob));

    tokenizer_t t;
    check("tok_parse rejects vocab 16",
          tok_parse(&t, blob, sizeof(blob), 16) != 0);
    check("tok_parse rejects vocab 0",
          tok_parse(&t, blob, sizeof(blob), 0) != 0);

    // A valid vocab with a hostile max_token_length. The first four bytes are
    // the field; the rest is not a valid tokenizer, but the bound must fire
    // before any allocation.
    wr32(blob, 0xFFFFFFFFu);
    check("tok_parse rejects negative max_token_length",
          tok_parse(&t, blob, sizeof(blob), 512) != 0);
    wr32(blob, 0x40000000u);
    check("tok_parse rejects huge max_token_length",
          tok_parse(&t, blob, sizeof(blob), 512) != 0);

    // A hand-built tokenizer must not reach the byte fallback either.
    tokenizer_t fake;
    memset(&fake, 0, sizeof(fake));
    fake.vocab_size = 16;
    fake.max_token_length = 7;
    int out[8];
    check("tok_encode rejects a small vocabulary",
          tok_encode(&fake, "abc", 1, out, 8) == -1);
    fake.vocab_size = 512;
    fake.max_token_length = 0;
    check("tok_encode rejects max_token_length 0",
          tok_encode(&fake, "abc", 1, out, 8) == -1);

    // A valid image exercises the sorted lookup, cancellation and the
    // explicit capacity result. The sorted index is built by tok_parse().
    size_t img_n = 0;
    uint8_t *img = build_tokenizer(512, &img_n);
    tokenizer_t real;
    memset(&real, 0, sizeof(real));
    check("built tokenizer parses", img &&
          tok_parse(&real, img, img_n, 512) == 0);
    if (img && real.vocab) {
        int big[64];
        check("encode succeeds",
              tok_encode(&real, "hello world", 1, big, 64) > 0);
        const volatile bool cancel = true;
        check("cancellation stops the tokenizer",
              tok_encode_ex(&real, "hello world", 1, big, 64, &cancel) ==
                  TOK_ERR_CANCELLED);
        check("capacity is reported, not truncated",
              tok_encode_ex(&real, "hello world", 1, out, 1, NULL) ==
                  TOK_ERR_CAPACITY);
        tok_free(&real);
    }
    free(img);
}

static void manifest_checks(void)
{
    const char *valid =
        "{\"manifest_version\":1,\"id\":\"x\","
        "\"container\":{\"format\":\"m8\",\"version\":1,\"bytes\":1},"
        "\"config\":{\"dim\":8,\"hidden\":16,\"layers\":1,\"heads\":2,"
        "\"kv_heads\":1,\"vocab\":16,\"seq\":8,\"ctx\":8,"
        "\"weights\":\"int8\",\"kv\":\"int8\"},"
        "\"tokenizer\":{\"source\":\"embedded\"},"
        "\"memory\":{\"weights_bytes\":1,\"kv_bytes\":128},"
        "\"integrity\":{\"algorithm\":\"sha256\",\"signature\":\"none\"},"
        "\"licenses\":{\"runtime\":\"GPL-3.0-only\",\"weights\":\"CC0-1.0\","
        "\"tokenizer\":\"MIT\"}}";
    rt_manifest_t m;
    check("manifest: valid document accepted",
          rt_manifest_parse(valid, strlen(valid), &m) == RT_OK);

    static const char *bad[] = {
        "",
        "{",
        "[]",
        "{\"manifest_version\":1,\"manifest_version\":1}",
        "{\"manifest_version\":1,\"bogus\":1}",
        "{\"manifest_version\":1,\"id\":\"x\",}",
        "{\"manifest_version\":1,\"id\":\"x\"} trailing",
        "{\"manifest_version\":-1}",
        "{\"manifest_version\":1.5}",
        "{\"manifest_version\":1,\"id\":\"\\u00e9\"}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char label[64];
        snprintf(label, sizeof(label), "manifest: malformed case %zu rejected",
                 i);
        check(label, rt_manifest_parse(bad[i], strlen(bad[i]), &m) != RT_OK);
    }
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <valid.m8>\n", argv[0]);
        return 2;
    }

    tokenizer_checks();
    manifest_checks();

    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        fprintf(stderr, "cannot read %s\n", argv[1]);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < M8_HEADER_BYTES) {
        fprintf(stderr, "%s is too small\n", argv[1]);
        return 2;
    }
    uint8_t *base = malloc((size_t)n);
    if (!base || fread(base, 1, (size_t)n, f) != (size_t)n) {
        fprintf(stderr, "cannot read %s\n", argv[1]);
        return 2;
    }
    fclose(f);

    check("valid container still loads", load_blob(base, (size_t)n) == MODEL_OK);
    run_mutations(base, (size_t)n);
    overflow_case(base, (size_t)n);
    sanity_case(base, (size_t)n);
    free(base);

    printf("\nuntrusted checks=%d fails=%d\n", checks, fails);
    return fails == 0 ? 0 : 1;
}
