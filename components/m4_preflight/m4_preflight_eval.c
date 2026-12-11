// SPDX-License-Identifier: GPL-3.0-only
// Pure evaluator for the M4-I1 read-only preflight.
//
// The evaluator takes immutable facts and an immutable manifest. It has no
// hardware access at all, which is what makes the host fixture matrix an
// honest test of the decision logic and makes an eFuse write structurally
// impossible here.

#include "m4_preflight.h"

#include <inttypes.h>
#include <stdarg.h>
#include <string.h>

_Static_assert(M4_BIT_RD_DIS_BLOCK_KEY5 == M4_BIT_RD_DIS_BLOCK_KEY0 + 5,
               "key read-disable bits must be contiguous");
_Static_assert(M4_BIT_WR_DIS_BLOCK_KEY5 == M4_BIT_WR_DIS_BLOCK_KEY0 + 5,
               "key write-disable bits must be contiguous");

const char *m4_verdict_name(m4_verdict_t verdict)
{
    switch (verdict) {
    case M4_VERDICT_PASS:
        return "PASS";
    case M4_VERDICT_SKIPPED:
        return "SKIPPED";
    case M4_VERDICT_FAIL:
        return "FAIL";
    case M4_VERDICT_BLOCKED:
        return "BLOCKED";
    }
    return "BLOCKED";
}

const char *m4_finding_level_name(m4_finding_level_t level)
{
    switch (level) {
    case M4_FINDING_PASS:
        return "PASS";
    case M4_FINDING_SKIPPED:
        return "SKIPPED";
    case M4_FINDING_FAIL:
        return "FAIL";
    case M4_FINDING_BLOCKED:
        return "BLOCKED";
    }
    return "BLOCKED";
}

const char *m4_preflight_supported_silicon(void)
{
    return "ESP32-S3 revision 0.0 to 0.2";
}

void m4_report_init(m4_report_t *report)
{
    if (report == NULL) {
        return;
    }
    memset(report, 0, sizeof(*report));
    report->verdict = M4_VERDICT_PASS;
}

static void add(m4_report_t *report, m4_finding_level_t level,
                const char *code, const char *fmt, ...)
{
    m4_finding_t *item;
    va_list ap;

    if (report == NULL) {
        return;
    }
    if (report->count >= M4_MAX_FINDINGS) {
        report->truncated = true;
        return;
    }

    item = &report->items[report->count++];
    item->level = level;
    snprintf(item->code, sizeof(item->code), "%s", code);
    va_start(ap, fmt);
    vsnprintf(item->detail, sizeof(item->detail), fmt, ap);
    va_end(ap);
}

static void finalize(m4_report_t *report)
{
    size_t i;
    bool fail = false;
    bool blocked = report->truncated;
    bool skipped = false;

    for (i = 0; i < report->count; i++) {
        switch (report->items[i].level) {
        case M4_FINDING_FAIL:
            fail = true;
            break;
        case M4_FINDING_BLOCKED:
            blocked = true;
            break;
        case M4_FINDING_SKIPPED:
            skipped = true;
            break;
        case M4_FINDING_PASS:
            break;
        }
    }

    if (fail) {
        report->verdict = M4_VERDICT_FAIL;
    } else if (blocked) {
        report->verdict = M4_VERDICT_BLOCKED;
    } else if (skipped) {
        report->verdict = M4_VERDICT_SKIPPED;
    } else {
        report->verdict = M4_VERDICT_PASS;
    }
}

static void area_pass(m4_report_t *report, size_t before, const char *code,
                      const char *detail)
{
    if (report->count == before && !report->truncated) {
        add(report, M4_FINDING_PASS, code, "%s", detail);
    }
}

static const m4_manifest_field_t *find_field(const char *name)
{
    size_t i;

    for (i = 0; i < m4_manifest_field_count; i++) {
        if (strcmp(m4_manifest_fields[i].name, name) == 0) {
            return &m4_manifest_fields[i];
        }
    }
    return NULL;
}

static int key_index(const char *name, const char **suffix)
{
    if (strncmp(name, "key.", 4) != 0) {
        return -1;
    }
    if (name[4] < '0' || name[4] > '5' || name[5] != '.') {
        return -1;
    }
    *suffix = name + 6;
    return name[4] - '0';
}

