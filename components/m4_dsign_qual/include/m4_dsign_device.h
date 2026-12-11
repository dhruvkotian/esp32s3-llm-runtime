// SPDX-License-Identifier: GPL-3.0-only
// Qualification-only ESP32-S3 device adapter for the D_SIGN sequence.
//
// This file maps the operations table consumed by m4_dsign.c and
// m4_dsign_resume.c onto the ESP-IDF eFuse, DS, mbedTLS and partition APIs.
// It is deliberately not a second provisioning sequence: the state machine,
// the durable order and the section 13.6 decisions stay in the pure core.
//
// The adapter is a hardware-qualification deliverable. Every irreversible
// operation is disabled by default and requires both a build with
// M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE=1 and a call to
// m4_dsign_device_authorize() with a non-zero 32-byte token. With either
// condition false, every irreversible operation returns false before it
// reaches an eFuse or partition write. That is the interlock that keeps a
// normal build and an unauthorised run from burning a board. The only public
// entry points to the sequence, m4_dsign_device_run() and
// m4_dsign_device_resume(), also return BLOCKED before the core sees a
// disarmed device.
//
// Storage of the authenticated dsign_pending, dsign_fault, keys_ready and
// public-key records is injected through m4_dsign_device_store_t. The
// qualification firmware supplies the NVS/HMAC backend. This file only calls
// the store; it does not invent a second state format.

#ifndef M4_DSIGN_DEVICE_H
#define M4_DSIGN_DEVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_partition.h"

#include "m4_dsign.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE
#define M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE 0
#endif

#define M4_DSIGN_DEVICE_PEM_MAX 800u

// Authenticated state store. Every read and write is the caller's
// responsibility to seal and verify. The adapter treats a false return as a
// failed operation; it never falls back to an unauthenticated record.
typedef struct {
    void *ctx;

    // dsign_pending. read returns false when the record is absent or
    // unreadable. verify must authenticate the record it returned.
    bool (*read_pending)(void *ctx, m4_dsign_pending_t *pending);
    bool (*verify_pending)(void *ctx, const m4_dsign_pending_t *pending);
    bool (*write_pending)(void *ctx, const m4_dsign_pending_t *pending,
                          const uint8_t *public_pem, size_t public_pem_len);

    // dsign_fault. read returns true only for an authenticated terminal fault.
    bool (*read_fault)(void *ctx);
    bool (*write_fault)(void *ctx, const m4_dsign_result_t *result);

    // keys_ready. read returns true only for an authenticated completed
    // identity. write must clear dsign_pending in the same authenticated
    // update.
    bool (*read_keys_ready)(void *ctx);
    bool (*write_keys_ready)(void *ctx, const m4_dsign_pending_t *pending);

    // The exact public PEM whose SHA-256 is in the pending record. It is
    // public material and is kept so a resume can verify the self-test.
    bool (*read_public_pem)(void *ctx, uint8_t *out, size_t cap, size_t *len);

    // Authenticated state chain and the independent D_UNWRAP seal.
    bool (*next_state_chain)(void *ctx, uint32_t *counter,
                             uint8_t prev_hash[M4_DSIGN_HASH_BYTES]);
    bool (*state_is_production_active)(void *ctx);
    bool (*seal_unwrap)(void *ctx);
} m4_dsign_device_store_t;

typedef struct {
    // Injected authenticated state store.
    m4_dsign_device_store_t store;

    // The exact m4ds partition. It must be data/undefined, label "m4ds",
    // exactly 4096 bytes, encrypted and not read-only. m4_dsign_device_init()
    // rejects any other partition; every read and write re-checks the identity.
    const esp_partition_t *partition;

    // Interlock. Both this flag and M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE must be
    // true before an eFuse or partition write is attempted.
    bool irreversible_authorized;

    // Private: the active RSA context and the public PEM built from it.
    void *key_impl;
    uint8_t public_pem[M4_DSIGN_DEVICE_PEM_MAX];
    size_t public_pem_len;
} m4_dsign_device_t;

// Validate the store and partition. Does not authorize any write.
esp_err_t m4_dsign_device_init(m4_dsign_device_t *device,
                               const m4_dsign_device_store_t *store,
                               const esp_partition_t *partition);

// Arm the irreversible interlock for one qualification run. The build must
// also define M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE=1. The token is a local
// two-step interlock, not a station authentication; the qualification app must
// verify the signed per-step authorization before it calls this function.
esp_err_t m4_dsign_device_authorize(m4_dsign_device_t *device,
                                    const uint8_t token[32]);

// True only when both the build macro and the per-run token allow an
// irreversible operation. Resume must not be called unless this is true: a
// refused ds_sign is indistinguishable from a failed self-test in the core and
// would quarantine a healthy board.
bool m4_dsign_device_authorized(const m4_dsign_device_t *device);

// Classify a disarmed device as BLOCKED before the core sees it. Returns true
// and fills no result when the interlock is armed. When it is disarmed the
// function returns false and writes status BLOCKED, failed_step PRECONDITION,
// policy NONE and a reason. The guarded entry points call this first; a caller
// that uses them does not call it directly, because inside the core a refused
// operation is a FAIL and a failed self-test quarantines the board.
bool m4_dsign_device_preflight(const m4_dsign_device_t *device,
                               m4_dsign_result_t *result);

// The only entry points that can reach an adapter side effect. Both call
// m4_dsign_device_preflight() first. A disarmed device returns BLOCKED without
// calling the core, so a refused operation is never mistaken for a failed
// self-test. The operations tables are private: there is no public way to
// build them and call the core around the preflight.
//
// Entropy ownership: these entry points open and close the internal entropy
// source around the run. bootloader_random_enable() is not reference counted.
// A caller must not wrap either call in another enable/disable pair, and must
// not have RF, ADC or I2S active when the call starts. The source is disabled
// before control returns.
m4_dsign_status_t m4_dsign_device_run(
    m4_dsign_device_t *device, const uint8_t device_mac[M4_DSIGN_MAC_BYTES],
    m4_dsign_result_t *result);
m4_dsign_status_t m4_dsign_device_resume(
    m4_dsign_device_t *device, const uint8_t device_mac[M4_DSIGN_MAC_BYTES],
    m4_dsign_result_t *result);

// Disarm the interlock and wipe the adapter's private key material.
void m4_dsign_device_disarm(m4_dsign_device_t *device);

#ifdef __cplusplus
}
#endif

#endif
