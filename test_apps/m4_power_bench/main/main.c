// SPDX-License-Identifier: GPL-3.0-only
// H2 step 10 bench image: physical power interruption.
//
// This image is a bench instrument, not the H2 qualification application. It
// prints no qualification verdict. Its only job is to keep real NVS record
// writes in flight so an operator can cut the supply at an arbitrary instant,
// and to report on the next boot exactly what survived.
//
// The loop walks each bench namespace through the four writable states. A line
// is printed immediately before every slot write and flushed, so the serial
// tail captured before the cut names the write that was in flight:
//
//   PWR seq=7 ns=03 target=production_pending from=provisioned
//   PWR done seq=7 status=pass committed=1
//
// The last "PWR seq=N" line without its matching "PWR done seq=N" is the
// interrupted write. On the next boot the image re-reads every namespace and
// prints the committed state, counter and verdict before resuming at the first
// write that did not commit. A torn write must therefore show the previous
// committed state, never a partial record.
//
// It writes NVS namespaces only, inside its own 64 KiB partition at 0x110000.
// The device's existing NVS at 0x9000 is absent from the table. It writes no
// eFuse, no partition table, no OTA image and no key material. The K_state
// HMAC uses the qualification KAT root, so a recovery here is an NVS result
// and not a production-root result.
//
// A cut result from this image is recorded separately from the esp_restart()
// durability result in the qualification run. It is not a step-10 acceptance
// by itself: the runbook also requires the fixture description and a witness.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_system.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "m4_provisioning_state.h"
#include "m4_state_port.h"

#define BENCH_NAMESPACES 16u
#define BENCH_NAME_LEN 12
#define TEST_MODEL_VERSION 1024u
#define TEST_RELEASE_GENERATION 1u

// Write-intent marker. One small commit is made immediately before every slot
// write under test, in its own namespace, so that a cut inside the slot write
// is identified exactly on the next boot regardless of how much serial output
// was still buffered in the USB stack when power dropped. If the cut lands
// inside the intent commit instead, the marker rolls back and the next boot
// reports a mismatch.
#define INTENT_NAMESPACE "m4sq-int"
#define INTENT_KEY "i"
#define INTENT_MAGIC 0x4934504Du // "MP4I"

typedef struct {
    uint32_t magic;
    uint32_t seq;
    uint32_t ns;
    uint32_t target;
} bench_intent_t;

typedef struct {
    bool present;
    bool digest_ok;
} identity_state_t;

typedef struct {
    bool armed;
    m4_state_point_t at;
} power_state_t;

static identity_state_t g_identity = {true, true};
static power_state_t g_power = {false, M4_STATE_POINT_PENDING_WRITTEN};
static unsigned long g_seq;

static bool g_have_intent;
static bool g_resume_checked;
static bench_intent_t g_boot_intent;

// Deterministic test identity. It is not a production identity and it is not
// derived from key material.
static bool identity_present(void *ctx)
{
    identity_state_t *state = (identity_state_t *)ctx;
    return state != NULL && state->present;
}

static bool identity_digest(void *ctx, uint8_t out[M4_STATE_IDENTITY_BYTES])
{
    identity_state_t *state = (identity_state_t *)ctx;
    if (state == NULL || out == NULL || !state->digest_ok) {
        return false;
    }
    memset(out, 0x11, M4_STATE_IDENTITY_BYTES);
    return true;
}

// The bench never injects the caller hook. The cut is physical.
static bool power_lost(void *ctx, m4_state_point_t point)
{
    (void)ctx;
    (void)point;
    return false;
}

static bool nvs_ready(void)
{
    esp_err_t rc = nvs_flash_init();
    if (rc == ESP_ERR_NVS_NO_FREE_PAGES ||
        rc == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        if (nvs_flash_erase() != ESP_OK) {
            return false;
        }
        rc = nvs_flash_init();
    }
    return rc == ESP_OK;
}

