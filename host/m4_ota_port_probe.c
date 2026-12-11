// SPDX-License-Identifier: GPL-3.0-only
// Behavioural probe for the read-only OTA observation port.
//
// The probe compiles the real components/m4_ota_port/m4_ota_port.c against fake
// ESP-IDF headers. It exercises both erased otadata sectors, invalid CRCs,
// corrupt descriptors, missing partitions, every OTA state, sequence ordering
// and rollback cases.
//
// It is a host model, not board qualification. Secure Boot signature
// enforcement, a real otadata pair and bootloader selection remain H3.

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "m4_ota_model.h"
#include "m4_ota_port.h"
#include "esp_flash_partitions.h"
#include "esp_ota_ops.h"
#include "esp_rom_crc.h"
#include "port_fakes.h"

static int failures;
static int passes;

static void check(bool condition, const char *name)
{
    if (condition) {
        passes++;
        printf("PASS  %s\n", name);
    } else {
        failures++;
        printf("FAIL  %s\n", name);
    }
}

static void layout(bool with_otadata)
{
    fake_reset();
    if (with_otadata) {
        fake_add_part(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA,
                      0x9000, 0x2000);
    }
    fake_part_t *ota0 = fake_add_part(ESP_PARTITION_TYPE_APP,
                                      ESP_PARTITION_SUBTYPE_APP_OTA_0,
                                      0x10000, 0x100000);
    fake_part_t *ota1 = fake_add_part(ESP_PARTITION_TYPE_APP,
                                      ESP_PARTITION_SUBTYPE_APP_OTA_1,
                                      0x200000, 0x100000);
    ota0->secure_version = 1;
    ota1->secure_version = 1;
}

static void test_erased(void)
{
    layout(true);
    fake_set_otadata(0xFFFFFFFFu, 0xFFFFFFFFu, 0, 0xFFFFFFFFu, 0xFFFFFFFFu, 0);

    m4_ota_bank_t bank;
    check(m4_ota_port_read_bank(&bank, 1), "erased: bank reads");
    check(bank.generation == 1, "erased: the caller's generation is copied");
    for (unsigned i = 0; i < M4_OTA_SLOTS; i++) {
        check(bank.slot[i].ota_seq == UINT32_MAX,
              "erased: an erased entry has no sequence");
        check(!bank.slot[i].crc_ok, "erased: an erased entry has no valid CRC");
        check(bank.slot[i].ota_state == M4_OTA_IMG_UNDEFINED,
              "erased: an erased entry is undefined");
    }

    m4_ota_boot_result_t result = m4_ota_boot(&bank);
    check(result.initial_otadata && result.slot == 0,
          "erased: the model falls back to the first bootable slot");
    check(result.generation_after == 1,
          "erased: the fallback burns the exact app secure_version");
}

static void test_missing_parts(void)
{
    fake_reset();
    fake_add_part(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA,
                  0x9000, 0x2000);

    m4_ota_bank_t bank;
    check(m4_ota_port_read_bank(&bank, 0), "missing: bank reads without app slots");
    check(!bank.slot[0].present && !bank.slot[1].present,
          "missing: absent app partitions are reported, not invented");
    check(!bank.slot[0].desc_ok && !bank.slot[0].image_ok,
          "missing: an absent slot has no descriptor or image");

    layout(false);
    check(m4_ota_port_read_bank(&bank, 0), "missing: bank reads without otadata");
    check(bank.slot[0].present && bank.slot[1].present,
          "missing: present app partitions are still reported");
    check(bank.slot[0].ota_seq == UINT32_MAX && !bank.slot[0].crc_ok,
          "missing: no otadata leaves the sequence unset");
    check(bank.slot[0].desc_ok && bank.slot[0].image_ok,
          "missing: descriptors and images are still read");
}

