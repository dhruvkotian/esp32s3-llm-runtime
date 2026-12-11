// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 read-only OTA observation port.
//
// The selection and anti-rollback rules live in the pure m4_ota_model.c core.
// This file only translates the live partition table, otadata and app
// descriptors into the model's bank. It is deliberately read-only: no flash
// write, no boot partition selection, no mark-valid and no eFuse access.

#include "m4_ota_port.h"

#if !defined(ESP_PLATFORM)
#error "m4_ota_port.c is an ESP-IDF only source"
#endif

#include <stddef.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_flash_partitions.h"
#include "esp_image_format.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"

_Static_assert((unsigned)M4_OTA_IMG_NEW == (unsigned)ESP_OTA_IMG_NEW,
               "the model mirrors the IDF NEW state");
_Static_assert((unsigned)M4_OTA_IMG_PENDING_VERIFY ==
                   (unsigned)ESP_OTA_IMG_PENDING_VERIFY,
               "the model mirrors the IDF PENDING_VERIFY state");
_Static_assert((unsigned)M4_OTA_IMG_VALID == (unsigned)ESP_OTA_IMG_VALID,
               "the model mirrors the IDF VALID state");
_Static_assert((unsigned)M4_OTA_IMG_INVALID == (unsigned)ESP_OTA_IMG_INVALID,
               "the model mirrors the IDF INVALID state");
_Static_assert((unsigned)M4_OTA_IMG_ABORTED == (unsigned)ESP_OTA_IMG_ABORTED,
               "the model mirrors the IDF ABORTED state");

#define M4_OTA_PORT_OTADATA_ENTRIES 2u
// ESP-IDF keeps the two otadata entries in separate 4 KiB sectors. The
// bootloader reads entry 0 at offset 0 and entry 1 at SPI_SEC_SIZE (0x1000),
// not at offset 32. The host fake mirrors this layout.
#define M4_OTA_PORT_OTADATA_SECTOR_BYTES 0x1000u

static const esp_partition_subtype_t APP_SUBTYPES[M4_OTA_SLOTS] = {
    ESP_PARTITION_SUBTYPE_APP_OTA_0,
    ESP_PARTITION_SUBTYPE_APP_OTA_1,
};

m4_ota_img_state_t m4_ota_port_map_state(uint32_t ota_state)
{
    switch (ota_state) {
    case ESP_OTA_IMG_NEW:
        return M4_OTA_IMG_NEW;
    case ESP_OTA_IMG_PENDING_VERIFY:
        return M4_OTA_IMG_PENDING_VERIFY;
    case ESP_OTA_IMG_VALID:
        return M4_OTA_IMG_VALID;
    case ESP_OTA_IMG_INVALID:
        return M4_OTA_IMG_INVALID;
    case ESP_OTA_IMG_ABORTED:
        return M4_OTA_IMG_ABORTED;
    default:
        return M4_OTA_IMG_UNDEFINED;
    }
}

static bool read_otadata(esp_ota_select_entry_t entries[M4_OTA_PORT_OTADATA_ENTRIES])
{
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL);
    if (part == NULL ||
        part->size <
            M4_OTA_PORT_OTADATA_SECTOR_BYTES * M4_OTA_PORT_OTADATA_ENTRIES) {
        return false;
    }

    for (unsigned i = 0; i < M4_OTA_PORT_OTADATA_ENTRIES; i++) {
        esp_err_t rc = esp_partition_read(
            part, i * M4_OTA_PORT_OTADATA_SECTOR_BYTES, &entries[i],
            sizeof(entries[i]));
        if (rc != ESP_OK) {
            memset(entries, 0, sizeof(*entries) * M4_OTA_PORT_OTADATA_ENTRIES);
            return false;
        }
    }
    return true;
}

static bool slot_desc(const esp_partition_t *part, esp_app_desc_t *desc)
{
    if (part == NULL) {
        return false;
    }
    esp_app_desc_t local;
    memset(&local, 0, sizeof(local));
    if (esp_ota_get_partition_description(part, &local) != ESP_OK) {
        return false;
    }
    if (local.magic_word != ESP_APP_DESC_MAGIC_WORD) {
        return false;
    }
    *desc = local;
    return true;
}

static bool slot_image_ok(const esp_partition_t *part)
{
    if (part == NULL) {
        return false;
    }
    esp_partition_pos_t pos = {
        .offset = part->address,
        .size = part->size,
    };
    esp_image_metadata_t meta;
    memset(&meta, 0, sizeof(meta));
    return esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &meta) == ESP_OK;
}

bool m4_ota_port_read_bank(m4_ota_bank_t *bank, unsigned generation)
{
    if (bank == NULL) {
        return false;
    }
    memset(bank, 0, sizeof(*bank));
    bank->generation = generation;

    esp_ota_select_entry_t entries[M4_OTA_PORT_OTADATA_ENTRIES];
    memset(entries, 0, sizeof(entries));
    bool have_otadata = read_otadata(entries);

    for (unsigned i = 0; i < M4_OTA_SLOTS; i++) {
        m4_ota_slot_t *slot = &bank->slot[i];
        const esp_partition_t *part = esp_partition_find_first(
            ESP_PARTITION_TYPE_APP, APP_SUBTYPES[i], NULL);

        slot->present = part != NULL;
        slot->ota_seq = UINT32_MAX;
        slot->ota_state = M4_OTA_IMG_UNDEFINED;
        slot->crc_ok = false;

        if (have_otadata) {
            const esp_ota_select_entry_t *entry = &entries[i];
            slot->ota_seq = entry->ota_seq;
            slot->ota_state = m4_ota_port_map_state(entry->ota_state);
            slot->crc_ok =
                entry->ota_seq != UINT32_MAX &&
                entry->crc == esp_rom_crc32_le(UINT32_MAX,
                                               (const uint8_t *)&entry->ota_seq,
                                               sizeof(entry->ota_seq));
        }

        if (part == NULL) {
            continue;
        }
        esp_app_desc_t desc;
        if (slot_desc(part, &desc)) {
            slot->desc_ok = true;
            slot->secure_version = (uint16_t)desc.secure_version;
            slot->image_ok = slot_image_ok(part);
        }
    }

    memset(entries, 0, sizeof(entries));
    return true;
}

int m4_ota_port_active_slot(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running == NULL) {
        return M4_OTA_NO_SLOT;
    }
    for (unsigned i = 0; i < M4_OTA_SLOTS; i++) {
        if (running->subtype == APP_SUBTYPES[i]) {
            return (int)i;
        }
    }
    if (running->subtype == ESP_PARTITION_SUBTYPE_APP_FACTORY) {
        return M4_OTA_FACTORY_INDEX;
    }
    return M4_OTA_NO_SLOT;
}