static bool block_name(const char *name, int *index)
{
    int i;
    size_t prefix = strlen("block.");

    if (strncmp(name, "block.", prefix) != 0) {
        return false;
    }
    for (i = 0; i < M4_BLOCK_COUNT; i++) {
        size_t n = strlen(m4_block_names[i]);

        if (strncmp(name + prefix, m4_block_names[i], n) == 0 &&
            strcmp(name + prefix + n, ".empty") == 0) {
            *index = i;
            return true;
        }
    }
    return false;
}

static bool known_name(const char *name)
{
    const char *suffix;
    int index;

    if (find_field(name) != NULL) {
        return true;
    }
    if (key_index(name, &suffix) >= 0 &&
        (strcmp(suffix, "purpose") == 0 || strcmp(suffix, "empty") == 0)) {
        return true;
    }
    if (block_name(name, &index)) {
        return true;
    }
    return false;
}

static bool validate_manifest(const m4_manifest_t *manifest, m4_report_t *report)
{
    size_t i;
    int k;
    bool valid = true;

    for (i = 0; i < m4_manifest_field_count; i++) {
        const m4_manifest_field_t *field = &m4_manifest_fields[i];
        int64_t value;

        if (!m4_manifest_get(manifest, field->name, &value)) {
            add(report, M4_FINDING_BLOCKED, "manifest.missing",
                "%s is missing", field->name);
            valid = false;
        } else if (value < field->min || value > field->max) {
            add(report, M4_FINDING_BLOCKED, "manifest.range",
                "%s = %" PRId64 " is outside %" PRId64 "..%" PRId64,
                field->name, value, field->min, field->max);
            valid = false;
        }
    }

    for (k = 0; k < 6; k++) {
        char name[32];
        int64_t value;

        snprintf(name, sizeof(name), "key.%d.purpose", k);
        if (!m4_manifest_get(manifest, name, &value)) {
            add(report, M4_FINDING_BLOCKED, "manifest.missing", "%s is missing",
                name);
            valid = false;
        } else if (value < 0 || value > 15) {
            add(report, M4_FINDING_BLOCKED, "manifest.range",
                "%s = %" PRId64 " is outside 0..15", name, value);
            valid = false;
        }

        snprintf(name, sizeof(name), "key.%d.empty", k);
        if (!m4_manifest_get(manifest, name, &value)) {
            add(report, M4_FINDING_BLOCKED, "manifest.missing", "%s is missing",
                name);
            valid = false;
        } else if (value < 0 || value > 1) {
            add(report, M4_FINDING_BLOCKED, "manifest.range",
                "%s = %" PRId64 " is outside 0..1", name, value);
            valid = false;
        }
    }

    for (k = 0; k < M4_BLOCK_COUNT; k++) {
        char name[48];
        int64_t value;

        snprintf(name, sizeof(name), "block.%s.empty", m4_block_names[k]);
        if (!m4_manifest_get(manifest, name, &value)) {
            add(report, M4_FINDING_BLOCKED, "manifest.missing", "%s is missing",
                name);
            valid = false;
        } else if (value < 0 || value > 1) {
            add(report, M4_FINDING_BLOCKED, "manifest.range",
                "%s = %" PRId64 " is outside 0..1", name, value);
            valid = false;
        }
    }

    for (i = 0; i < manifest->count; i++) {
        if (!known_name(manifest->entries[i].name)) {
            add(report, M4_FINDING_BLOCKED, "manifest.unknown",
                "%s is not part of manifest_version 1",
                manifest->entries[i].name);
            valid = false;
        }
    }

    return valid;
}

static bool fact_readable(const m4_fact_t *fact, m4_report_t *report,
                          const char *name)
{
    if (fact->ok) {
        return true;
    }
    add(report, M4_FINDING_BLOCKED, "hardware.unreadable", "%s is unreadable",
        name);
    return false;
}

static bool expected(const m4_manifest_t *manifest, const char *name,
                     int64_t *value)
{
    return m4_manifest_get(manifest, name, value);
}

