// SPDX-License-Identifier: GPL-3.0-only
// libFuzzer target: the .m8 container parser.
//
// The parser is reached through its real entry point, model_stage_file(), so
// the test covers the whole chain: size limits, magic/version, header CRC,
// tensor table (shape, stride, offsets, ranges), payload SHA-256, tokenizer
// range and CRC. A memfd backs the path, so no disk is touched and the exact
// open()/fstat()/read() code runs.
//
// A checksum barrier would otherwise hide every deeper check: a random
// mutation almost never preserves the header CRC. Each input is therefore
// parsed twice, first raw (checksum rejection) and then with the size fields,
// header CRC and payload SHA repaired (tensor and tokenizer validation).
#define _GNU_SOURCE
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "core/model_lib.h"
#include "platform/rt_platform.h"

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

// Make the header self-consistent so the parser proceeds past the checksums.
// The geometry and tensor table are left exactly as fuzzed.
static int repair(uint8_t *b, size_t n)
{
    if (n < M8_HEADER_BYTES || memcmp(b, "M8B1", 4) != 0) {
        return 0;
    }
    wr16(b + 6, M8_HEADER_BYTES);
    wr32(b + 8, (uint32_t)n);
    wr32(b + 12, (uint32_t)(n - M8_HEADER_BYTES));
    wr32(b + 16, rd32(b + 16) | 1u);  // tokenizer embedded
    wr32(b + 20, 0);
    uint8_t sha[32];
    if (rt_sha256(b + M8_HEADER_BYTES, n - M8_HEADER_BYTES, sha) != 0) {
        return 0;
    }
    memcpy(b + 24, sha, 32);
    wr32(b + 20, rt_crc32(0, b, M8_HEADER_BYTES));
    return 1;
}

static void run_one(const uint8_t *data, size_t size)
{
    int fd = memfd_create("m8-fuzz", 0);
    if (fd < 0) {
        return;
    }
    if (write(fd, data, size) != (ssize_t)size) {
        close(fd);
        return;
    }
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);

    model_info_t info;
    (void)model_probe_file(path, &info);

    model_stage_t st;
    int rc = model_stage_file(path, &st);
    if (rc == MODEL_OK) {
        model_stage_free(&st);
    }
    close(fd);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size == 0 || size > M8_MAX_BYTES + M8_HEADER_BYTES) {
        return 0;
    }
    run_one(data, size);

    uint8_t *copy = malloc(size);
    if (!copy) {
        return 0;
    }
    memcpy(copy, data, size);
    if (repair(copy, size)) {
        run_one(copy, size);
    }
    free(copy);
    return 0;
}
