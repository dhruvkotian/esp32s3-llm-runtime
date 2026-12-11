// SPDX-License-Identifier: GPL-3.0-only
// Compile-only entry point for the provisioning-state NVS port.
//
// The build links the port against the pure state core and checks the fixed
// sizes at compile time. It never opens NVS, never derives K_state and never
// advances the state, so a compile-check image that is accidentally flashed
// touches no HMAC block and no stored record.

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "m4_provisioning_state.h"
#include "m4_state_port.h"

#if !defined(ESP_PLATFORM)
#error "the provisioning-state port compile check requires ESP-IDF"
#endif

_Static_assert(M4_STATE_RECORD_BYTES == 128u, "the record must be 128 bytes");
_Static_assert(M4_STATE_FIELDS_BYTES == 96u, "the HMAC must cover 96 bytes");
_Static_assert(M4_STATE_SLOTS == 2u, "the store must have two slots");
_Static_assert(M4_STATE_PORT_KEY_BYTES == 32u, "K_state must be 32 bytes");
_Static_assert(M4_STATE_PORT_KSTATE_DOMAIN_BYTES == 24u,
               "the K_state domain must be 24 bytes");

static void require(bool condition)
{
    if (!condition) {
        __builtin_trap();
    }
}

void app_main(void)
{
    // The port refuses a null argument and reports no operations before init.
    require(m4_state_port_ops(NULL) == NULL);

    m4_state_port_t unopened;
    memset(&unopened, 0, sizeof(unopened));
    require(m4_state_port_ops(&unopened) == NULL);
    m4_state_port_deinit(&unopened);
    m4_state_port_deinit(NULL);

    require(!m4_state_port_init(NULL, NULL));

    // A record seal is a pure function of the fields. The port's seal is not
    // called here because it needs the HMAC peripheral. The core encode and
    // decode round trip is safe without hardware.
    m4_state_record_t record;
    memset(&record, 0, sizeof(record));
    record.magic[0] = M4_STATE_MAGIC0;
    record.magic[1] = M4_STATE_MAGIC1;
    record.magic[2] = M4_STATE_MAGIC2;
    record.magic[3] = M4_STATE_MAGIC3;
    record.record_version = M4_STATE_RECORD_VERSION;
    record.state = (uint16_t)M4_STATE_KEYS_READY;
    record.flags = M4_STATE_FLAG_ACTIVE;
    record.counter = 1u;

    uint8_t bytes[M4_STATE_RECORD_BYTES];
    m4_state_record_encode(&record, bytes);
    m4_state_record_t decoded;
    m4_state_record_decode(bytes, &decoded);
    require(memcmp(&record, &decoded, sizeof(record)) == 0);

    // K_state derivation, NVS and the state transition are deliberately
    // absent. They stay BLOCKED until the hardware qualification procedure
    // passes.
}
