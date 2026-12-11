// SPDX-License-Identifier: GPL-3.0-only
// Compile-only entry point for the read-only OTA observation port.
//
// The build links the port against the pure OTA model and checks the state
// mapping at compile time. It never reads a partition, never verifies an image
// and never selects a boot slot, so a compile-check image that is accidentally
// flashed observes nothing and changes nothing.

#include <stdbool.h>
#include <stddef.h>

#include "m4_ota_model.h"
#include "m4_ota_port.h"

#if !defined(ESP_PLATFORM)
#error "the OTA port compile check requires ESP-IDF"
#endif

_Static_assert(M4_OTA_SLOTS == 2u, "the port must read two OTA slots");
_Static_assert((int)M4_OTA_FACTORY_INDEX == -1, "the factory index must be -1");
_Static_assert((int)M4_OTA_NO_SLOT == -1, "the no-slot value must be -1");

static void require(bool condition)
{
    if (!condition) {
        __builtin_trap();
    }
}

void app_main(void)
{
    // The mapping is a pure switch over the otadata state value.
    require(m4_ota_port_map_state(0u) == M4_OTA_IMG_NEW);
    require(m4_ota_port_map_state(1u) == M4_OTA_IMG_PENDING_VERIFY);
    require(m4_ota_port_map_state(2u) == M4_OTA_IMG_VALID);
    require(m4_ota_port_map_state(3u) == M4_OTA_IMG_INVALID);
    require(m4_ota_port_map_state(4u) == M4_OTA_IMG_ABORTED);
    require(m4_ota_port_map_state(0xFFFFFFFFu) == M4_OTA_IMG_UNDEFINED);
    require(m4_ota_port_map_state(99u) == M4_OTA_IMG_UNDEFINED);

    // The bank reader and the active-slot query stay unexercised. They are
    // referenced so the linker keeps them in the compile-check image.
    (void)&m4_ota_port_read_bank;
    (void)&m4_ota_port_active_slot;
}