static void compare_scalar(const m4_snapshot_t *s, const m4_fact_t *fact,
                           const m4_manifest_t *m, m4_report_t *r,
                           const char *name, const char *code)
{
    int64_t want;

    if (!fact_readable(fact, r, name) || !expected(m, name, &want)) {
        return;
    }
    if ((int64_t)fact->value != want) {
        add(r, M4_FINDING_FAIL, code, "%s expected %" PRId64 ", read %" PRIu32,
            name, want, fact->value);
    }
    (void)s;
}

static void check_chip(const m4_snapshot_t *s, const m4_manifest_t *m,
                       m4_report_t *r)
{
    size_t before = r->count;
    int64_t want_model;
    bool model_ok = fact_readable(&s->chip_model, r, "chip.model");

    if (model_ok && s->chip_model.value != 9) {
        add(r, M4_FINDING_BLOCKED, "chip.target",
            "target model %" PRIu32 " is not ESP32-S3 (9)",
            s->chip_model.value);
        return;
    }

    if (model_ok && expected(m, "chip.model", &want_model) &&
        (int64_t)s->chip_model.value != want_model) {
        add(r, M4_FINDING_FAIL, "chip.model.mismatch",
            "chip.model expected %" PRId64 ", read %" PRIu32, want_model,
            s->chip_model.value);
    }

    if (s->chip_rev_major.ok && s->chip_rev_minor.ok) {
        if (s->chip_rev_major.value > 0 || s->chip_rev_minor.value > 2) {
            add(r, M4_FINDING_BLOCKED, "chip.revision_unsupported",
                "revision %" PRIu32 ".%" PRIu32
                " is outside the supported range (%s)",
                s->chip_rev_major.value, s->chip_rev_minor.value,
                m4_preflight_supported_silicon());
            return;
        }
    }

    compare_scalar(s, &s->chip_rev_major, m, r, "chip.revision_major",
                   "chip.revision_major.mismatch");
    compare_scalar(s, &s->chip_rev_minor, m, r, "chip.revision_minor",
                   "chip.revision_minor.mismatch");
    compare_scalar(s, &s->wafer_major, m, r, "chip.wafer_major",
                   "chip.wafer_major.mismatch");
    compare_scalar(s, &s->wafer_minor, m, r, "chip.wafer_minor",
                   "chip.wafer_minor.mismatch");
    compare_scalar(s, &s->blk_major, m, r, "chip.blk_major",
                   "chip.blk_major.mismatch");
    compare_scalar(s, &s->blk_minor, m, r, "chip.blk_minor",
                   "chip.blk_minor.mismatch");

    area_pass(r, before, "chip.identity", "chip identity matches the manifest");
}

static unsigned popcount3(uint32_t value)
{
    unsigned count = 0;

    while (value != 0) {
        count += value & 1u;
        value >>= 1;
    }
    return count;
}

static unsigned popcount16(uint32_t value)
{
    unsigned count = 0;
    int i;

    for (i = 0; i < 16; i++) {
        count += (value >> i) & 1u;
    }
    return count;
}

static void check_flash(const m4_snapshot_t *s, const m4_manifest_t *m,
                        m4_report_t *r)
{
    size_t before = r->count;

    compare_scalar(s, &s->flash_size, m, r, "flash.size_bytes",
                   "flash.size.mismatch");
    compare_scalar(s, &s->flash_crypt_cnt, m, r, "flash.spi_boot_crypt_cnt",
                   "flash.spi_boot_crypt_cnt.mismatch");

    if (s->flash_crypt_cnt.ok) {
        unsigned enabled = popcount3(s->flash_crypt_cnt.value) & 1u;

        if (!fact_readable(&s->flash_enc_enabled, r,
                           "flash.encryption_enabled")) {
            /* reported above */
        } else if ((s->flash_enc_enabled.value != 0) != (enabled != 0)) {
            add(r, M4_FINDING_BLOCKED, "flash.encryption_inconsistent",
                "SPI_BOOT_CRYPT_CNT=%" PRIu32
                " implies encryption %s but the HAL reports %s",
                s->flash_crypt_cnt.value, enabled ? "on" : "off",
                s->flash_enc_enabled.value ? "on" : "off");
        }
    }

    area_pass(r, before, "flash.configuration", "flash matches the manifest");
}