static void test_crc_and_order(void)
{
    layout(true);
    fake_set_otadata(5u, ESP_OTA_IMG_VALID, 1, 4u, ESP_OTA_IMG_VALID, 1);

    m4_ota_bank_t bank;
    check(m4_ota_port_read_bank(&bank, 1), "order: bank reads");
    check(bank.slot[0].crc_ok && bank.slot[1].crc_ok,
          "order: both entry CRCs verify");

    m4_ota_boot_result_t result = m4_ota_boot(&bank);
    check(result.slot == 0 && result.generation_after == 1,
          "order: the higher sequence boots");

    layout(true);
    fake_set_otadata(5u, ESP_OTA_IMG_VALID, 1, 4u, ESP_OTA_IMG_VALID, 0);
    check(m4_ota_port_read_bank(&bank, 1), "order: bank reads with a bad CRC");
    check(bank.slot[0].crc_ok && !bank.slot[1].crc_ok,
          "order: only the valid CRC is accepted");
    result = m4_ota_boot(&bank);
    check(result.slot == 0, "order: the bad-CRC entry never wins");

    layout(true);
    fake_set_otadata(2u, ESP_OTA_IMG_VALID, 1, 3u, ESP_OTA_IMG_VALID, 1);
    check(m4_ota_port_read_bank(&bank, 1), "order: swapped bank reads");
    check(bank.slot[0].ota_seq == 2u && bank.slot[1].ota_seq == 3u,
          "order: each entry keeps its own sequence");
    result = m4_ota_boot(&bank);
    check(result.slot >= 0, "order: a bootable slot is still selected");
}

static void test_states(void)
{
    check(m4_ota_port_map_state(0u) == M4_OTA_IMG_NEW, "states: NEW maps");
    check(m4_ota_port_map_state(1u) == M4_OTA_IMG_PENDING_VERIFY,
          "states: PENDING_VERIFY maps");
    check(m4_ota_port_map_state(2u) == M4_OTA_IMG_VALID, "states: VALID maps");
    check(m4_ota_port_map_state(3u) == M4_OTA_IMG_INVALID, "states: INVALID maps");
    check(m4_ota_port_map_state(4u) == M4_OTA_IMG_ABORTED, "states: ABORTED maps");
    check(m4_ota_port_map_state(0xFFFFFFFFu) == M4_OTA_IMG_UNDEFINED,
          "states: UNDEFINED maps");
    check(m4_ota_port_map_state(99u) == M4_OTA_IMG_UNDEFINED,
          "states: an unknown value becomes UNDEFINED, not VALID");

    layout(true);
    fake_set_otadata(1u, ESP_OTA_IMG_PENDING_VERIFY, 1, 0u, ESP_OTA_IMG_VALID, 1);
    m4_ota_bank_t bank;
    check(m4_ota_port_read_bank(&bank, 1), "states: bank reads");
    check(bank.slot[0].ota_state == M4_OTA_IMG_PENDING_VERIFY,
          "states: the entry state is carried into the model");
    m4_ota_boot_result_t result = m4_ota_boot(&bank);
    check(bank.slot[0].ota_state == M4_OTA_IMG_ABORTED,
          "states: an unconfirmed pending entry aborts on the next boot");
    check(result.slot == 1,
          "states: the aborted entry is not selected; the valid slot boots");
}

static void test_descriptor_and_image(void)
{
    layout(true);
    fake_set_otadata(2u, ESP_OTA_IMG_VALID, 1, 1u, ESP_OTA_IMG_VALID, 1);
    fake_part_t *ota0 = fake_find_part(ESP_PARTITION_TYPE_APP,
                                       ESP_PARTITION_SUBTYPE_APP_OTA_0);
    fake_part_t *ota1 = fake_find_part(ESP_PARTITION_TYPE_APP,
                                       ESP_PARTITION_SUBTYPE_APP_OTA_1);
    ota0->desc_ok = 0;
    ota1->image_ok = 0;

    m4_ota_bank_t bank;
    check(m4_ota_port_read_bank(&bank, 1), "desc: bank reads");
    check(!bank.slot[0].desc_ok && bank.slot[0].secure_version == 0,
          "desc: a corrupt descriptor yields no secure_version");
    check(!bank.slot[0].image_ok,
          "desc: a slot without a descriptor is not bootable");
    check(bank.slot[1].desc_ok && bank.slot[1].secure_version == 1,
          "desc: a valid descriptor is read");
    check(!bank.slot[1].image_ok,
          "desc: a failed image verification is reported, not ignored");
    check(m4_ota_rollback_candidates(bank.slot, 1) == 0,
          "desc: neither slot is a candidate when verification fails");

    check(fake_image_verify_calls == 1,
          "desc: image verification is only attempted for a readable descriptor");
}

