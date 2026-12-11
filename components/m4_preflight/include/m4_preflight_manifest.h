// SPDX-License-Identifier: GPL-3.0-only
// Factory provisioning manifest for the read-only M4 preflight.
//
// The format is deliberately small and line oriented so a station can review
// and diff it:
//
//   # comment
//   name = value
//
// Values are decimal, 0x hex, 0b binary, or true/false. Unknown or duplicate
// names are errors. The preflight evaluator requires every schema field, so a
// truncated manifest fails closed instead of silently checking less.

#ifndef M4_PREFLIGHT_MANIFEST_H
#define M4_PREFLIGHT_MANIFEST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define M4_MANIFEST_MAX_ENTRIES 128
#define M4_MANIFEST_NAME_MAX 48

typedef struct {
    char name[M4_MANIFEST_NAME_MAX];
    int64_t value;
} m4_manifest_entry_t;

typedef struct {
    m4_manifest_entry_t entries[M4_MANIFEST_MAX_ENTRIES];
    size_t count;
} m4_manifest_t;

typedef struct {
    const char *name;
    int64_t def;
    int64_t min;
    int64_t max;
} m4_manifest_field_t;

extern const m4_manifest_field_t m4_manifest_fields[];
extern const size_t m4_manifest_field_count;

// Parse a manifest. Returns false and fills err on a syntax error, a duplicate
// name, an overlong name or too many entries. Schema validation is separate so
// a fixture can exercise an incomplete but syntactically valid manifest.
bool m4_manifest_parse(m4_manifest_t *out, const char *text, size_t len,
                       char *err, size_t err_cap);

bool m4_manifest_get(const m4_manifest_t *m, const char *name, int64_t *out);

// Emit the canonical blank-factory manifest. Returns false when cap is too
// small; needed receives the length that would have been written, excluding the
// terminating NUL.
bool m4_manifest_emit_defaults(char *buf, size_t cap, size_t *needed);

#endif
