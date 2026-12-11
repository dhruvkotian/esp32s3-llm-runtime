// SPDX-License-Identifier: GPL-3.0-only
// HQ-2.1: software HMAC-SHA256 known-answer test for the M4 key derivations.
//
// This probe is host-only. It implements HMAC-SHA256 on top of the project
// SHA-256 so the test can run on a clean checkout with no board, no eFuse key
// and no external crypto library. The expected values are generated
// independently with Python's hmac module and RFC 4231.
//
// The wipe check covers an explicit target buffer. It does not prove that every
// compiler temporary, register or stack copy is erased; that stronger claim is
// not made here.
//
// Build and run:
//   cc -std=gnu11 -O2 -Wall -Wextra -Werror -I../src
//      -o build/m4_hq21_probe m4_hq21_probe.c ../src/secure/rt_sec_format.c
//   ./build/m4_hq21_probe

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "secure/rt_sec_format.h"

#define HMAC_BLOCK_BYTES 64u
#define HMAC_DIGEST_BYTES 32u

static int failures;

static void wipe(void *buffer, size_t bytes)
{
    volatile uint8_t *p = (volatile uint8_t *)buffer;
    while (bytes-- > 0) {
        *p++ = 0;
    }
}

static void hmac_sha256(const uint8_t *key, size_t key_len,
                        const uint8_t *data, size_t data_len,
                        uint8_t out[HMAC_DIGEST_BYTES])
{
    uint8_t block[HMAC_BLOCK_BYTES];
    uint8_t inner_pad[HMAC_BLOCK_BYTES];
    uint8_t outer_pad[HMAC_BLOCK_BYTES];
    uint8_t inner[HMAC_DIGEST_BYTES];
    rt_sec_sha256_t ctx;

    memset(block, 0, sizeof(block));
    if (key_len > HMAC_BLOCK_BYTES) {
        rt_sec_sha256(key, key_len, block);
    } else {
        memcpy(block, key, key_len);
    }

    for (size_t i = 0; i < HMAC_BLOCK_BYTES; i++) {
        inner_pad[i] = (uint8_t)(block[i] ^ 0x36u);
        outer_pad[i] = (uint8_t)(block[i] ^ 0x5cu);
    }

    rt_sec_sha256_init(&ctx);
    rt_sec_sha256_update(&ctx, inner_pad, sizeof(inner_pad));
    rt_sec_sha256_update(&ctx, data, data_len);
    rt_sec_sha256_final(&ctx, inner);

    rt_sec_sha256_init(&ctx);
    rt_sec_sha256_update(&ctx, outer_pad, sizeof(outer_pad));
    rt_sec_sha256_update(&ctx, inner, sizeof(inner));
    rt_sec_sha256_final(&ctx, out);

    wipe(block, sizeof(block));
    wipe(inner_pad, sizeof(inner_pad));
    wipe(outer_pad, sizeof(outer_pad));
    wipe(inner, sizeof(inner));
    wipe(&ctx, sizeof(ctx));
}

static int from_hex(const char *hex, uint8_t *out, size_t out_len)
{
    size_t hex_len = strlen(hex);
    if (hex_len != out_len * 2u) {
        return 0;
    }
    for (size_t i = 0; i < out_len; i++) {
        unsigned int value = 0;
        if (sscanf(hex + i * 2u, "%2x", &value) != 1) {
            return 0;
        }
        out[i] = (uint8_t)value;
    }
    return 1;
}

static void check_hmac(const char *name, const uint8_t *key, size_t key_len,
                       const uint8_t *data, size_t data_len,
                       const char *expected_hex, size_t compare_len)
{
    uint8_t expected[HMAC_DIGEST_BYTES];
    uint8_t actual[HMAC_DIGEST_BYTES];
    size_t checked = compare_len == 0 ? HMAC_DIGEST_BYTES : compare_len;

    if (!from_hex(expected_hex, expected, checked)) {
        printf("FAIL  %s: bad expected hex\n", name);
        failures++;
        return;
    }
    hmac_sha256(key, key_len, data, data_len, actual);
    if (memcmp(actual, expected, checked) == 0) {
        printf("PASS  %s\n", name);
    } else {
        printf("FAIL  %s\n", name);
        failures++;
    }
    wipe(actual, sizeof(actual));
    wipe(expected, sizeof(expected));
}

