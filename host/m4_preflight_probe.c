// SPDX-License-Identifier: GPL-3.0-only
// Host fixture matrix for the M4-I1 read-only preflight.
//
// The probe links only the pure parser and evaluator. It cannot touch eFuse
// hardware, so every row exercises the same decision code the device runs.
// check_m4_preflight.sh additionally scans the preflight sources for write
// APIs and checks the shipped factory manifest against the schema defaults.
//
// Usage:
//   m4_preflight_probe
//   m4_preflight_probe --emit-manifest
//   m4_preflight_probe --check-manifest <path>

#include "m4_preflight.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks;
static int fails;

static void ok(const char *name)
{
    checks++;
    printf("PASS  %s\n", name);
}

static void bad(const char *name, const m4_report_t *report)
{
    checks++;
    fails++;
    printf("FAIL  %s\n", name);
    if (report != NULL) {
        m4_report_print(report, stdout);
    }
}

static m4_fact_t F(uint32_t value)
{
    m4_fact_t f;

    f.ok = true;
    f.value = value;
    return f;
}

static m4_fact_t U(void)
{
    m4_fact_t f;

    f.ok = false;
    f.value = 0;
    return f;
}

static int64_t default_of(const char *name)
{
    size_t i;

    for (i = 0; i < m4_manifest_field_count; i++) {
        if (strcmp(m4_manifest_fields[i].name, name) == 0) {
            return m4_manifest_fields[i].def;
        }
    }
    fprintf(stderr, "no schema default for %s\n", name);
    exit(2);
}

static bool load_default_manifest(m4_manifest_t *manifest)
{
    char buf[8192];
    size_t needed = 0;
    char err[128];

    if (!m4_manifest_emit_defaults(buf, sizeof(buf), &needed)) {
        fprintf(stderr, "default manifest does not fit\n");
        return false;
    }
    if (!m4_manifest_parse(manifest, buf, needed, err, sizeof(err))) {
        fprintf(stderr, "default manifest does not parse: %s\n", err);
        return false;
    }
    return true;
}

static m4_snapshot_t base_snapshot(void)
{
    m4_snapshot_t s;
    char name[64];
    int i;

    memset(&s, 0, sizeof(s));

    s.chip_model = F((uint32_t)default_of("chip.model"));
    s.chip_rev_major = F((uint32_t)default_of("chip.revision_major"));
    s.chip_rev_minor = F((uint32_t)default_of("chip.revision_minor"));
    s.wafer_major = F((uint32_t)default_of("chip.wafer_major"));
    s.wafer_minor = F((uint32_t)default_of("chip.wafer_minor"));
    s.blk_major = F((uint32_t)default_of("chip.blk_major"));
    s.blk_minor = F((uint32_t)default_of("chip.blk_minor"));

    s.flash_size = F((uint32_t)default_of("flash.size_bytes"));
    s.flash_crypt_cnt = F((uint32_t)default_of("flash.spi_boot_crypt_cnt"));
    s.flash_enc_enabled = F(0);

    s.secure_version = F((uint32_t)default_of("efuse.secure_version"));
    s.soft_dis_jtag = F((uint32_t)default_of("efuse.soft_dis_jtag"));

    for (i = 0; i < M4_BIT_COUNT; i++) {
        snprintf(name, sizeof(name), "bit.%s", m4_bit_names[i]);
        s.bits[i] = F((uint32_t)default_of(name));
    }

    for (i = 0; i < 6; i++) {
        /* Fixed defaults in m4_manifest_emit_defaults(). */
        s.key_purpose[i] = F(0);
        s.key_read_ok[i] = F(1);
        s.key_empty[i] = F(1);
    }

    for (i = 0; i < M4_BLOCK_COUNT; i++) {
        s.block_read_ok[i] = F(1);
        s.block_empty[i] = F(1);
    }

    return s;
}

static bool has_code(const m4_report_t *report, const char *code)
{
    size_t i;

    for (i = 0; i < report->count; i++) {
        if (strcmp(report->items[i].code, code) == 0) {
            return true;
        }
    }
    return false;
}

