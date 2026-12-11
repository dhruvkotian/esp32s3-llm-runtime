// SPDX-License-Identifier: GPL-3.0-only
// Pure identity check for the m4ds partition.
//
// m4_dsign_device_init() rejects any partition whose label, type, subtype,
// size or flags differ from the contract, and every read or write re-checks
// the same fields. This header keeps the expected identity and the field
// comparison free of ESP-IDF types so a host probe can exercise wrong label,
// type, subtype, size and flag cases directly.
//
// Expected partition: label m4ds, type data, subtype undefined (0x06), exactly
// 4096 bytes, encrypted, not read-only.

#ifndef M4_DSIGN_PARTITION_H
#define M4_DSIGN_PARTITION_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define M4_DSIGN_PARTITION_LABEL "m4ds"
#define M4_DSIGN_PARTITION_TYPE 0x01u
#define M4_DSIGN_PARTITION_SUBTYPE 0x06u
#define M4_DSIGN_PARTITION_BYTES 4096u

static inline bool m4_dsign_partition_identity_ok(
    const char *label, uint32_t type, uint32_t subtype, uint32_t size,
    bool encrypted, bool readonly)
{
    return label != NULL &&
           strcmp(label, M4_DSIGN_PARTITION_LABEL) == 0 &&
           type == M4_DSIGN_PARTITION_TYPE &&
           subtype == M4_DSIGN_PARTITION_SUBTYPE &&
           size == M4_DSIGN_PARTITION_BYTES &&
           encrypted &&
           !readonly;
}

#endif
