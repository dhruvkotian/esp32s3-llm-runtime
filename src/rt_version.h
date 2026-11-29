// SPDX-License-Identifier: GPL-3.0-only
// Public runtime API version.
//
// This is the third of the three independent version numbers in
// docs/ROADMAP.md: container format, manifest schema, and runtime API. It must
// match `version=` in library.properties; `host/check_version.sh` enforces
// that, and CI runs it.
//
// A manifest declares `runtime_min`, the oldest API version that can load it.
// A runtime older than that refuses the model instead of misreading it.

#pragma once

#define RT_VERSION_MAJOR 0
#define RT_VERSION_MINOR 3
#define RT_VERSION_PATCH 0
#define RT_VERSION_STRING "0.3.0"

// 0 when the running runtime satisfies a `runtime_min` of maj.min.patch.
static inline int rt_version_check(int maj, int min, int patch)
{
    if (RT_VERSION_MAJOR != maj) {
        return RT_VERSION_MAJOR > maj ? 1 : -1;
    }
    if (RT_VERSION_MINOR != min) {
        return RT_VERSION_MINOR > min ? 1 : -1;
    }
    if (RT_VERSION_PATCH != patch) {
        return RT_VERSION_PATCH > patch ? 1 : -1;
    }
    return 0;
}