static bool erase_namespace(const char *name)
{
    nvs_handle_t handle;
    esp_err_t rc = nvs_open(name, NVS_READWRITE, &handle);
    if (rc != ESP_OK) {
        return false;
    }
    rc = nvs_erase_all(handle);
    if (rc == ESP_OK) {
        rc = nvs_commit(handle);
    }
    nvs_close(handle);
    return rc == ESP_OK;
}

static void bench_name(char out[BENCH_NAME_LEN], unsigned index)
{
    snprintf(out, BENCH_NAME_LEN, "m4sq-b%02u", index);
}

static bool intent_put(unsigned long seq, unsigned ns, unsigned target)
{
    nvs_handle_t handle;
    bench_intent_t intent;
    intent.magic = INTENT_MAGIC;
    intent.seq = (uint32_t)seq;
    intent.ns = (uint32_t)ns;
    intent.target = (uint32_t)target;
    if (nvs_open(INTENT_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    esp_err_t rc = nvs_set_blob(handle, INTENT_KEY, &intent, sizeof(intent));
    if (rc == ESP_OK) {
        rc = nvs_commit(handle);
    }
    nvs_close(handle);
    return rc == ESP_OK;
}

static bool intent_get(bench_intent_t *out)
{
    nvs_handle_t handle;
    size_t len = sizeof(*out);
    memset(out, 0, sizeof(*out));
    if (nvs_open(INTENT_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    esp_err_t rc = nvs_get_blob(handle, INTENT_KEY, out, &len);
    nvs_close(handle);
    return rc == ESP_OK && len == sizeof(*out) && out->magic == INTENT_MAGIC;
}

static bool open_port(m4_state_port_t *port, const char *name)
{
    m4_state_port_config_t config;
    memset(&config, 0, sizeof(config));
    config.namespace_name = name;
    config.identity_present = identity_present;
    config.identity_digest = identity_digest;
    config.identity_ctx = &g_identity;
    config.power_lost = power_lost;
    config.power_ctx = &g_power;
    return m4_state_port_init(port, &config);
}

// Records up to production_pending are valid at G=0; a production_active
// record is only accepted at G>=1. Try the lower generation first so a blank
// namespace is reported as blank rather than as a repair suggestion.
static m4_state_status_t bench_boot(m4_state_port_t *port,
                                    m4_state_decision_t *decision)
{
    m4_state_status_t status =
        m4_state_boot(m4_state_port_ops(port), 0, decision);
    if (status != M4_STATE_STATUS_PASS) {
        m4_state_decision_t retry;
        memset(&retry, 0, sizeof(retry));
        if (m4_state_boot(m4_state_port_ops(port), 1, &retry) ==
            M4_STATE_STATUS_PASS) {
            *decision = retry;
            return M4_STATE_STATUS_PASS;
        }
    }
    return status;
}

static bool bench_walk(unsigned index, unsigned cycle)
{
    char name[BENCH_NAME_LEN];
    m4_state_port_t port;
    m4_state_decision_t decision;

    bench_name(name, index);
    if (!open_port(&port, name)) {
        printf("PWR fail ns=%s cycle=%u open\n", name, cycle);
        fflush(stdout);
        return false;
    }

    memset(&decision, 0, sizeof(decision));
    m4_state_status_t status = bench_boot(&port, &decision);
    printf("PWR ns=%s cycle=%u state=%s(%u) counter=%llu status=%s\n", name,
           cycle, m4_state_name(decision.state), (unsigned)decision.state,
           (unsigned long long)decision.counter,
           m4_state_status_name(status));
    fflush(stdout);

    if (status != M4_STATE_STATUS_PASS) {
        printf("PWR ns=%s rejected why=%s\n", name,
               decision.why != NULL ? decision.why : "unknown");
        fflush(stdout);
        m4_state_port_deinit(&port);
        return false;
    }

    while (decision.state < M4_STATE_PRODUCTION_ACTIVE) {
        m4_state_t target = (m4_state_t)((unsigned)decision.state + 1u);
        uint32_t generation = target == M4_STATE_PRODUCTION_ACTIVE ? 1u : 0u;
        bool committed = target == M4_STATE_PRODUCTION_ACTIVE;
        m4_state_result_t result;
        unsigned long seq;

        if (!g_resume_checked) {
            // First slot write after this boot. If the boot-time intent names
            // this exact write, the cut landed between the intent commit and
            // the record commit, and the record did not commit.
            g_resume_checked = true;
            bool match = g_have_intent && g_boot_intent.ns == index &&
                         g_boot_intent.target == (unsigned)target;
            seq = match ? (unsigned long)g_boot_intent.seq : ++g_seq;
            printf("PWR resume-first ns=%s target=%u intent_match=%d\n", name,
                   (unsigned)target, match ? 1 : 0);
            fflush(stdout);
        } else {
            seq = ++g_seq;
        }

        if (!intent_put(seq, index, (unsigned)target)) {
            printf("PWR fail ns=%s target=%u intent_commit\n", name,
                   (unsigned)target);
            fflush(stdout);
            m4_state_port_deinit(&port);
            return false;
        }

        memset(&result, 0, sizeof(result));
        printf("PWR seq=%lu ns=%s cycle=%u target=%s(%u) from=%s(%u)\n", seq,
               name, cycle, m4_state_name(target), (unsigned)target,
               m4_state_name(decision.state), (unsigned)decision.state);
        fflush(stdout);

        status = m4_state_advance(m4_state_port_ops(&port), target,
                                  TEST_MODEL_VERSION, TEST_RELEASE_GENERATION,
                                  generation, committed, &result);
        printf("PWR done seq=%lu status=%s committed=%d why=%s\n", seq,
               m4_state_status_name(status), result.committed ? 1 : 0,
               result.why != NULL ? result.why : "-");
        fflush(stdout);

        if (status != M4_STATE_STATUS_PASS || !result.committed) {
            m4_state_port_deinit(&port);
            return false;
        }

        status = bench_boot(&port, &decision);
        if (status != M4_STATE_STATUS_PASS) {
            m4_state_port_deinit(&port);
            return false;
        }
    }

    m4_state_port_deinit(&port);
    return true;
}

static void bench_reset(void)
{
    for (unsigned i = 0; i < BENCH_NAMESPACES; i++) {
        char name[BENCH_NAME_LEN];
        bench_name(name, i);
        printf("PWR erase ns=%s\n", name);
        fflush(stdout);
        erase_namespace(name);
    }
}

void app_main(void)
{
    printf("\nPWR BEGIN: H2 step 10 bench image\n");
    printf("PWR NOTE: not a qualification result, not an H2 pass\n");
    printf("PWR NOTE: cut the supply at any time while PWR lines scroll\n");
    fflush(stdout);

    if (!nvs_ready()) {
        printf("PWR FAIL nvs_flash_init\n");
        fflush(stdout);
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(10000));
        }
    }

    // Let the host enumerate the native USB device and start the capture.
    vTaskDelay(pdMS_TO_TICKS(3000));

    g_have_intent = intent_get(&g_boot_intent);
    g_seq = g_have_intent ? (unsigned long)g_boot_intent.seq : 0;
    if (g_have_intent) {
        printf("PWR INTENT seq=%lu ns=%lu target=%lu\n",
               (unsigned long)g_boot_intent.seq,
               (unsigned long)g_boot_intent.ns,
               (unsigned long)g_boot_intent.target);
    } else {
        printf("PWR INTENT none\n");
    }
    printf("PWR RESUME: re-reading every namespace after boot\n");
    fflush(stdout);

    for (unsigned cycle = 1;; cycle++) {
        printf("PWR cycle=%u begin seq=%lu\n", cycle, g_seq);
        fflush(stdout);
        for (unsigned i = 0; i < BENCH_NAMESPACES; i++) {
            (void)bench_walk(i, cycle);
        }
        printf("PWR cycle=%u complete seq=%lu\n", cycle, g_seq);
        fflush(stdout);

        // Start the next cycle from empty namespaces. The erase is announced
        // so a cut inside it is identified and excluded from the record-write
        // evidence.
        printf("PWR cycle=%u reset begin\n", cycle);
        fflush(stdout);
        bench_reset();
        printf("PWR cycle=%u reset end\n", cycle);
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
