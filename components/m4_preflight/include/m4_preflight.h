// SPDX-License-Identifier: GPL-3.0-only
// M4-I1 read-only eFuse preflight.
//
// This header and the evaluator are platform independent. The ESP32-S3 capture
// layer in m4_preflight_s3.c fills a snapshot from read-only APIs; the
// evaluator compares it with the frozen factory manifest and produces
// PASS/FAIL/BLOCKED findings.
//
// There is no write path here and no eFuse write hook in the snapshot. The
// component deliberately does not depend on a provisioning component. See
// docs/M4-PROVISIONING.md section 6.2.1 for the source of every expectation.

#ifndef M4_PREFLIGHT_H
#define M4_PREFLIGHT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "m4_preflight_facts.h"
#include "m4_preflight_manifest.h"

#define M4_MAX_FINDINGS 64
#define M4_FINDING_CODE_MAX 48
#define M4_FINDING_DETAIL_MAX 112

// A captured fact. ok is false when the read failed or was deliberately not
// attempted because the block is read-protected. A fact with ok == false is
// never interpreted as a zero value.
typedef struct {
    bool ok;
    uint32_t value;
} m4_fact_t;

typedef struct {
    m4_fact_t chip_model;
    m4_fact_t chip_rev_major;
    m4_fact_t chip_rev_minor;
    m4_fact_t wafer_major;
    m4_fact_t wafer_minor;
    m4_fact_t blk_major;
    m4_fact_t blk_minor;

    bool mac_ok;
    uint8_t mac[6];

    m4_fact_t flash_size;
    m4_fact_t flash_crypt_cnt;
    m4_fact_t flash_enc_enabled;

    m4_fact_t secure_version;
    m4_fact_t soft_dis_jtag;

    m4_fact_t bits[M4_BIT_COUNT];

    m4_fact_t key_purpose[6];
    m4_fact_t key_read_ok[6];
    m4_fact_t key_empty[6];

    m4_fact_t block_read_ok[M4_BLOCK_COUNT];
    m4_fact_t block_empty[M4_BLOCK_COUNT];
} m4_snapshot_t;

typedef enum {
    M4_FINDING_PASS = 0,
    M4_FINDING_SKIPPED,
    M4_FINDING_FAIL,
    M4_FINDING_BLOCKED
} m4_finding_level_t;

typedef enum {
    M4_VERDICT_PASS = 0,
    M4_VERDICT_SKIPPED,
    M4_VERDICT_FAIL,
    M4_VERDICT_BLOCKED
} m4_verdict_t;

typedef struct {
    m4_finding_level_t level;
    char code[M4_FINDING_CODE_MAX];
    char detail[M4_FINDING_DETAIL_MAX];
} m4_finding_t;

typedef struct {
    m4_verdict_t verdict;
    size_t count;
    bool truncated;
    m4_finding_t items[M4_MAX_FINDINGS];
} m4_report_t;
// The report is about 10 KiB. Place it in static storage on small-stack
// embedded targets; the evaluator itself uses very little stack.

void m4_report_init(m4_report_t *report);

void m4_preflight_evaluate(const m4_snapshot_t *snapshot,
                           const m4_manifest_t *manifest,
                           m4_report_t *report);

void m4_report_print(const m4_report_t *report, FILE *out);

const char *m4_verdict_name(m4_verdict_t verdict);
const char *m4_finding_level_name(m4_finding_level_t level);

// ESP-IDF only. Fills every field and never writes an eFuse. Defined in
// m4_preflight_s3.c, which is not compiled by the host tests.
void m4_preflight_capture(m4_snapshot_t *snapshot);

// Returns a short description of the supported silicon range.
const char *m4_preflight_supported_silicon(void);

#endif