static void expect(const char *name, m4_snapshot_t *snapshot,
                   m4_manifest_t *manifest, m4_verdict_t verdict,
                   const char *code)
{
    m4_report_t report;

    m4_preflight_evaluate(snapshot, manifest, &report);
    if (report.verdict == verdict && (code == NULL || has_code(&report, code))) {
        ok(name);
    } else {
        printf("      expected %s%s%s, got %s\n", m4_verdict_name(verdict),
               code != NULL ? " with " : "", code != NULL ? code : "",
               m4_verdict_name(report.verdict));
        bad(name, &report);
    }
}

static void manifest_set(m4_manifest_t *m, const char *name, int64_t value)
{
    size_t i;

    for (i = 0; i < m->count; i++) {
        if (strcmp(m->entries[i].name, name) == 0) {
            m->entries[i].value = value;
            return;
        }
    }
    snprintf(m->entries[m->count].name,
             sizeof(m->entries[m->count].name), "%s", name);
    m->entries[m->count].value = value;
    m->count++;
}

static void manifest_del(m4_manifest_t *m, const char *name)
{
    size_t i;

    for (i = 0; i < m->count; i++) {
        if (strcmp(m->entries[i].name, name) == 0) {
            memmove(&m->entries[i], &m->entries[i + 1],
                    (m->count - i - 1) * sizeof(m->entries[0]));
            m->count--;
            return;
        }
    }
}

static void test_blank_compatible(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    if (!load_default_manifest(&m)) {
        bad("blank_compatible", NULL);
        return;
    }
    expect("blank_compatible", &s, &m, M4_VERDICT_PASS, "chip.identity");
}

static void test_provisionable_dev_board(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;
    static const uint8_t mac[6] = {0x3c, 0xdc, 0x75, 0x6f, 0x09, 0xac};

    if (!load_default_manifest(&m)) {
        bad("provisionable_dev_board", NULL);
        return;
    }
    memcpy(s.mac, mac, sizeof(mac));
    s.mac_ok = true;
    expect("provisionable_dev_board", &s, &m, M4_VERDICT_PASS,
           "reserved.blocks");
}

static void test_unexpected_key_purpose(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.key_purpose[3] = F(7);
    expect("unexpected_key_purpose", &s, &m, M4_VERDICT_FAIL,
           "key.3.purpose.mismatch");
}

static void test_unexpected_read_protection(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.bits[M4_BIT_RD_DIS_BLOCK_KEY1] = F(1);
    s.key_read_ok[1] = U();
    s.key_empty[1] = U();
    expect("unexpected_read_protection", &s, &m, M4_VERDICT_FAIL,
           "bit.RD_DIS_BLOCK_KEY1.mismatch");
}

static void test_unexpected_write_protection(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.bits[M4_BIT_WR_DIS_BLOCK_KEY1] = F(1);
    expect("unexpected_write_protection", &s, &m, M4_VERDICT_FAIL,
           "bit.WR_DIS_BLOCK_KEY1.mismatch");
}

static void test_non_prefix_secure_version(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.secure_version = F(0x0005);
    expect("non_prefix_secure_version", &s, &m, M4_VERDICT_FAIL,
           "secure_version.non_prefix");
}

static void test_partial_high_bit(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.secure_version = F(0x8000);
    expect("secure_version_high_bit_only", &s, &m, M4_VERDICT_FAIL,
           "secure_version.non_prefix");
}

static void test_unsupported_target(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.chip_model = F(1);
    expect("unsupported_target", &s, &m, M4_VERDICT_BLOCKED, "chip.target");
}

static void test_unsupported_revision(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.chip_rev_major = F(0);
    s.chip_rev_minor = F(9);
    expect("unsupported_revision", &s, &m, M4_VERDICT_BLOCKED,
           "chip.revision_unsupported");
}

static void test_wrong_revision(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.chip_rev_minor = F(1);
    expect("wrong_revision", &s, &m, M4_VERDICT_FAIL,
           "chip.revision_minor.mismatch");
}

static void test_reserved_block_contents(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.block_empty[M4_BLOCK_SYS_DATA2] = F(0);
    expect("reserved_block_contents", &s, &m, M4_VERDICT_FAIL,
           "block.BLOCK_SYS_DATA2.empty.mismatch");
}

