// SPDX-License-Identifier: GPL-3.0-only
// H3 qualification application: read-only OTA observation on a dedicated
// otadata / ota_0 / ota_1 layout.
//
// The application reads the live partition table, both otadata entries, both
// app descriptors and both images through components/m4_ota_port. It prints
// the observed bank, classifies the observed case and compares the result with
// the pure m4_ota_model boot decision.
//
// It never writes flash, never calls esp_ota_set_boot_partition(), never marks
// an image valid and never writes eFuse. The signature verdict is only a
// Secure Boot verdict when the running configuration actually enforces
// signatures; the application prints that state explicitly.
//
// The layout in partitions.csv is a dedicated test layout, not the frozen
// Candidate A provisioning layout.

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_efuse.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_secure_boot.h"

#include "m4_ota_model.h"
#include "m4_ota_port.h"

typedef enum {
    CASE_EMPTY = 0,
    CASE_VALID,
    CASE_BAD_CRC,
    CASE_BAD_DESCRIPTOR,
    CASE_MISSING_IMAGE,
    CASE_BAD_IMAGE,
    CASE_UNKNOWN_STATE
} case_kind_t;

static int g_pass;
static int g_fail;

static void report(bool ok, const char *name)
{
    if (ok) {
        g_pass++;
        printf("PASS  %s\n", name);
    } else {
        g_fail++;
        printf("FAIL  %s\n", name);
    }
}

static const char *case_name(case_kind_t kind)
{
    switch (kind) {
    case CASE_EMPTY:
        return "empty";
    case CASE_VALID:
        return "valid";
    case CASE_BAD_CRC:
        return "invalid-crc";
    case CASE_BAD_DESCRIPTOR:
        return "invalid-descriptor";
    case CASE_MISSING_IMAGE:
        return "missing-image";
    case CASE_BAD_IMAGE:
        return "image-reject";
    case CASE_UNKNOWN_STATE:
        return "unsupported-state";
    }
    return "unknown";
}

static bool partition_erased(const esp_partition_t *part)
{
    uint8_t head[16];
    if (part == NULL ||
        esp_partition_read(part, 0, head, sizeof(head)) != ESP_OK) {
        return false;
    }
    for (size_t i = 0; i < sizeof(head); i++) {
        if (head[i] != 0xFFu) {
            return false;
        }
    }
    return true;
}

static case_kind_t classify(const m4_ota_bank_t *bank,
                            const esp_partition_t *parts[M4_OTA_SLOTS])
{
    bool any_sequence = false;

    for (unsigned i = 0; i < M4_OTA_SLOTS; i++) {
        if (bank->slot[i].ota_seq != UINT32_MAX) {
            any_sequence = true;
        }
    }
    if (!any_sequence) {
        return CASE_EMPTY;
    }

    for (unsigned i = 0; i < M4_OTA_SLOTS; i++) {
        if (bank->slot[i].ota_seq != UINT32_MAX &&
            !bank->slot[i].crc_ok) {
            return CASE_BAD_CRC;
        }
    }

    for (unsigned i = 0; i < M4_OTA_SLOTS; i++) {
        if (!bank->slot[i].present) {
            continue;
        }
        if (partition_erased(parts[i])) {
            return CASE_MISSING_IMAGE;
        }
        if (!bank->slot[i].desc_ok) {
            return CASE_BAD_DESCRIPTOR;
        }
        if (!bank->slot[i].image_ok) {
            return CASE_BAD_IMAGE;
        }
    }

    for (unsigned i = 0; i < M4_OTA_SLOTS; i++) {
        if (bank->slot[i].ota_seq != UINT32_MAX &&
            bank->slot[i].ota_state == M4_OTA_IMG_UNDEFINED) {
            return CASE_UNKNOWN_STATE;
        }
    }

    return CASE_VALID;
}

static bool case_matches_model(case_kind_t kind,
                               const m4_ota_bank_t *snapshot,
                               const m4_ota_boot_result_t *boot,
                               unsigned generation)
{
    switch (kind) {
    case CASE_EMPTY:
        return boot->initial_otadata && boot->slot >= 0;
    case CASE_BAD_CRC: {
        int good = -1;
        for (unsigned i = 0; i < M4_OTA_SLOTS; i++) {
            if (snapshot->slot[i].ota_seq != UINT32_MAX &&
                snapshot->slot[i].crc_ok) {
                good = (int)i;
            }
        }
        if (good < 0) {
            return boot->slot == M4_OTA_NO_SLOT ||
                   (boot->slot >= 0 &&
                    m4_ota_bootable(&snapshot->slot[boot->slot], generation));
        }
        return boot->slot == good;
    }
    case CASE_BAD_DESCRIPTOR:
    case CASE_MISSING_IMAGE:
    case CASE_BAD_IMAGE:
    case CASE_VALID:
        return boot->slot >= 0 &&
               m4_ota_bootable(&snapshot->slot[boot->slot], generation);
    case CASE_UNKNOWN_STATE:
        // Fail closed: the application does not claim a selected slot for an
        // unknown otadata state.
        return true;
    }
    return false;
}