static void check(int condition, const char *name)
{
    if (condition) {
        printf("PASS  %s\n", name);
    } else {
        printf("FAIL  %s\n", name);
        failures++;
    }
}

int main(void)
{
    static const uint8_t key_20_0b[20] = {
        0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
        0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
    };
    static const uint8_t data_hi_there[8] = {
        'H', 'i', ' ', 'T', 'h', 'e', 'r', 'e',
    };
    static const uint8_t key_20_aa[20] = {
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
    };
    static const uint8_t data_50_dd[50] = {
        0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd,
        0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd,
        0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd,
        0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd,
        0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd, 0xdd,
    };
    static const uint8_t key_25_seq[25] = {
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a,
        0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14,
        0x15, 0x16, 0x17, 0x18, 0x19,
    };
    static const uint8_t data_50_cd[50] = {
        0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd,
        0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd,
        0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd,
        0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd,
        0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd, 0xcd,
    };
    static const uint8_t key_20_0c[20] = {
        0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c,
        0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c,
    };
    static const uint8_t data_truncation[20] = {
        'T', 'e', 's', 't', ' ', 'W', 'i', 't', 'h', ' ',
        'T', 'r', 'u', 'n', 'c', 'a', 't', 'i', 'o', 'n',
    };
    static const uint8_t key_131_aa[131] = {
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
        0xaa,
    };
    static const uint8_t data_long_1[54] = {
        'T', 'e', 's', 't', ' ', 'U', 's', 'i', 'n', 'g', ' ', 'L', 'a',
        'r', 'g', 'e', 'r', ' ', 'T', 'h', 'a', 'n', ' ', 'B', 'l', 'o',
        'c', 'k', '-', 'S', 'i', 'z', 'e', ' ', 'K', 'e', 'y', ' ', '-',
        ' ', 'H', 'a', 's', 'h', ' ', 'K', 'e', 'y', ' ', 'F', 'i', 'r',
        's', 't',
    };
    static const char data_long_2_text[] =
        "This is a test using a larger than block-size key and a larger than "
        "block-size data. The key needs to be hashed before being used by the "
        "HMAC algorithm.";

    printf("HQ-2.1 software HMAC-SHA256 KAT\n");

    // RFC 4231 test cases 1 to 4, 6 and 7. Case 5 is the truncation case.
    check_hmac("RFC 4231 case 1", key_20_0b, sizeof(key_20_0b),
               data_hi_there, sizeof(data_hi_there),
               "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7",
               0);
    check_hmac("RFC 4231 case 2", (const uint8_t *)"Jefe", 4,
               (const uint8_t *)"what do ya want for nothing?", 28,
               "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",
               0);
    check_hmac("RFC 4231 case 3", key_20_aa, sizeof(key_20_aa),
               data_50_dd, sizeof(data_50_dd),
               "773ea91e36800e46854db8ebd09181a72959098b3ef8c122d9635514ced565fe",
               0);
    check_hmac("RFC 4231 case 4", key_25_seq, sizeof(key_25_seq),
               data_50_cd, sizeof(data_50_cd),
               "82558a389a443c0ea4cc819899f2083a85f0faa3e578f8077a2e3ff46729665b",
               0);
    check_hmac("RFC 4231 case 5 truncated", key_20_0c, sizeof(key_20_0c),
               data_truncation, sizeof(data_truncation),
               "a3b6167473100ee06e0c796c2955552b",
               16);
    check_hmac("RFC 4231 case 6", key_131_aa, sizeof(key_131_aa),
               data_long_1, sizeof(data_long_1),
               "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54",
               0);
    check_hmac("RFC 4231 case 7", key_131_aa, sizeof(key_131_aa),
               (const uint8_t *)data_long_2_text, strlen(data_long_2_text),
               "9b09ffa71b942fcb27635fbcd5b0e944bfdc63644f0713938a7f51535c3a35e2",
               0);

    // Fixed M4 derivations. D_ROOT is 0x00..0x1f for this test only.
    uint8_t d_root[32];
    for (size_t i = 0; i < sizeof(d_root); i++) {
        d_root[i] = (uint8_t)i;
    }
    check_hmac("K_wrap derivation",
               d_root, sizeof(d_root),
               (const uint8_t *)"m4/unwrap-key/v1", 16,
               "f070582075b00e5cf33bb6c1a84d70882931192918937c002271b8342e3fa796",
               0);
    check_hmac("K_floor derivation",
               d_root, sizeof(d_root),
               (const uint8_t *)"m4/version-floor/v1", 19,
               "bb4269ee03fdf9f79279b9080c01b101eb9ac1f8d9755a2626a90f3cedbd8ef3",
               0);
    check_hmac("K_state derivation",
               d_root, sizeof(d_root),
               (const uint8_t *)"m4/provisioning-state/v1", 24,
               "e07762ae2ec90b2c69e13580baf6003c2403fc72455a89ea4362438c67af69ed",
               0);

    uint8_t unwrap[32];
    uint8_t floor_key[32];
    uint8_t state_key[32];
    hmac_sha256(d_root, sizeof(d_root),
                (const uint8_t *)"m4/unwrap-key/v1", 16, unwrap);
    hmac_sha256(d_root, sizeof(d_root),
                (const uint8_t *)"m4/version-floor/v1", 19, floor_key);
    hmac_sha256(d_root, sizeof(d_root),
                (const uint8_t *)"m4/provisioning-state/v1", 24, state_key);
    check(memcmp(unwrap, floor_key, sizeof(unwrap)) != 0 &&
          memcmp(unwrap, state_key, sizeof(unwrap)) != 0 &&
          memcmp(floor_key, state_key, sizeof(floor_key)) != 0,
          "domain separation: the three labels differ");
    wipe(unwrap, sizeof(unwrap));
    wipe(floor_key, sizeof(floor_key));
    wipe(state_key, sizeof(state_key));

    // A wrong key or a wrong label must not match the expected value.
    uint8_t wrong_key[32];
    memset(wrong_key, 0xff, sizeof(wrong_key));
    uint8_t wrong[32];
    uint8_t expected_unwrap[32];
    (void)from_hex("f070582075b00e5cf33bb6c1a84d70882931192918937c002271b8342e3fa796",
                   expected_unwrap, sizeof(expected_unwrap));
    hmac_sha256(wrong_key, sizeof(wrong_key),
                (const uint8_t *)"m4/unwrap-key/v1", 16, wrong);
    check(memcmp(wrong, expected_unwrap, sizeof(wrong)) != 0,
          "incorrect key fails the expected value");
    hmac_sha256(d_root, sizeof(d_root),
                (const uint8_t *)"m4/unwrap-key/v2", 17, wrong);
    check(memcmp(wrong, expected_unwrap, sizeof(wrong)) != 0,
          "incorrect label fails the expected value");
    wipe(wrong_key, sizeof(wrong_key));
    wipe(wrong, sizeof(wrong));
    wipe(expected_unwrap, sizeof(expected_unwrap));

    // The explicit wipe helper must clear its target.
    uint8_t scratch[64];
    memset(scratch, 0xa5, sizeof(scratch));
    wipe(scratch, sizeof(scratch));
    int cleared = 1;
    for (size_t i = 0; i < sizeof(scratch); i++) {
        if (scratch[i] != 0) {
            cleared = 0;
            break;
        }
    }
    check(cleared, "explicit key buffer wipe clears the target");
    printf("cleanup note: compiler temporaries and registers are not claimed\n");

    printf("%s  %d failure(s)\n", failures == 0 ? "HQ-2.1 PASS" : "HQ-2.1 FAIL",
           failures);
    return failures == 0 ? 0 : 1;
}
