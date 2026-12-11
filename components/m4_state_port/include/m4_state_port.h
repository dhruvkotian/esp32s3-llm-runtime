// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 provisioning-state NVS port.
//
// This is the ESP-IDF mapping of the pure provisioning-state operations table.
// It stores the two 128-byte slots in one NVS namespace, seals them with
// K_state from the HMAC peripheral, and hashes them with mbedTLS SHA-256.
//
// Identity presence and the power-loss injection point stay caller-provided:
// the partition and qualification application own those, not the record port.
// The port reads no eFuse field, writes no flash and performs no irreversible
// operation.
//
// The port is compile-checked, not board-qualified. NVS, the HMAC peripheral
// and the state transition stay BLOCKED until the hardware qualification
// procedure passes on a sacrificial board.

#ifndef M4_STATE_PORT_H
#define M4_STATE_PORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nvs.h"

#include "m4_provisioning_state.h"

#ifdef __cplusplus
extern "C" {
#endif

#define M4_STATE_PORT_DEFAULT_NAMESPACE "m4state"
// K_state = HMAC-SHA256(D_ROOT, "m4/provisioning-state/v1"), section 6.2.3.
#define M4_STATE_PORT_KSTATE_DOMAIN "m4/provisioning-state/v1"
#define M4_STATE_PORT_KSTATE_DOMAIN_BYTES 24u
#define M4_STATE_PORT_HMAC_KEY 2
#define M4_STATE_PORT_KEY_BYTES 32u

typedef bool (*m4_state_port_identity_present_fn)(void *ctx);
typedef bool (*m4_state_port_identity_digest_fn)(
    void *ctx, uint8_t out[M4_STATE_IDENTITY_BYTES]);
typedef bool (*m4_state_port_power_lost_fn)(void *ctx, m4_state_point_t point);

typedef struct {
    // NVS namespace for the two slots. NULL selects the default.
    const char *namespace_name;
    m4_state_port_identity_present_fn identity_present;
    m4_state_port_identity_digest_fn identity_digest;
    m4_state_port_power_lost_fn power_lost;
    void *identity_ctx;
    void *power_ctx;
} m4_state_port_config_t;

typedef struct {
    nvs_handle_t handle;
    bool open;
    m4_state_port_config_t config;
    // One operations table per port so two ports never share a context.
    m4_state_ops_t ops;
} m4_state_port_t;

// Open the NVS namespace. The caller must call nvs_flash_init() first. Returns
// false when the namespace cannot be opened or the configuration is invalid.
bool m4_state_port_init(m4_state_port_t *port,
                        const m4_state_port_config_t *config);

// Close the namespace. Safe to call twice.
void m4_state_port_deinit(m4_state_port_t *port);

// The operations table. Valid after init and for the lifetime of the port.
const m4_state_ops_t *m4_state_port_ops(m4_state_port_t *port);

#ifdef __cplusplus
}
#endif

#endif
