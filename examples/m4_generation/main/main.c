// SPDX-License-Identifier: GPL-3.0-only
// M4-I2 read-only generation report.
//
// Reads SECURE_VERSION through the adapter, decodes the unary generation and
// prints the policy result. It does not read or write NVS, flash or eFuse
// beyond that read, and the advancement entry point stays disabled.

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "m4_generation.h"
#include "m4_generation_s3.h"

void app_main(void)
{
    m4_anchor_t anchor;
    m4_repair_plan_t plan;
    esp_err_t err;
    bool floor_ok = false;
    uint32_t floor;
    unsigned target;

    setvbuf(stdout, NULL, _IONBF, 0);

    printf("M4-I2 SECURE_VERSION generation report (read-only)\n");
    printf("%s\n", m4_generation_terminal_policy());

    err = m4_gen_s3_read_anchor(&anchor);
    if (err != ESP_OK) {
        printf("anchor: UNREADABLE (%d)\n", (int)err);
        printf("RESULT BLOCKED\n");
        return;
    }

    floor = m4_generation_floor(anchor.g, &floor_ok);
    printf("raw=0x%04" PRIx16 " prefix=%s G=%u C=%" PRIu32 "\n", anchor.raw,
           anchor.prefix ? "yes" : "no", anchor.g, floor);

    if (!anchor.prefix) {
        err = m4_anchor_repair_plan(anchor.raw, 0, M4_MAX_GENERATION, &plan);
        printf("repair: g_min=%u repair_g=%u mask=0x%04" PRIx16 " can_repair=%s\n",
               plan.g_min, plan.repair_g, plan.repair_mask,
               plan.can_repair ? "yes" : "no");
        if (err != M4_GEN_PASS) {
            printf("RESULT BLOCKED\n");
            return;
        }
    }

    printf("terminal=%s can_advance=%s\n",
           m4_generation_is_terminal(anchor.g) ? "yes" : "no",
           m4_generation_can_advance(anchor.g) ? "yes" : "no");
    printf("advance_enabled=%s\n",
           m4_gen_s3_advance_enabled() ? "yes" : "no");

    target = m4_generation_can_advance(anchor.g) ? anchor.g + 1u : anchor.g;
    err = m4_gen_s3_advance_secure_version(target);
    if (err == ESP_ERR_NOT_SUPPORTED) {
        printf("advance request to G=%u: DISABLED, no burn performed\n", target);
    } else {
        printf("advance request to G=%u: UNEXPECTED result %d\n", target,
               (int)err);
    }

    printf("RESULT READ-ONLY\n");
}
