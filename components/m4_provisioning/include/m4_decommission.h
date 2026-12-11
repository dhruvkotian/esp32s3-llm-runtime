// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 KEY5 decommission planner.
//
// This module implements the decommission lifecycle from
// docs/M4-PROVISIONING.md section 5.4. It is pure: it reads no eFuse, writes
// no eFuse, erases no flash and calls no OTA API. The caller supplies a
// m4_key5_state_t observation and a m4_decom_caps_t capability record.
//
// The capability record is the disabled adapter. On the current hardware the
// physical KEY5 writer and the terminal advance are disabled, so the caller
// reports all three capabilities as false and the planner returns
// M4_DECOM_BLOCKED before any irreversible step. The same planner is exercised
// with the capabilities enabled in the host fixture so the full ceremony and
// its power-loss and retry rules are proven without a board.
//
// The marker is the 32-byte ASCII string M4DECOMMISSIONED repeated twice. The
// block is zero and writable at the factory, the purpose is locked to USER, and
// the marker is frozen by burning WR_DIS.BLOCK_KEY5 (bit 28). RD_DIS.BLOCK_KEY5
// (bit 37) must stay 0 so the marker is always readable.
//
// Fail-closed rules:
//   - any non-zero block, read error or set bit 28 means decommissioned;
//   - a marker written but not frozen needs the bit 28 burn;
//   - a zero block with bit 28 clear may be retried exactly once;
//   - a failed marker write and a failed freeze quarantine the device;
//   - a purpose that is not USER, or a purpose that is not write protected,
//     blocks the ceremony.

#ifndef M4_DECOMMISSION_H
#define M4_DECOMMISSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The decommission image carries SECURE_VERSION=16, the terminal generation.
#define M4_DECOM_TERMINAL_G 16u
#define M4_DECOM_MARKER_BYTES 32u
#define M4_DECOM_MARKER_HALF 16u

// eFuse bit numbers from the ESP32-S3 table. They are documented here so the
// planner can report which bits must be zero or must be burned; the planner
// never reads or writes them itself.
#define M4_DECOM_WR_DIS_BLOCK_KEY5_BIT 28u
#define M4_DECOM_RD_DIS_BLOCK_KEY5_BIT 37u
#define M4_DECOM_WR_DIS_PURPOSE5_BIT 13u

// The ordered residual erase list after the marker is frozen.
typedef enum {
    M4_DECOM_ERASE_KEYS = 0, // the m4keys partition (K_wrap material)
    M4_DECOM_ERASE_DS,       // the m4ds partition (D_UNWRAP parameters)
    M4_DECOM_ERASE_NVS,      // the NVS floor record
    M4_DECOM_ERASE_MODELS,   // the model packages
    M4_DECOM_ERASE_COUNT
} m4_decom_erase_t;

const char *m4_decom_erase_name(m4_decom_erase_t target);

// The capability record. This is the disabled adapter contract. A caller that
// cannot perform a step reports false and the planner refuses to plan past it.
typedef struct {
    bool key5_write;         // write the 32-byte marker with one batch write
    bool key5_freeze;        // burn and verify WR_DIS.BLOCK_KEY5 (bit 28)
    bool terminal_advance;   // advance SECURE_VERSION to 16
} m4_decom_caps_t;

// A read-only observation of KEY5 and its disable bits.
typedef struct {
    bool read_ok;            // false on any KEY5, WR_DIS or RD_DIS read error
    uint8_t data[M4_DECOM_MARKER_BYTES];
    bool wr_dis_set;         // WR_DIS.BLOCK_KEY5 (bit 28) is set
    bool rd_dis_set;         // RD_DIS.BLOCK_KEY5 (bit 37) is set
    bool purpose_user;       // KEY_PURPOSE_5 is USER (0)
    bool purpose_wr_protected; // WR_DIS.KEY_PURPOSE_5 (bit 13) is set
} m4_key5_state_t;