static void check_secure_version(const m4_snapshot_t *s, const m4_manifest_t *m,
                                 m4_report_t *r)
{
    size_t before = r->count;
    int64_t want;
    uint32_t raw;

    if (!fact_readable(&s->secure_version, r, "efuse.secure_version") ||
        !expected(m, "efuse.secure_version", &want)) {
        return;
    }

    raw = s->secure_version.value & 0xffffu;
    {
        unsigned g = popcount16(raw);
        uint32_t prefix = (1u << g) - 1u;

        if (raw != prefix) {
            add(r, M4_FINDING_FAIL, "secure_version.non_prefix",
                "SECURE_VERSION=0x%04" PRIx32
                " is not a unary prefix (popcount %u, expected 0x%04" PRIx32
                ")",
                raw, g, prefix);
        } else if ((int64_t)raw != want) {
            add(r, M4_FINDING_FAIL, "secure_version.mismatch",
                "SECURE_VERSION expected 0x%04" PRId64 ", read 0x%04" PRIx32
                " (G=%u)",
                want, raw, g);
        }
    }

    area_pass(r, before, "secure_version.anchor",
              "SECURE_VERSION is a valid prefix at the expected generation");
}

static void check_soft_jtag(const m4_snapshot_t *s, const m4_manifest_t *m,
                            m4_report_t *r)
{
    size_t before = r->count;

    compare_scalar(s, &s->soft_dis_jtag, m, r, "efuse.soft_dis_jtag",
                   "efuse.soft_dis_jtag.mismatch");
    area_pass(r, before, "jtag.software_disable",
              "SOFT_DIS_JTAG matches the manifest");
}

static void check_bits(const m4_snapshot_t *s, const m4_manifest_t *m,
                       m4_report_t *r)
{
    size_t before = r->count;
    size_t i;

    for (i = 0; i < M4_BIT_COUNT; i++) {
        char key[64];
        char code[64];
        int64_t want;
        const m4_fact_t *fact = &s->bits[i];

        snprintf(key, sizeof(key), "bit.%s", m4_bit_names[i]);
        if (!fact->ok) {
            snprintf(code, sizeof(code), "bit.%s.unreadable", m4_bit_names[i]);
            add(r, M4_FINDING_BLOCKED, code, "%s is unreadable", key);
            continue;
        }
        if (!expected(m, key, &want)) {
            continue;
        }
        if ((int64_t)fact->value != want) {
            snprintf(code, sizeof(code), "bit.%s.mismatch", m4_bit_names[i]);
            add(r, M4_FINDING_FAIL, code,
                "%s expected %" PRId64 ", read %" PRIu32, key, want,
                fact->value);
        }
    }

    area_pass(r, before, "protection.bits",
              "every checked WR_DIS, RD_DIS and download control bit matches");
}

static void check_keys(const m4_snapshot_t *s, const m4_manifest_t *m,
                       m4_report_t *r)
{
    size_t before = r->count;
    int k;

    for (k = 0; k < 6; k++) {
        char name[32];
        char code[64];
        int64_t want;
        const m4_fact_t *rd = &s->bits[M4_BIT_RD_DIS_BLOCK_KEY0 + k];
        bool readable;

        snprintf(name, sizeof(name), "key.%d.purpose", k);
        if (!fact_readable(&s->key_purpose[k], r, name)) {
            /* reported above */
        } else if (expected(m, name, &want) &&
                   (int64_t)s->key_purpose[k].value != want) {
            snprintf(code, sizeof(code), "key.%d.purpose.mismatch", k);
            add(r, M4_FINDING_FAIL, code,
                "%s expected %" PRId64 ", read %" PRIu32, name, want,
                s->key_purpose[k].value);
        }

        snprintf(name, sizeof(name), "key.%d.empty", k);
        if (!rd->ok) {
            /* The bit check already reports the unreadable protection bit. */
            continue;
        }
        readable = rd->value == 0;

        if (!expected(m, name, &want)) {
            continue;
        }
        if (!readable) {
            snprintf(code, sizeof(code), "key.%d.blank_unverifiable", k);
            add(r, M4_FINDING_BLOCKED, code,
                "%s cannot be verified: BLOCK_KEY%d is read-protected",
                name, k);
            continue;
        }

        if (!fact_readable(&s->key_read_ok[k], r, name)) {
            continue;
        }
        if (!fact_readable(&s->key_empty[k], r, name)) {
            continue;
        }
        if ((s->key_empty[k].value != 0) != (want != 0)) {
            snprintf(code, sizeof(code), "key.%d.empty.mismatch", k);
            add(r, M4_FINDING_FAIL, code,
                "%s expected %s, block reads %s", name,
                want ? "blank" : "programmed",
                s->key_empty[k].value ? "blank" : "programmed");
        }
    }

    area_pass(r, before, "key.allocation",
              "key purposes, protection and blank state match the manifest");
}

