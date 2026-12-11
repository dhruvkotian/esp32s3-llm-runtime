// SPDX-License-Identifier: GPL-3.0-only
// Canonical schema for the factory manifest.
//
// The defaults describe the blank ESP32-S3 development baseline used by the
// M4-I1 tests: rev 0.2, wafer 0.2, block 1.3, 16 MiB flash, every checked eFuse
// field zero and every key block blank. A production station freezes its own
// manifest with the values from the read-only inventory. The schema is not a
// claim that every S3 batch has these wafer and block versions.

#include "m4_preflight_manifest.h"
#include "m4_preflight_facts.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

const char *const m4_bit_names[M4_BIT_COUNT] = {
#define M4_BIT_NAME(name) #name,
    M4_BIT_FACT_LIST(M4_BIT_NAME)
#undef M4_BIT_NAME
};

const char *const m4_block_names[M4_BLOCK_COUNT] = {
    "BLOCK_USR_DATA",
    "BLOCK_SYS_DATA2",
};

const m4_manifest_field_t m4_manifest_fields[] = {
    {"manifest_version", 1, 1, 1},
    {"chip.model", 9, 0, 0x7fffffff},
    {"chip.revision_major", 0, 0, 15},
    {"chip.revision_minor", 2, 0, 99},
    {"chip.wafer_major", 0, 0, 3},
    {"chip.wafer_minor", 2, 0, 15},
    {"chip.blk_major", 1, 0, 3},
    {"chip.blk_minor", 3, 0, 7},
    {"flash.size_bytes", 16777216, 1, 1 << 30},
    {"flash.spi_boot_crypt_cnt", 0, 0, 7},
    {"efuse.secure_version", 0, 0, 65535},
    {"efuse.soft_dis_jtag", 0, 0, 7},
#define M4_BIT_FIELD(name) {"bit." #name, 0, 0, 1},
    M4_BIT_FACT_LIST(M4_BIT_FIELD)
#undef M4_BIT_FIELD
};

const size_t m4_manifest_field_count =
    sizeof(m4_manifest_fields) / sizeof(m4_manifest_fields[0]);

static bool append(char *buf, size_t cap, size_t *used, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    if (*used < cap) {
        n = vsnprintf(buf + *used, cap - *used, fmt, ap);
    } else {
        n = vsnprintf(NULL, 0, fmt, ap);
    }
    va_end(ap);

    if (n < 0) {
        return false;
    }
    *used += (size_t)n;
    return true;
}

bool m4_manifest_emit_defaults(char *buf, size_t cap, size_t *needed)
{
    size_t used = 0;
    size_t i;
    int k;

    if (buf == NULL || needed == NULL) {
        return false;
    }

    for (i = 0; i < m4_manifest_field_count; i++) {
        if (!append(buf, cap, &used, "%s = %" PRId64 "\n",
                    m4_manifest_fields[i].name, m4_manifest_fields[i].def)) {
            return false;
        }
    }

    for (k = 0; k < 6; k++) {
        if (!append(buf, cap, &used, "key.%d.purpose = 0\n", k) ||
            !append(buf, cap, &used, "key.%d.empty = 1\n", k)) {
            return false;
        }
    }

    for (k = 0; k < M4_BLOCK_COUNT; k++) {
        if (!append(buf, cap, &used, "block.%s.empty = 1\n",
                    m4_block_names[k])) {
            return false;
        }
    }

    if (cap > 0) {
        size_t end = used < cap ? used : cap - 1;
        buf[end] = '\0';
    }
    *needed = used;
    return used < cap;
}
