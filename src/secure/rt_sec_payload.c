// SPDX-License-Identifier: GPL-3.0-only
// Byte source for payload.bin. See rt_sec_payload.h.

#include "secure/rt_sec_payload.h"

#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "secure/rt_sec_format.h"

int rt_sec_payload_open_file(rt_sec_payload_t *p, const char *path,
                             uint64_t expected_len)
{
    if (!p || !path) {
        return RT_SEC_ERR_ARG;
    }
    memset(p, 0, sizeof(*p));
    p->fd = -1;
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return RT_SEC_ERR_IO;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0 || sb.st_size < 0 ||
        (uint64_t)sb.st_size != expected_len) {
        close(fd);
        return RT_SEC_ERR_BOUNDS;
    }
    p->fd = fd;
    p->len = (size_t)sb.st_size;
    return RT_SEC_OK;
}

int rt_sec_payload_open_mem(rt_sec_payload_t *p, const uint8_t *data,
                            size_t len)
{
    if (!p || (!data && len)) {
        return RT_SEC_ERR_ARG;
    }
    // Zero the whole struct so the optional read observer starts NULL even
    // when the caller passes an uninitialised stack value.
    memset(p, 0, sizeof(*p));
    p->fd = -1;
    p->mem = data;
    p->len = len;
    return RT_SEC_OK;
}

int rt_sec_payload_read(const rt_sec_payload_t *p, uint64_t offset, void *dst,
                        size_t bytes)
{
    if (!p || !dst) {
        return RT_SEC_ERR_ARG;
    }
    if (offset > p->len || bytes > p->len - (size_t)offset) {
        return RT_SEC_ERR_BOUNDS;
    }
    if (p->on_read) {
        p->on_read(p->read_ctx, offset, bytes);
    }
    if (p->fd < 0) {
        memcpy(dst, p->mem + (size_t)offset, bytes);
        return RT_SEC_OK;
    }
    size_t done = 0;
    while (done < bytes) {
        if (lseek(p->fd, (off_t)(offset + done), SEEK_SET) < 0) {
            return RT_SEC_ERR_IO;
        }
        ssize_t n = read(p->fd, (uint8_t *)dst + done, bytes - done);
        if (n <= 0) {
            return RT_SEC_ERR_IO;
        }
        done += (size_t)n;
    }
    return RT_SEC_OK;
}

void rt_sec_payload_close(rt_sec_payload_t *p)
{
    if (!p) {
        return;
    }
    if (p->fd >= 0) {
        close(p->fd);
    }
    memset(p, 0, sizeof(*p));
    p->fd = -1;
}