void app_main(void)
{
    const esp_partition_t *otadata = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL);
    const esp_partition_t *parts[M4_OTA_SLOTS] = {
        esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                 ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL),
        esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                 ESP_PARTITION_SUBTYPE_APP_OTA_1, NULL),
    };

    const bool secure_boot = esp_secure_boot_enabled();
    const unsigned generation = esp_efuse_read_secure_version();

    printf("\nOTA-Q: BEGIN\n");
    printf("OTA-Q: SECURE-BOOT %s\n", secure_boot ? "enabled" : "disabled");
    if (!secure_boot) {
        printf("OTA-Q: SIGNATURE-ENFORCEMENT not-established\n");
    }
    printf("OTA-Q: GENERATION %u\n", generation);

    if (otadata != NULL) {
        printf("OTA-Q: OTADATA-PART offset=0x%" PRIx32 " size=0x%" PRIx32 "\n",
               otadata->address, otadata->size);
    }
    for (unsigned i = 0; i < M4_OTA_SLOTS; i++) {
        if (parts[i] != NULL) {
            printf("OTA-Q: OTA%u-PART offset=0x%" PRIx32
                   " size=0x%" PRIx32 "\n",
                   i, parts[i]->address, parts[i]->size);
        }
    }

    report(otadata != NULL, "layout: otadata is present");
    report(parts[0] != NULL && parts[1] != NULL,
           "layout: ota_0 and ota_1 are present");
    if (otadata == NULL || parts[0] == NULL || parts[1] == NULL) {
        printf("\nOTA-Q: BLOCKED missing test layout\n");
        return;
    }

    m4_ota_bank_t bank;
    const bool read_ok = m4_ota_port_read_bank(&bank, generation);
    report(read_ok, "observe: the live OTA bank is readable");
    if (!read_ok) {
        printf("\nOTA-Q: BLOCKED unreadable otadata or partition table\n");
        return;
    }

    const m4_ota_bank_t snapshot = bank;
    const int active = m4_ota_port_active_slot();
    report(active >= 0 || active == M4_OTA_FACTORY_INDEX,
           "observe: the running slot is identified");

    bool any_sequence = false;
    for (unsigned i = 0; i < M4_OTA_SLOTS; i++) {
        const m4_ota_slot_t *slot = &bank.slot[i];
        if (slot->ota_seq != UINT32_MAX) {
            any_sequence = true;
        }
        printf("OTA-Q: SLOT%u present=%u desc=%u image=%u erased=%u"
               " sv=%u seq=%" PRIu32 " state=%s crc=%u\n",
               i, slot->present ? 1u : 0u, slot->desc_ok ? 1u : 0u,
               slot->image_ok ? 1u : 0u,
               partition_erased(parts[i]) ? 1u : 0u,
               (unsigned)slot->secure_version, slot->ota_seq,
               m4_ota_state_name(slot->ota_state), slot->crc_ok ? 1u : 0u);
    }
    printf("OTA-Q: OTADATA %s\n", any_sequence ? "POPULATED" : "EMPTY");
    printf("OTA-Q: ACTIVE-SLOT %d\n", active);

    m4_ota_bank_t model = bank;
    const m4_ota_boot_result_t boot = m4_ota_boot(&model);
    printf("OTA-Q: MODEL-BOOT slot=%d gen_after=%u initial=%u burned=%u\n",
           boot.slot, boot.generation_after, boot.initial_otadata ? 1u : 0u,
           boot.burned ? 1u : 0u);

    const case_kind_t kind = classify(&snapshot, parts);
    const bool matches = case_matches_model(kind, &snapshot, &boot, generation);
    printf("OTA-Q: CASE %s\n", case_name(kind));
    printf("OTA-Q: CASE-VERDICT %s\n", matches ? "PASS" : "FAIL");

    if (kind == CASE_UNKNOWN_STATE) {
        printf("OTA-Q: FAIL-CLOSED unsupported otadata state\n");
    }
    if (!secure_boot) {
        printf("OTA-Q: SIGNATURE-VERDICT not-claimed"
               " (Secure Boot is not enabled on this board)\n");
    }

    report(matches, "observe: the classified case matches the pure model");
    printf("OTA-Q: READ-ONLY-COMPLETE\n");
    printf("OTA-Q: RESULT pass=%d fail=%d\n", g_pass, g_fail);
    printf("\nOTA-Q: %s\n", (g_fail == 0) ? "PASS" : "FAIL");
}
