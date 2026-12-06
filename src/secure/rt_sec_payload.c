// SPDX-License-Identifier: GPL-3.0-only
// Byte source for payload.bin. See rt_sec_payload.h.

#include "secure/rt_sec_payload.h"

#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "secure/rt_sec_format.h"
#include "secure/rt_sec_profile.h"
#include "platform/rt_platform.h"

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
    p->pos = 0;
    p->path = path;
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
    p->pos = 0;
    return RT_SEC_OK;
}

int rt_sec_payload_read(rt_sec_payload_t *p, uint64_t offset, void *dst,
                        size_t bytes)
{
    if (!p || !dst) {
        return RT_SEC_ERR_ARG;
    }
    if (offset > p->len || bytes > p->len - (size_t)offset) {
        return RT_SEC_ERR_BOUNDS;
    }
    RT_SEC_PROF_T0();
    if (p->on_read) {
        RT_SEC_PROF_RESTART();
        p->on_read(p->read_ctx, offset, bytes);
        RT_SEC_PROF_ADD(RT_SEC_PROF_READ_OBSERVE);
    }
    if (p->fd < 0) {
        RT_SEC_PROF_RESTART();
        memcpy(dst, p->mem + (size_t)offset, bytes);
        RT_SEC_PROF_ADD(RT_SEC_PROF_READ_CALL);
        return RT_SEC_OK;
    }
    size_t done = 0;
    while (done < bytes) {
        uint64_t want = offset + done;
        if (p->pos != (int64_t)want) {
            RT_SEC_PROF_RESTART();
            if (lseek(p->fd, (off_t)want, SEEK_SET) < 0) {
                return RT_SEC_ERR_IO;
            }
            RT_SEC_PROF_ADD(RT_SEC_PROF_READ_SEEK);
            p->pos = (int64_t)want;
        }
        RT_SEC_PROF_RESTART();
        ssize_t n = read(p->fd, (uint8_t *)dst + done, bytes - done);
        RT_SEC_PROF_ADD(RT_SEC_PROF_READ_CALL);
        if (n <= 0) {
            return RT_SEC_ERR_IO;
        }
        done += (size_t)n;
        p->pos += n;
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
