// SPDX-License-Identifier: GPL-3.0-only
// Cancellation and timeout predicate for one generation.
//
// Kept as a pure function so the host gate can prove the boundary behaviour
// without a board, and so the serving worker and the direct generate() path
// agree on it. The runtime polls this before each prompt forward and before
// each generated token, so the overshoot is at most one forward pass.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "rt_errors.h"

// nowUs and startUs are monotonic microseconds. `cancel` may be null; when it
// points at true the request stops with RT_ERR_CANCELLED even if the timeout
// has also expired, because a caller-requested stop is the more precise
// outcome. timeoutMs == 0 means no timeout. Returns RT_OK to continue.
static inline int rt_serve_stop(int64_t nowUs, int64_t startUs,
                                uint32_t timeoutMs,
                                const volatile bool *cancel) {
    if (cancel && *cancel) {
        return RT_ERR_CANCELLED;
    }
    if (timeoutMs != 0) {
        const uint64_t elapsed =
            nowUs > startUs ? (uint64_t)(nowUs - startUs) : 0u;
        if (elapsed >= (uint64_t)timeoutMs * 1000u) {
            return RT_ERR_TIMEOUT;
        }
    }
    return RT_OK;
}