static void test_usr_data_contents(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.block_empty[M4_BLOCK_USR_DATA] = F(0);
    expect("usr_data_contents", &s, &m, M4_VERDICT_FAIL,
           "block.BLOCK_USR_DATA.empty.mismatch");
}

static void test_key5_preexisting(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.key_empty[5] = F(0);
    expect("key5_preexisting", &s, &m, M4_VERDICT_FAIL,
           "key.5.empty.mismatch");
}

static void test_unexpected_download_burn(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.bits[M4_BIT_DIS_DOWNLOAD_MODE] = F(1);
    expect("unexpected_download_burn", &s, &m, M4_VERDICT_FAIL,
           "bit.DIS_DOWNLOAD_MODE.mismatch");
}

static void test_unexpected_secure_version_wr_dis(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.bits[M4_BIT_WR_DIS_SECURE_VERSION] = F(1);
    expect("unexpected_secure_version_wr_dis", &s, &m, M4_VERDICT_FAIL,
           "bit.WR_DIS_SECURE_VERSION.mismatch");
}

static void test_unreadable_secure_version(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.secure_version = U();
    expect("unreadable_secure_version", &s, &m, M4_VERDICT_BLOCKED,
           "hardware.unreadable");
}

static void test_unreadable_bit(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.bits[M4_BIT_DIS_PAD_JTAG] = U();
    expect("unreadable_protection_bit", &s, &m, M4_VERDICT_BLOCKED,
           "bit.DIS_PAD_JTAG.unreadable");
}

static void test_unreadable_key_block(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.key_read_ok[5] = U();
    expect("unreadable_key_block", &s, &m, M4_VERDICT_BLOCKED,
           "hardware.unreadable");
}

static void test_protected_is_not_blank(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    manifest_set(&m, "bit.RD_DIS_BLOCK_KEY1", 1);
    manifest_set(&m, "key.1.empty", 1);
    s.bits[M4_BIT_RD_DIS_BLOCK_KEY1] = F(1);
    /* Simulate a naive read that returns zeros for a protected block. */
    s.key_read_ok[1] = F(1);
    s.key_empty[1] = F(1);
    expect("protected_is_not_blank", &s, &m, M4_VERDICT_BLOCKED,
           "key.1.blank_unverifiable");
}

static void test_protected_sys_data2(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    manifest_set(&m, "bit.RD_DIS_BLOCK_SYS_DATA2", 1);
    s.bits[M4_BIT_RD_DIS_BLOCK_SYS_DATA2] = F(1);
    s.block_read_ok[M4_BLOCK_SYS_DATA2] = F(1);
    s.block_empty[M4_BLOCK_SYS_DATA2] = F(1);
    expect("protected_sys_data2_is_not_blank", &s, &m, M4_VERDICT_BLOCKED,
           "block.BLOCK_SYS_DATA2.blank_unverifiable");
}

static void test_flash_size_mismatch(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.flash_size = F(8u << 20);
    expect("flash_size_mismatch", &s, &m, M4_VERDICT_FAIL,
           "flash.size.mismatch");
}

static void test_flash_crypt_cnt_mismatch(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.flash_crypt_cnt = F(1);
    s.flash_enc_enabled = F(1);
    expect("flash_crypt_cnt_mismatch", &s, &m, M4_VERDICT_FAIL,
           "flash.spi_boot_crypt_cnt.mismatch");
}

static void test_flash_encryption_inconsistent(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    s.flash_crypt_cnt = F(7);
    s.flash_enc_enabled = F(0);
    expect("flash_encryption_inconsistent", &s, &m, M4_VERDICT_FAIL,
           "flash.encryption_inconsistent");
}

static void test_manifest_missing(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    manifest_del(&m, "bit.DIS_DOWNLOAD_MODE");
    expect("manifest_missing", &s, &m, M4_VERDICT_BLOCKED, "manifest.missing");
}

static void test_manifest_unknown(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    manifest_set(&m, "bit.NOT_A_FIELD", 0);
    expect("manifest_unknown", &s, &m, M4_VERDICT_BLOCKED, "manifest.unknown");
}

