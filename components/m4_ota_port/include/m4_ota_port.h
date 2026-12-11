// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 read-only OTA observation port.
//
// This is the ESP-IDF mapping that fills the pure m4_ota_model.c bank from the
// live partition table, otadata and app descriptors. It reads flash; it never
// writes flash, never selects a boot partition, never marks an image valid and
// never touches eFuse.
//
// The approved Option A transition stays in the pure model and stays BLOCKED.
// This port only observes, so a host gate can compile-check the read mapping
// without authorising a device transition.
//
// The port is compile-checked, not board-qualified. It proves nothing about a
// real otadata pair, a real app descriptor or a real anti-rollback value.

#ifndef M4_OTA_PORT_H
#define M4_OTA_PORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "m4_ota_model.h"

#ifdef __cplusplus
extern "C" {
#endif

// Read the two OTA slots and the otadata entries into `bank`. `generation` is
// the eFuse security generation the caller already read; it is copied into
// bank->generation and is not re-read here.
//
// Returns false when the partition table cannot be read. A missing slot is
// reported as present = false rather than as an error, because a factory-only
// image has no OTA slot.
bool m4_ota_port_read_bank(m4_ota_bank_t *bank, unsigned generation);

// The running slot index, or M4_OTA_FACTORY_INDEX when the running partition is
// the factory image, or M4_OTA_NO_SLOT when it cannot be determined.
int m4_ota_port_active_slot(void);

// Map an IDF otadata state to the model enum. Unknown values become
// M4_OTA_IMG_UNDEFINED.
m4_ota_img_state_t m4_ota_port_map_state(uint32_t ota_state);

#ifdef __cplusplus
}
#endif

#endif
