// SPDX-License-Identifier: GPL-3.0-only
// libFuzzer target: the manifest JSON parser.
//
// The manifest is untrusted input. rt_manifest_parse() is documented as
// allocation-free and non-destructive on failure, so the property under test
// is simply "no crash, no sanitizer report, no out-of-bounds read" for any
// byte string.
#include <stddef.h>
#include <stdint.h>

#include "rt_manifest.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    // The parser caps at RT_MANIFEST_MAX_BYTES; a larger input is not a new
    // code path, only a longer prefix.
    if (size > RT_MANIFEST_MAX_BYTES + 64) {
        size = RT_MANIFEST_MAX_BYTES + 64;
    }
    rt_manifest_t m;
    (void)rt_manifest_parse((const char *)data, size, &m);
    return 0;
}