static void test_manifest_version(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    manifest_set(&m, "manifest_version", 2);
    expect("manifest_version", &s, &m, M4_VERDICT_BLOCKED, "manifest.range");
}

static void test_manifest_duplicate(void)
{
    m4_manifest_t m;
    char err[128];
    const char *text = "manifest_version = 1\nmanifest_version = 1\n";

    checks++;
    if (m4_manifest_parse(&m, text, strlen(text), err, sizeof(err))) {
        fails++;
        printf("FAIL  manifest_duplicate: duplicate accepted\n");
    } else {
        printf("PASS  manifest_duplicate\n");
    }
}

static void test_terminal_generation(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    load_default_manifest(&m);
    manifest_set(&m, "efuse.secure_version", 0xffff);
    s.secure_version = F(0xffff);
    expect("terminal_generation", &s, &m, M4_VERDICT_PASS,
           "secure_version.anchor");
}

static void test_roundtrip(void)
{
    m4_snapshot_t s = base_snapshot();
    m4_manifest_t m;

    if (!load_default_manifest(&m)) {
        bad("manifest_roundtrip", NULL);
        return;
    }
    expect("manifest_roundtrip", &s, &m, M4_VERDICT_PASS, NULL);
}

static int check_manifest_file(const char *path)
{
    char buf[8192];
    FILE *fp = fopen(path, "rb");
    size_t n;
    m4_manifest_t m;
    char err[128];
    m4_snapshot_t s;
    m4_report_t report;

    if (fp == NULL) {
        fprintf(stderr, "cannot open %s\n", path);
        return 1;
    }
    n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';

    if (!m4_manifest_parse(&m, buf, n, err, sizeof(err))) {
        fprintf(stderr, "%s: %s\n", path, err);
        return 1;
    }

    s = base_snapshot();
    m4_preflight_evaluate(&s, &m, &report);
    if (report.verdict != M4_VERDICT_PASS) {
        printf("%s does not match the schema defaults:\n", path);
        m4_report_print(&report, stdout);
        return 1;
    }
    printf("%s matches manifest_version 1 defaults (%zu entries)\n", path,
           m.count);
    return 0;
}

static int emit_manifest(void)
{
    char buf[8192];
    size_t needed = 0;

    if (!m4_manifest_emit_defaults(buf, sizeof(buf), &needed)) {
        fprintf(stderr, "manifest does not fit\n");
        return 1;
    }
    fwrite(buf, 1, needed, stdout);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--emit-manifest") == 0) {
        return emit_manifest();
    }
    if (argc == 3 && strcmp(argv[1], "--check-manifest") == 0) {
        return check_manifest_file(argv[2]);
    }
    if (argc != 1) {
        fprintf(stderr, "usage: %s [--emit-manifest | --check-manifest PATH]\n",
                argv[0]);
        return 2;
    }

    printf("M4-I1 read-only preflight host fixture matrix\n");
    printf("supported silicon: %s\n\n", m4_preflight_supported_silicon());

    test_blank_compatible();
    test_provisionable_dev_board();
    test_unexpected_key_purpose();
    test_unexpected_read_protection();
    test_unexpected_write_protection();
    test_non_prefix_secure_version();
    test_partial_high_bit();
    test_unsupported_target();
    test_unsupported_revision();
    test_wrong_revision();
    test_reserved_block_contents();
    test_usr_data_contents();
    test_key5_preexisting();
    test_unexpected_download_burn();
    test_unexpected_secure_version_wr_dis();
    test_unreadable_secure_version();
    test_unreadable_bit();
    test_unreadable_key_block();
    test_protected_is_not_blank();
    test_protected_sys_data2();
    test_flash_size_mismatch();
    test_flash_crypt_cnt_mismatch();
    test_flash_encryption_inconsistent();
    test_manifest_missing();
    test_manifest_unknown();
    test_manifest_version();
    test_manifest_duplicate();
    test_terminal_generation();
    test_roundtrip();

    printf("\n%d checks, %d failures\n", checks, fails);
    return fails == 0 ? 0 : 1;
}
