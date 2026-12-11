// SPDX-License-Identifier: GPL-3.0-only
// M4-I1 read-only eFuse preflight firmware.
//
// Reads the chip, flash and eFuse state, compares it with the embedded factory
// manifest, and prints PASS/FAIL/BLOCKED. It never writes an eFuse and does not
// reboot the device.

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "m4_preflight.h"
#include "mbedtls/sha256.h"
#include "sdkconfig.h"

extern const char factory_manifest_start[] asm("_binary_factory_manifest_start");
extern const char factory_manifest_end[] asm("_binary_factory_manifest_end");

static const char *yes_no(bool value)
{
    return value ? "yes" : "no";
}

static unsigned popcount16(uint32_t value)
{
    unsigned count = 0;
    int i;

    for (i = 0; i < 16; i++) {
        count += (value >> i) & 1u;
    }
    return count;
}

static void print_sha256(const unsigned char digest[32])
{
    size_t i;

    for (i = 0; i < 32; i++) {
        printf("%02x", digest[i]);
    }
}

static const char *readable_text(const m4_fact_t *rd)
{
    if (!rd->ok) {
        return "unknown";
    }
    return yes_no(rd->value == 0);
}

static const char *writable_text(const m4_fact_t *wr)
{
    if (!wr->ok) {
        return "unknown";
    }
    return yes_no(wr->value == 0);
}

static const char *blank_text(const m4_fact_t *rd, const m4_fact_t *empty)
{
    if (!rd->ok) {
        return "unknown";
    }
    if (rd->value != 0) {
        return "unknown (read-protected)";
    }
    if (!empty->ok) {
        return "unknown (read failed)";
    }
    return yes_no(empty->value != 0);
}

static void print_snapshot(const m4_snapshot_t *s)
{
    int i;

    printf("silicon: model=%" PRIu32 " revision=%" PRIu32 ".%" PRIu32
           " wafer=%" PRIu32 ".%" PRIu32 " block=%" PRIu32 ".%" PRIu32 "\n",
           s->chip_model.value, s->chip_rev_major.value, s->chip_rev_minor.value,
           s->wafer_major.value, s->wafer_minor.value, s->blk_major.value,
           s->blk_minor.value);

    if (s->mac_ok) {
        printf("mac: %02x:%02x:%02x:%02x:%02x:%02x\n", s->mac[0], s->mac[1],
               s->mac[2], s->mac[3], s->mac[4], s->mac[5]);
    } else {
        printf("mac: unreadable\n");
    }

    printf("flash: %" PRIu32 " bytes, SPI_BOOT_CRYPT_CNT=%" PRIu32
           ", encryption=%s\n",
           s->flash_size.value, s->flash_crypt_cnt.value,
           s->flash_enc_enabled.value ? "on" : "off");

    printf("secure_version: raw=0x%04" PRIx32 " G=%u\n",
           s->secure_version.value & 0xffffu,
           popcount16(s->secure_version.value & 0xffffu));

    for (i = 0; i < 6; i++) {
        const m4_fact_t *rd = &s->bits[M4_BIT_RD_DIS_BLOCK_KEY0 + i];
        const m4_fact_t *wr = &s->bits[M4_BIT_WR_DIS_BLOCK_KEY0 + i];

        printf("KEY%d: purpose=%" PRIu32 " readable=%s writable=%s blank=%s\n",
               i, s->key_purpose[i].value, readable_text(rd),
               writable_text(wr), blank_text(rd, &s->key_empty[i]));
    }

    printf("BLOCK_USR_DATA: readable=yes blank=%s\n",
           s->block_empty[M4_BLOCK_USR_DATA].ok
               ? yes_no(s->block_empty[M4_BLOCK_USR_DATA].value != 0)
               : "unknown");
    printf("BLOCK_SYS_DATA2: readable=%s blank=%s\n",
           readable_text(&s->bits[M4_BIT_RD_DIS_BLOCK_SYS_DATA2]),
           blank_text(&s->bits[M4_BIT_RD_DIS_BLOCK_SYS_DATA2],
                      &s->block_empty[M4_BLOCK_SYS_DATA2]));
}

void app_main(void)
{
    const char *text = factory_manifest_start;
    size_t len = (size_t)(factory_manifest_end - factory_manifest_start);
    unsigned char digest[32];
    mbedtls_sha256_context sha;
    /* These structures total about 19 KiB; keep them out of the task stack. */
    static m4_manifest_t manifest;
    static m4_snapshot_t snapshot;
    static m4_report_t report;
    char err[128];

    setvbuf(stdout, NULL, _IONBF, 0);

    if (len > 0 && text[len - 1] == '\0') {
        len--;
    }

    printf("M4-I1 read-only eFuse preflight\n");
    printf("mode: READ-ONLY, no eFuse write path in this firmware\n");
    printf("supported silicon: %s\n", m4_preflight_supported_silicon());

    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    mbedtls_sha256_update(&sha, (const unsigned char *)text, len);
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);

    printf("manifest: %zu bytes sha256=", len);
    print_sha256(digest);
    printf("\n\n");

#if defined(CONFIG_EFUSE_VIRTUAL) && CONFIG_EFUSE_VIRTUAL
    printf("[BLOCKED] hardware.virtual_efuse: CONFIG_EFUSE_VIRTUAL is enabled; "
           "the eFuse view is simulated\n");
    printf("RESULT BLOCKED after 1 finding\n");
    return;
#endif

    if (!m4_manifest_parse(&manifest, text, len, err, sizeof(err))) {
        printf("[BLOCKED] manifest.parse: %s\n", err);
        printf("RESULT BLOCKED after 1 finding\n");
        return;
    }

    m4_preflight_capture(&snapshot);
    print_snapshot(&snapshot);
    printf("\n");

    m4_preflight_evaluate(&snapshot, &manifest, &report);
    m4_report_print(&report, stdout);
    fflush(stdout);
}