static void test_verification_mode(void)
{
    layout(true);
    fake_set_otadata(1u, ESP_OTA_IMG_VALID, 1, 0u, ESP_OTA_IMG_VALID, 1);
    fake_image_verify_calls = 0;
    fake_image_verify_last_mode = -1;

    m4_ota_bank_t bank;
    check(m4_ota_port_read_bank(&bank, 0), "verify: bank reads");
    check(fake_image_verify_calls == 2,
          "verify: each present slot is verified once");
    check(fake_image_verify_last_mode == 1,
          "verify: verification uses the silent mode, not a printing mode");
    check(fake_image_verify_last_offset == 0x200000u &&
              fake_image_verify_last_size == 0x100000u,
          "verify: verification covers the whole partition, including any "
          "appended signature");
}

static void test_rollback(void)
{
    layout(true);
    fake_part_t *ota0 = fake_find_part(ESP_PARTITION_TYPE_APP,
                                       ESP_PARTITION_SUBTYPE_APP_OTA_0);
    fake_part_t *ota1 = fake_find_part(ESP_PARTITION_TYPE_APP,
                                       ESP_PARTITION_SUBTYPE_APP_OTA_1);
    ota0->secure_version = 1;
    ota1->secure_version = 2;
    fake_set_otadata(2u, ESP_OTA_IMG_VALID, 1, 1u, ESP_OTA_IMG_VALID, 1);

    m4_ota_bank_t bank;
    check(m4_ota_port_read_bank(&bank, 2), "rollback: bank reads");
    check(m4_ota_rollback_candidates(bank.slot, 2) == 1,
          "rollback: only the exact-generation slot qualifies");
    check(m4_ota_symmetry_ok(bank.slot, 2, 0),
          "rollback: the exact-generation partner is accepted");
    check(!m4_ota_symmetry_ok(bank.slot, 1, 0),
          "rollback: a lower target rejects the higher-SV partner");

    m4_ota_boot_result_t result = m4_ota_boot(&bank);
    check(result.slot == 1 && result.generation_after == 2,
          "rollback: the model boots the only anti-rollback-qualified slot");
    check(bank.slot[0].ota_state == M4_OTA_IMG_VALID,
          "rollback: a VALID entry stays valid");
}

static void test_otadata_sector_layout(void)
{
    layout(true);
    fake_set_otadata(UINT32_MAX, ESP_OTA_IMG_UNDEFINED, 0,
                     7u, ESP_OTA_IMG_VALID, 1);

    fake_part_t *otadata = fake_find_part(ESP_PARTITION_TYPE_DATA,
                                          ESP_PARTITION_SUBTYPE_DATA_OTA);
    check(otadata != NULL, "layout: the otadata partition exists");
    if (otadata != NULL) {
        esp_ota_select_entry_t *first =
            (esp_ota_select_entry_t *)otadata->data;
        esp_ota_select_entry_t *second =
            (esp_ota_select_entry_t *)(otadata->data + 0x1000);
        check(otadata->data[32] == 0xFF,
              "layout: entry 1 is not at offset 32");
        check(second->ota_seq == 7u,
              "layout: entry 1 is in the second 4 KiB sector");
        check(first->ota_seq == UINT32_MAX,
              "layout: entry 0 is still unset");
    }

    m4_ota_bank_t bank;
    check(m4_ota_port_read_bank(&bank, 1),
          "layout: the bank reads the second sector");
    check(bank.slot[0].ota_seq == UINT32_MAX && !bank.slot[0].crc_ok,
          "layout: an unset first entry stays unset");
    check(bank.slot[1].ota_seq == 7u && bank.slot[1].crc_ok,
          "layout: the second entry is read with its CRC");
}

