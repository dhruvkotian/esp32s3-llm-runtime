// SPDX-License-Identifier: GPL-3.0-only
// Byte source for payload.bin.
//
// The loader reads ciphertext from a file on the card, or from an in-memory
// image during a tamper test. The abstraction keeps the tile pipeline free of
// filesystem details and lets the host harness exercise it without a card.

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int fd;              // -1 for a memory image
    const uint8_t *mem;  // borrowed, only when fd < 0
    size_t len;
    // Current file offset. Every read goes through this struct, so the next
    // offset can be tracked and a sequential read can skip lseek. The bytes
    // read, their offsets and the fail-closed ordering are unchanged.
    int64_t pos;
    // Source path, when file-backed. Borrowed: it must stay valid until the
    // payload is closed. A tile reader opens its own descriptor on the same
    // path so its sequential position is independent of the q8/scale
    // interleave. NULL for a memory image.
    const char *path;
    // Optional read observer. The host gate uses it to prove that an
    // unselected expert's payload range is never read during inference. The
    // device leaves it NULL. It observes reads, it does not change them.
    void (*on_read)(void *ctx, uint64_t offset, size_t bytes);
    void *read_ctx;
} rt_sec_payload_t;

int rt_sec_payload_open_file(rt_sec_payload_t *p, const char *path,
                             uint64_t expected_len);
int rt_sec_payload_open_mem(rt_sec_payload_t *p, const uint8_t *data,
                            size_t len);
int rt_sec_payload_read(rt_sec_payload_t *p, uint64_t offset, void *dst,
                        size_t bytes);
void rt_sec_payload_close(rt_sec_payload_t *p);

#ifdef __cplusplus
}
#endif
