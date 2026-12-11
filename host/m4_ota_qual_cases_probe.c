// SPDX-License-Identifier: GPL-3.0-only
// H3 case-matrix probe.
//
// Loads a crafted otadata image produced by tools/m4_ota_qual_cases.py into the
// fake ESP-IDF otadata partition, applies the case's descriptor/image staging
// flags, and runs the real read-only port and the pure model over it. The
// generated output is compared with the manifest by the Python driver.
//
// This is a host model. It does not select a boot partition on a board and it
// does not enforce Secure Boot signatures; the signature case needs a Secure
// Boot-capable sacrificial board.
//
// usage: m4_ota_qual_cases_probe CASES_DIR CASE_ID DESC0 IMG0 DESC1 IMG1 GEN SV

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "m4_ota_model.h"
#include "m4_ota_port.h"
#include "port_fakes.h"

static bool load_otadata(const char *path)
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        return false;
    }
    fake_part_t *part = fake_add_part(ESP_PARTITION_TYPE_DATA,
                                      ESP_PARTITION_SUBTYPE_DATA_OTA,
                                      0x15000, 0x2000);
    if (part == NULL) {
        fclose(file);
        return false;
    }
    memset(part->data, 0xFF, sizeof(part->data));
    const size_t got = fread(part->data, 1, sizeof(part->data), file);
    fclose(file);
    if (got != sizeof(part->data)) {
        return false;
    }
    part->data_len = got;
    return true;
}

static const char *state_name(m4_ota_img_state_t state)
{
    switch (state) {
    case M4_OTA_IMG_NEW:
        return "new";
    case M4_OTA_IMG_PENDING_VERIFY:
        return "pending_verify";
    case M4_OTA_IMG_VALID:
        return "valid";
    case M4_OTA_IMG_INVALID:
        return "invalid";
    case M4_OTA_IMG_ABORTED:
        return "aborted";
    case M4_OTA_IMG_UNDEFINED:
        return "undefined";
    }
    return "unknown";
}

int main(int argc, char **argv)
{
    if (argc != 9) {
        fprintf(stderr,
                "usage: %s CASES_DIR CASE_ID DESC0 IMG0 DESC1 IMG1 GEN SV\n",
                argv[0]);
        return 2;
    }

    char path[4096];
    if (snprintf(path, sizeof(path), "%s/otadata-%s.bin", argv[1], argv[2]) >=
        (int)sizeof(path)) {
        fprintf(stderr, "case path is too long\n");
        return 2;
    }

    fake_reset();
    if (!load_otadata(path)) {
        fprintf(stderr, "cannot load %s\n", path);
        return 1;
    }

    fake_part_t *slots[M4_OTA_SLOTS] = {
        fake_add_part(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0,
                      0x20000, 0x300000),
        fake_add_part(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1,
                      0x320000, 0x300000),
    };
    for (unsigned i = 0; i < M4_OTA_SLOTS; i++) {
        if (slots[i] == NULL) {
            fprintf(stderr, "cannot add slot %u\n", i);
            return 1;
        }
        slots[i]->desc_ok = atoi(argv[3 + (int)i * 2]);
        slots[i]->image_ok = atoi(argv[4 + (int)i * 2]);
        slots[i]->secure_version = (uint32_t)strtoul(argv[8], NULL, 10);
    }

    const unsigned generation = (unsigned)strtoul(argv[7], NULL, 10);

    m4_ota_bank_t bank;
    if (!m4_ota_port_read_bank(&bank, generation)) {
        fprintf(stderr, "the bank is unreadable\n");
        return 1;
    }

    for (unsigned i = 0; i < M4_OTA_SLOTS; i++) {
        const m4_ota_slot_t *slot = &bank.slot[i];
        printf("SLOT %u seq=%lu state=%s crc=%u desc=%u image=%u\n", i,
               (unsigned long)slot->ota_seq, state_name(slot->ota_state),
               slot->crc_ok ? 1u : 0u, slot->desc_ok ? 1u : 0u,
               slot->image_ok ? 1u : 0u);
    }

    const m4_ota_boot_result_t boot = m4_ota_boot(&bank);
    printf("BANK initial=%u boot=%d burned=%u gen=%u\n",
           boot.initial_otadata ? 1u : 0u, boot.slot, boot.burned ? 1u : 0u,
           boot.generation_after);
    return 0;
}