static void check_blocks(const m4_snapshot_t *s, const m4_manifest_t *m,
                         m4_report_t *r)
{
    size_t before = r->count;
    int i;

    for (i = 0; i < M4_BLOCK_COUNT; i++) {
        char name[48];
        char code[64];
        int64_t want;
        bool readable = true;

        if (i == M4_BLOCK_SYS_DATA2) {
            const m4_fact_t *rd = &s->bits[M4_BIT_RD_DIS_BLOCK_SYS_DATA2];

            if (!rd->ok) {
                continue;
            }
            readable = rd->value == 0;
        }

        snprintf(name, sizeof(name), "block.%s.empty", m4_block_names[i]);
        if (!expected(m, name, &want)) {
            continue;
        }
        if (!readable) {
            snprintf(code, sizeof(code), "block.%s.blank_unverifiable",
                     m4_block_names[i]);
            add(r, M4_FINDING_BLOCKED, code,
                "%s cannot be verified: the block is read-protected", name);
            continue;
        }
        if (!fact_readable(&s->block_read_ok[i], r, name)) {
            continue;
        }
        if (!fact_readable(&s->block_empty[i], r, name)) {
            continue;
        }
        if ((s->block_empty[i].value != 0) != (want != 0)) {
            snprintf(code, sizeof(code), "block.%s.empty.mismatch",
                     m4_block_names[i]);
            add(r, M4_FINDING_FAIL, code,
                "%s expected %s, block reads %s", name,
                want ? "blank" : "programmed",
                s->block_empty[i].value ? "blank" : "programmed");
        }
    }

    area_pass(r, before, "reserved.blocks",
              "BLOCK_USR_DATA, BLOCK_SYS_DATA2 and KEY5 match the manifest");
}

void m4_preflight_evaluate(const m4_snapshot_t *snapshot,
                           const m4_manifest_t *manifest,
                           m4_report_t *report)
{
    if (report == NULL) {
        return;
    }
    m4_report_init(report);

    if (snapshot == NULL || manifest == NULL) {
        add(report, M4_FINDING_BLOCKED, "input.null",
            "snapshot or manifest is missing");
        finalize(report);
        return;
    }

    if (!validate_manifest(manifest, report)) {
        finalize(report);
        return;
    }

    check_chip(snapshot, manifest, report);
    check_flash(snapshot, manifest, report);
    check_secure_version(snapshot, manifest, report);
    check_soft_jtag(snapshot, manifest, report);
    check_bits(snapshot, manifest, report);
    check_keys(snapshot, manifest, report);
    check_blocks(snapshot, manifest, report);

    finalize(report);
}

void m4_report_print(const m4_report_t *report, FILE *out)
{
    size_t i;

    if (report == NULL || out == NULL) {
        return;
    }
    for (i = 0; i < report->count; i++) {
        const m4_finding_t *item = &report->items[i];

        fprintf(out, "[%s] %s: %s\n", m4_finding_level_name(item->level),
                item->code, item->detail);
    }
    if (report->truncated) {
        fprintf(out, "[BLOCKED] report.truncated: more findings were suppressed\n");
    }
    fprintf(out, "RESULT %s after %zu finding%s\n", m4_verdict_name(report->verdict),
            report->count, report->count == 1 ? "" : "s");
}
