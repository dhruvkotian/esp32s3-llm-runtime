// SPDX-License-Identifier: GPL-3.0-only
// Compile-only entry point for the qualification D_SIGN adapter.
//
// The build must keep every irreversible operation disabled. This app calls
// only the two guarded entry points, which must refuse a disarmed device as
// BLOCKED before the pure core runs. It never reaches an eFuse, partition or
// DS operation.

#include <string.h>

#include "m4_dsign.h"
#include "m4_dsign_device.h"

#if M4_DSIGN_DEVICE_ALLOW_IRREVERSIBLE != 0
#error "the compile-check app must leave irreversible operations disabled"
#endif

static const uint8_t device_mac[M4_DSIGN_MAC_BYTES] = {0};

static void expect_blocked(m4_dsign_device_t *device)
{
    m4_dsign_result_t result;

    memset(&result, 0xFF, sizeof(result));
    if (m4_dsign_device_run(device, device_mac, &result) != M4_DSIGN_BLOCKED) {
        __builtin_trap();
    }
    if (result.status != M4_DSIGN_BLOCKED ||
        result.failed_step != M4_DSIGN_STEP_PRECONDITION ||
        result.policy != M4_DSIGN_POLICY_NONE) {
        __builtin_trap();
    }

    memset(&result, 0xFF, sizeof(result));
    if (m4_dsign_device_resume(device, device_mac, &result) !=
        M4_DSIGN_BLOCKED) {
        __builtin_trap();
    }
    if (result.status != M4_DSIGN_BLOCKED ||
        result.failed_step != M4_DSIGN_STEP_PRECONDITION ||
        result.policy != M4_DSIGN_POLICY_NONE) {
        __builtin_trap();
    }
}

void app_main(void)
{
    m4_dsign_device_t device;

    (void)m4_dsign_device_init(&device, (const m4_dsign_device_store_t *)0,
                               (const esp_partition_t *)0);

    // The interlock must report false until a token is presented, so the
    // guarded entry points refuse to start a run that would quarantine a
    // healthy board.
    if (m4_dsign_device_authorized(&device)) {
        __builtin_trap();
    }
    expect_blocked(&device);
}