typedef enum {
    M4_KEY5_ABSENT = 0,   // readable, all zero, bit 28 clear: writable
    M4_KEY5_UNFROZEN,     // marker matches, bit 28 clear: freeze is missing
    M4_KEY5_MARKED,       // bit 28 set or marker frozen: decommissioned
    M4_KEY5_FOREIGN,      // non-zero data that is not the marker: treat as marked
    M4_KEY5_UNREADABLE    // read error or RD_DIS set: treat as marked
} m4_key5_class_t;

const char *m4_key5_class_name(m4_key5_class_t klass);

// The full planner input.
typedef struct {
    m4_key5_state_t key5;
    m4_decom_caps_t caps;
    uint16_t secure_version_raw;      // the raw 16-bit SECURE_VERSION field
    unsigned firmware_secure_version; // the running image's build value
    unsigned marker_attempts;         // completed marker write attempts
    unsigned freeze_attempts;         // completed WR_DIS burn attempts
    bool last_marker_write_failed;
    bool last_freeze_failed;
} m4_decom_input_t;

typedef enum {
    M4_DECOM_BLOCKED = 0,    // a precondition failed; touch nothing
    M4_DECOM_ALREADY,        // decommissioned; refuse every key operation
    M4_DECOM_ADVANCE,        // advance SECURE_VERSION to 16 first
    M4_DECOM_MARKER,         // write the 32-byte marker
    M4_DECOM_FREEZE,         // burn and verify WR_DIS.BLOCK_KEY5
    M4_DECOM_ERASE,          // erase the residual key, DS, NVS and model data
    M4_DECOM_QUARANTINE      // ambiguous marker state; scrap the device
} m4_decom_state_t;

const char *m4_decom_state_name(m4_decom_state_t state);

typedef struct {
    bool needs_advance;
    bool can_advance;
    unsigned target_g;
    uint16_t advance_mask;   // low bits that are still zero and must be set
} m4_decom_advance_t;

typedef struct {
    m4_decom_state_t state;
    m4_key5_class_t key5;
    m4_decom_advance_t advance;
    bool need_marker;
    bool need_freeze;
    bool need_erase;
    bool retry;              // this plan is the single allowed retry
    bool decommissioned;     // the marker is authoritative; refuse key ops
    bool quarantine;         // ambiguous; the device must be scrapped
    const char *why;
} m4_decom_plan_t;

// The canonical marker. The first 16 bytes are the ASCII string
// M4DECOMMISSIONED and the second 16 bytes repeat it.
void m4_decom_marker_bytes(uint8_t out[M4_DECOM_MARKER_BYTES]);

bool m4_decom_marker_matches(const uint8_t data[M4_DECOM_MARKER_BYTES]);
bool m4_decom_block_is_zero(const uint8_t data[M4_DECOM_MARKER_BYTES]);

// Classify a read-only KEY5 observation.
m4_key5_class_t m4_decom_classify(const m4_key5_state_t *key5);

// True only when the marker is absent and healthy, so the four protected
// operations (K_wrap derivation, D_UNWRAP unsealing, model loading and D_SIGN
// signing) may proceed. Every other class fails closed.
bool m4_decom_key_ops_permitted(const m4_key5_state_t *key5);

// Derive the terminal advance from the raw unary field. A prefix below 16 needs
// the missing high bits. A non-prefix value keeps its holes and must be
// completed to a full 16-bit prefix, exactly as the section 5.1 repair does.
// The advance never stages an NVS record and never requires a model at C(16).
void m4_decom_advance_plan(uint16_t secure_version_raw,
                           unsigned firmware_secure_version,
                           m4_decom_advance_t *plan);

// Build the ordered plan. Returns plan->state and fills every flag. The
// function is total: a NULL or inconsistent input yields M4_DECOM_BLOCKED.
m4_decom_state_t m4_decom_plan(const m4_decom_input_t *input,
                               m4_decom_plan_t *plan);

#ifdef __cplusplus
}
#endif

#endif