static void test_crc_convention(void)
{
    // Pinned known answers for esp_rom_crc32_le(UINT32_MAX, &seq, 4). These
    // literals are the regression: a switch to zlib.crc32() or to a different
    // inversion convention changes them. The zlib values are recorded too so
    // the test cannot pass by accepting both conventions.
    static const struct {
        uint32_t seq;
        uint32_t rom;
        uint32_t zlib;
    } vectors[] = {
        {0u, 0xFFFFFFFFu, 0x2144DF1Cu},
        {1u, 0x4743989Au, 0x99F8B879u},
        {7u, 0x6228C746u, 0xBC93E7A5u},
        {0xFFFFFFFFu, 0x2144DF1Cu, 0xFFFFFFFFu},
    };

    for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++) {
        uint32_t seq = vectors[i].seq;
        uint32_t got = esp_rom_crc32_le(UINT32_MAX, (const uint8_t *)&seq,
                                        sizeof(seq));
        if (got != vectors[i].rom || vectors[i].rom == vectors[i].zlib) {
            check(false, "crc: the ROM function matches the pinned vectors");
            return;
        }
    }
    check(true, "crc: the ROM function matches the pinned vectors");

    // A literal ROM-convention entry must verify through the real port.
    layout(true);
    fake_part_t *otadata = fake_find_part(ESP_PARTITION_TYPE_DATA,
                                          ESP_PARTITION_SUBTYPE_DATA_OTA);
    check(otadata != NULL, "crc: the otadata partition exists");
    if (otadata == NULL) {
        return;
    }

    esp_ota_select_entry_t entry;
    memset(&entry, 0, sizeof(entry));
    entry.ota_seq = 1u;
    entry.ota_state = ESP_OTA_IMG_VALID;
    entry.crc = 0x4743989Au;

    memset(otadata->data, 0xFF, sizeof(otadata->data));
    memcpy(otadata->data, &entry, sizeof(entry));
    otadata->data_len = sizeof(otadata->data);

    m4_ota_bank_t bank;
    check(m4_ota_port_read_bank(&bank, 1) && bank.slot[0].crc_ok,
          "crc: the pinned ROM CRC entry verifies");

    // The same entry carrying the ordinary zlib.crc32() value must be
    // rejected. This is what stops a silent revert to zlib.
    entry.crc = 0x99F8B879u;
    memset(otadata->data, 0xFF, sizeof(otadata->data));
    memcpy(otadata->data, &entry, sizeof(entry));
    otadata->data_len = sizeof(otadata->data);

    check(m4_ota_port_read_bank(&bank, 1) && !bank.slot[0].crc_ok,
          "crc: the zlib CRC entry is rejected");
}

static void test_errors(void)
{
    layout(true);
    fake_set_otadata(1u, ESP_OTA_IMG_VALID, 1, 0u, ESP_OTA_IMG_VALID, 1);
    check(!m4_ota_port_read_bank(NULL, 1),
          "errors: a null bank is refused, not treated as success");

    fake_running = &fake_find_part(ESP_PARTITION_TYPE_APP,
                                   ESP_PARTITION_SUBTYPE_APP_OTA_1)->part;
    check(m4_ota_port_active_slot() == 1, "errors: the running OTA_1 slot is 1");
    fake_running = &fake_find_part(ESP_PARTITION_TYPE_APP,
                                   ESP_PARTITION_SUBTYPE_APP_OTA_0)->part;
    check(m4_ota_port_active_slot() == 0, "errors: the running OTA_0 slot is 0");
    fake_running = NULL;
    check(m4_ota_port_active_slot() == M4_OTA_NO_SLOT,
          "errors: an unknown running slot is not reported as slot 0");
}

int main(void)
{
    test_erased();
    test_missing_parts();
    test_crc_and_order();
    test_states();
    test_descriptor_and_image();
    test_verification_mode();
    test_rollback();
    test_otadata_sector_layout();
    test_crc_convention();
    test_errors();

    printf("\n%d passed, %d failed\n", passes, failures);
    return failures == 0 ? 0 : 1;
}
