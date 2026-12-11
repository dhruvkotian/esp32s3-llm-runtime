/*
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * H1 HMAC known-answer probe for the qualification KEY2.
 *
 * The probe reproduces the provisioning-state port's K_state composition on
 * silicon:
 *
 *   K_state = HMAC-SHA256(KEY2, "m4/provisioning-state/v1")
 *   tag     = HMAC-SHA256(K_state, first 96 field bytes)
 *
 * The first HMAC uses esp_hmac_calculate() in upstream mode, which requires
 * the eFuse key purpose to be HMAC_UP (value 8). The second uses mbedTLS, the
 * same primitive the port uses.
 *
 * What it proves: the key id, the key purpose, the exact 24-byte domain, the
 * 96-byte field encoding, determinism and domain separation. What it does not
 * prove: that the port wires the same bytes (the host probe checks that) or
 * that the record is durable (H2).
 *
 * The probe opens no NVS, writes no flash, generates no key and burns no
 * eFuse. It prints no key material: only the derived tag and the public field
 * vector. The expected tag is computed on the station from the custody-held
 * qualification root.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_chip_info.h"
#include "esp_err.h"
#include "esp_hmac.h"
#include "mbedtls/md.h"

#include "m4_provisioning_state.h"

#define KEY_BYTES 32u
#define TAG_BYTES 32u
#define RUNS 3u

static const uint8_t DOMAIN[] = "m4/provisioning-state/v1";
static const uint8_t DOMAIN_ALT[] = "m4/provisioning-state/v2";

static void wipe(void *buffer, size_t length)
{
    volatile uint8_t *p = (volatile uint8_t *)buffer;
    while (length-- > 0u) {
        *p++ = 0u;
    }
}

static void print_hex(const char *label, const uint8_t *data, size_t length)
{
    printf("%s ", label);
    for (size_t i = 0; i < length; i++) {
        printf("%02x", data[i]);
    }
    printf("\n");
}

static bool derive_hmac(const uint8_t *domain, size_t domain_length,
                        const uint8_t *fields, uint8_t tag[TAG_BYTES])
{
    uint8_t kstate[KEY_BYTES];
    memset(kstate, 0, sizeof(kstate));

    esp_err_t err = esp_hmac_calculate(HMAC_KEY2, domain, domain_length, kstate);
    if (err != ESP_OK) {
        printf("H1-DERIVE-ERROR %s\n", esp_err_to_name(err));
        wipe(kstate, sizeof(kstate));
        return false;
    }

    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (info == NULL) {
        printf("H1-DERIVE-ERROR no SHA-256\n");
        wipe(kstate, sizeof(kstate));
        return false;
    }
    int rc = mbedtls_md_hmac(info, kstate, sizeof(kstate), fields,
                             M4_STATE_FIELDS_BYTES, tag);
    wipe(kstate, sizeof(kstate));
    return rc == 0;
}

static void build_fields(uint8_t bytes[M4_STATE_RECORD_BYTES])
{
    m4_state_record_t record;
    memset(&record, 0, sizeof(record));
    record.magic[0] = M4_STATE_MAGIC0;
    record.magic[1] = M4_STATE_MAGIC1;
    record.magic[2] = M4_STATE_MAGIC2;
    record.magic[3] = M4_STATE_MAGIC3;
    record.record_version = M4_STATE_RECORD_VERSION;
    record.state = (uint16_t)M4_STATE_KEYS_READY;
    record.flags = M4_STATE_FLAG_ACTIVE;
    record.counter = 7u;
    memset(record.identity_digest, 0x11, M4_STATE_IDENTITY_BYTES);
    // The encoder writes the full 128-byte record; the HMAC covers the first
    // 96 field bytes.
    m4_state_record_encode(&record, bytes);
}

void app_main(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    printf("H1-CHIP model=%d revision=%d cores=%d\n", (int)chip.model,
           chip.revision, chip.cores);

    uint8_t encoded[M4_STATE_RECORD_BYTES];
    build_fields(encoded);
    print_hex("H1-DOMAIN", DOMAIN, sizeof(DOMAIN) - 1u);
    print_hex("H1-FIELDS", encoded, M4_STATE_FIELDS_BYTES);

    uint8_t tag[RUNS][TAG_BYTES];
    bool ok = true;
    for (size_t run = 0; run < RUNS; run++) {
        ok = derive_hmac(DOMAIN, sizeof(DOMAIN) - 1u, encoded, tag[run]) && ok;
    }
    uint8_t alt[TAG_BYTES];
    ok = derive_hmac(DOMAIN_ALT, sizeof(DOMAIN_ALT) - 1u, encoded, alt) && ok;

    print_hex("H1-TAG", tag[0], TAG_BYTES);

    bool stable = memcmp(tag[0], tag[1], TAG_BYTES) == 0 &&
                  memcmp(tag[0], tag[2], TAG_BYTES) == 0;
    bool separated = memcmp(tag[0], alt, TAG_BYTES) != 0;

    // KEY0 is left at purpose USER, so the upstream call must refuse it. This
    // proves the purpose gate, not merely that KEY2 works.
    uint8_t refused[TAG_BYTES];
    esp_err_t wrong = esp_hmac_calculate(HMAC_KEY0, DOMAIN, sizeof(DOMAIN) - 1u,
                                         refused);
    bool purpose_gate = wrong != ESP_OK;
    wipe(refused, sizeof(refused));

    printf("H1-DETERMINISM: %s\n", stable ? "PASS" : "FAIL");
    printf("H1-SEPARATION: %s\n", separated ? "PASS" : "FAIL");
    printf("H1-PURPOSE-GATE: %s\n", purpose_gate ? "PASS" : "FAIL");
    printf("H1-HMAC: %s\n", (ok && stable && separated && purpose_gate)
                                 ? "PASS"
                                 : "FAIL");

    wipe(tag, sizeof(tag));
    wipe(alt, sizeof(alt));
    wipe(encoded, sizeof(encoded));
}
