// SPDX-License-Identifier: GPL-3.0-only
// H2 qualification application: real-NVS persistence for the provisioning
// state port.
//
// The application runs on a sacrificial board. It opens the real ESP-IDF NVS
// backend through components/m4_state_port, commits both authenticated slots,
// reads them back, deliberately corrupts them in a test-only step, exercises a
// failed backend write and a caller power-loss hook, and then reboots once to
// prove that a committed record survives a reset.
//
// It writes NVS only. It never writes eFuse, the partition table, an OTA image
// or a key. The HMAC peripheral is used read-only to derive K_state from the
// qualification KEY2.
//
// This is not production provisioning and it is not an H4 result.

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

// NVS names are limited to 15 characters.
#define QUAL_NAMESPACE "m4sq"
#define ISO_NAMESPACE "m4sq-iso"
#define LIFE_NAMESPACE "m4sq-life"
#define POWER_NAMESPACE "m4sq-pow"
#define DURABLE_NAMESPACE "m4sq-dur"
#define CONTROL_NAMESPACE "m4sq-ctl"

#define CONTROL_PHASE_KEY "phase"
#define DURABLE_PHASE 1u

#define TEST_MODEL_VERSION 1024u
#define TEST_RELEASE_GENERATION 1u

static int g_pass;
static int g_fail;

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

// A deterministic test identity. It is not a production identity and it is not
// derived from any key material.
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

static bool power_lost(void *ctx, m4_state_point_t point)
{
    power_state_t *state = (power_state_t *)ctx;
    return state != NULL && state->armed && state->at == point;
}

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

static unsigned get_phase(void)
{
    nvs_handle_t handle;
    uint8_t phase = 0;
    if (nvs_open(CONTROL_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return 0;
    }
    if (nvs_get_u8(handle, CONTROL_PHASE_KEY, &phase) != ESP_OK) {
        phase = 0;
    }
    nvs_close(handle);
    return phase;
}

static bool set_phase(unsigned phase)
{
    nvs_handle_t handle;
    if (nvs_open(CONTROL_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    esp_err_t rc = nvs_set_u8(handle, CONTROL_PHASE_KEY, (uint8_t)phase);
    if (rc == ESP_OK) {
        rc = nvs_commit(handle);
    }
    nvs_close(handle);
    return rc == ESP_OK;
}

static bool clear_phase(void)
{
    return erase_namespace(CONTROL_NAMESPACE);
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

static m4_state_status_t advance(m4_state_port_t *port, m4_state_t target,
                                 uint32_t model_version,
                                 uint32_t release_generation,
                                 uint32_t generation, bool committed,
                                 m4_state_result_t *result)
{
    return m4_state_advance(m4_state_port_ops(port), target, model_version,
                            release_generation, generation, committed,
                            result);
}

// Test-only refusal at the operations boundary. The real port and its NVS
// handle stay valid; only the slot write reports failure, so the state machine
// must report FAIL and must not mark the transition committed.
static bool refusing_write_slot(void *ctx, unsigned slot,
                                const m4_state_record_t *record)
{
    (void)ctx;
    (void)slot;
    (void)record;
    return false;
}

static bool has_slot(const char *namespace_name, const char *key)
{
    nvs_handle_t handle;
    if (nvs_open(namespace_name, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    size_t len = 0;
    esp_err_t rc = nvs_get_blob(handle, key, NULL, &len);
    nvs_close(handle);
    return rc == ESP_OK && len == M4_STATE_RECORD_BYTES;
}

static bool slot_verifies(m4_state_port_t *port, const char *key)
{
    uint8_t bytes[M4_STATE_RECORD_BYTES];
    size_t len = sizeof(bytes);
    m4_state_record_t record;
    esp_err_t rc = nvs_get_blob(port->handle, key, bytes, &len);
    bool ok = rc == ESP_OK && len == sizeof(bytes);
    if (ok) {
        m4_state_record_decode(bytes, &record);
        ok = port->ops.verify_record(port, &record);
    }
    memset(bytes, 0, sizeof(bytes));
    memset(&record, 0, sizeof(record));
    return ok;
}

static bool corrupt_slot(const char *namespace_name, const char *key)
{
    nvs_handle_t handle;
    if (nvs_open(namespace_name, NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    uint8_t bytes[M4_STATE_RECORD_BYTES];
    size_t len = sizeof(bytes);
    esp_err_t rc = nvs_get_blob(handle, key, bytes, &len);
    if (rc == ESP_OK && len == sizeof(bytes)) {
        // Flip one bit inside the HMAC field. The record stays well formed, so
        // only the authentication check can reject it.
        bytes[M4_STATE_FIELDS_BYTES] ^= 0x01u;
        rc = nvs_set_blob(handle, key, bytes, sizeof(bytes));
        if (rc == ESP_OK) {
            rc = nvs_commit(handle);
        }
    } else {
        rc = ESP_FAIL;
    }
    memset(bytes, 0, sizeof(bytes));
    nvs_close(handle);
    return rc == ESP_OK;
}

// ------------------------------------------------------------ slot tests --

static void run_slot_tests(void)
{
    m4_state_port_t port;
    m4_state_result_t result;
    m4_state_decision_t decision;

    report(erase_namespace(QUAL_NAMESPACE),
           "nvs: the qualification namespace starts empty");
    report(open_port(&port, QUAL_NAMESPACE),
           "nvs: the port opens the real NVS namespace");

    report(m4_state_boot(m4_state_port_ops(&port), 0, &decision) ==
                   M4_STATE_STATUS_PASS &&
               decision.state == M4_STATE_BLANK && decision.counter == 0,
           "nvs: an empty namespace boots blank");

    report(advance(&port, M4_STATE_KEYS_READY, 0, 0, 0, false, &result) ==
                   M4_STATE_STATUS_PASS &&
               result.committed && result.staged,
           "nvs: blank to keys_ready commits");
    report(has_slot(QUAL_NAMESPACE, "slot0"),
           "nvs: the first record is durable in slot0");
    report(m4_state_boot(m4_state_port_ops(&port), 0, &decision) ==
                   M4_STATE_STATUS_PASS &&
               decision.state == M4_STATE_KEYS_READY &&
               decision.counter == 1,
           "nvs: the committed keys_ready reads back at counter 1");

    report(advance(&port, M4_STATE_PROVISIONED, TEST_MODEL_VERSION,
                   TEST_RELEASE_GENERATION, 0, false, &result) ==
                   M4_STATE_STATUS_PASS &&
               result.committed,
           "nvs: keys_ready to provisioned commits");
    report(has_slot(QUAL_NAMESPACE, "slot0") &&
               has_slot(QUAL_NAMESPACE, "slot1"),
           "nvs: two-slot consistency after two commits");
    report(slot_verifies(&port, "slot0") && slot_verifies(&port, "slot1"),
           "nvs: both slot HMACs verify");
    report(m4_state_boot(m4_state_port_ops(&port), 0, &decision) ==
                   M4_STATE_STATUS_PASS &&
               decision.state == M4_STATE_PROVISIONED &&
               decision.counter == 2,
           "nvs: boot selects the newest slot at counter 2");

    report(corrupt_slot(QUAL_NAMESPACE, "slot1"),
           "nvs: the newest slot is corrupted for the fallback test");
    report(m4_state_boot(m4_state_port_ops(&port), 0, &decision) ==
                   M4_STATE_STATUS_PASS &&
               decision.state == M4_STATE_KEYS_READY &&
               decision.counter == 1,
           "nvs: a bad newest MAC falls back to the older valid slot");

    report(corrupt_slot(QUAL_NAMESPACE, "slot0"),
           "nvs: the older slot is corrupted too");
    report(m4_state_boot(m4_state_port_ops(&port), 0, &decision) ==
                   M4_STATE_STATUS_PASS &&
               decision.state == M4_STATE_BLANK && decision.counter == 0,
           "nvs: two bad MACs resolve to blank, not a trusted state");

    report(advance(&port, M4_STATE_KEYS_READY, 0, 0, 0, false, &result) ==
                   M4_STATE_STATUS_PASS &&
               result.committed && result.repaired,
           "nvs: adoption repairs after both slots are lost");
    report(m4_state_boot(m4_state_port_ops(&port), 0, &decision) ==
                   M4_STATE_STATUS_PASS &&
               decision.state == M4_STATE_KEYS_READY &&
               decision.counter == 1,
           "nvs: the repaired keys_ready reads back");

    // A failed backend write must be reported, not silently treated as a
    // commit. Refuse only the slot write and leave the port itself intact, so
    // the state machine sees a failed write rather than a missing operations
    // table.
    const m4_state_ops_t *live_ops = m4_state_port_ops(&port);
    m4_state_ops_t refusing_ops = *live_ops;
    refusing_ops.write_slot = refusing_write_slot;
    m4_state_status_t refused_status =
        m4_state_advance(&refusing_ops, M4_STATE_PROVISIONED,
                         TEST_MODEL_VERSION, TEST_RELEASE_GENERATION, 0,
                         false, &result);
    if (refused_status != M4_STATE_STATUS_FAIL || result.committed) {
        printf("STATE-PORT-QUAL: REFUSED status=%d committed=%u why=%s\n",
               (int)refused_status, result.committed ? 1u : 0u,
               result.why == NULL ? "(null)" : result.why);
    }
    report(refused_status == M4_STATE_STATUS_FAIL && !result.committed,
           "nvs: a refused backend write returns FAIL, not a silent success");
    report(m4_state_boot(m4_state_port_ops(&port), 0, &decision) ==
                   M4_STATE_STATUS_PASS &&
               decision.state == M4_STATE_KEYS_READY &&
               decision.counter == 1,
           "nvs: the refused write left the committed state unchanged");

    m4_state_port_deinit(&port);
}

// ------------------------------------------------------------- lifecycle --

static void run_lifecycle(void)
{
    m4_state_port_t port;
    m4_state_result_t result;
    m4_state_decision_t decision;

    report(erase_namespace(LIFE_NAMESPACE),
           "life: the lifecycle namespace starts empty");
    report(open_port(&port, LIFE_NAMESPACE), "life: the port opens");

    report(advance(&port, M4_STATE_KEYS_READY, 0, 0, 0, false, &result) ==
                   M4_STATE_STATUS_PASS &&
               result.committed,
           "life: blank to keys_ready commits");
    report(advance(&port, M4_STATE_PROVISIONED, TEST_MODEL_VERSION,
                   TEST_RELEASE_GENERATION, 0, false, &result) ==
                   M4_STATE_STATUS_PASS &&
               result.committed,
           "life: keys_ready to provisioned commits");
    report(advance(&port, M4_STATE_PRODUCTION_PENDING, TEST_MODEL_VERSION,
                   TEST_RELEASE_GENERATION, 0, false, &result) ==
                   M4_STATE_STATUS_PASS &&
               result.committed,
           "life: production_pending commits");

    report(m4_state_boot(m4_state_port_ops(&port), 0, &decision) ==
                   M4_STATE_STATUS_PASS &&
               decision.state == M4_STATE_PRODUCTION_PENDING &&
               decision.needs_ota_select,
           "life: production_pending requests OTA selection");

    report(advance(&port, M4_STATE_PRODUCTION_ACTIVE, TEST_MODEL_VERSION,
                   TEST_RELEASE_GENERATION, 1, true, &result) ==
                   M4_STATE_STATUS_PASS &&
               result.committed,
           "life: production_active commits at G=1");

    report(m4_state_boot(m4_state_port_ops(&port), 1, &decision) ==
                   M4_STATE_STATUS_PASS &&
               decision.state == M4_STATE_PRODUCTION_ACTIVE &&
               !decision.keys_allowed && decision.model_loadable,
           "life: the durable production_active state retires provisioning");

    report(m4_state_boot(m4_state_port_ops(&port), 0, &decision) ==
                   M4_STATE_STATUS_BLOCKED,
           "life: a record ahead of the eFuse generation is refused");

    m4_state_port_deinit(&port);
}

// ---------------------------------------------------- power-loss recovery --

static void run_power_loss(void)
{
    m4_state_port_t port;
    m4_state_result_t result;
    m4_state_decision_t decision;

    report(erase_namespace(POWER_NAMESPACE),
           "power: the recovery namespace starts empty");
    report(open_port(&port, POWER_NAMESPACE), "power: the port opens");
    report(m4_state_boot(m4_state_port_ops(&port), 0, &decision) ==
                   M4_STATE_STATUS_PASS &&
               decision.state == M4_STATE_BLANK,
           "power: the namespace boots blank");

    g_power.armed = true;
    g_power.at = M4_STATE_POINT_PENDING_WRITTEN;
    report(advance(&port, M4_STATE_KEYS_READY, 0, 0, 0, false, &result) ==
                   M4_STATE_STATUS_PASS &&
               result.staged && !result.committed,
           "power: a cut after the slot write reports staged, not committed");
    g_power.armed = false;

    report(m4_state_boot(m4_state_port_ops(&port), 0, &decision) ==
                   M4_STATE_STATUS_PASS &&
               decision.state == M4_STATE_KEYS_READY &&
               decision.counter == 1,
           "power: the next boot adopts the written record");
    report(advance(&port, M4_STATE_PROVISIONED, TEST_MODEL_VERSION,
                   TEST_RELEASE_GENERATION, 0, false, &result) ==
                   M4_STATE_STATUS_PASS &&
               result.committed,
           "power: the retry commits the successor normally");

    m4_state_port_deinit(&port);
}

// ----------------------------------------------------------- isolation ----

static void run_isolation_and_callbacks(void)
{
    m4_state_port_t port;
    m4_state_result_t result;
    m4_state_decision_t decision;

    report(erase_namespace(ISO_NAMESPACE),
           "isolation: the second namespace starts empty");
    report(open_port(&port, ISO_NAMESPACE), "isolation: the second port opens");
    report(m4_state_boot(m4_state_port_ops(&port), 0, &decision) ==
                   M4_STATE_STATUS_PASS &&
               decision.state == M4_STATE_BLANK,
           "isolation: a write in namespace A is not visible in namespace B");
    report(has_slot(QUAL_NAMESPACE, "slot0") &&
               !has_slot(ISO_NAMESPACE, "slot0"),
           "isolation: the two namespaces are separate");
    m4_state_port_deinit(&port);

    g_identity.present = false;
    g_identity.digest_ok = true;
    report(erase_namespace("m4sq-cb"), "callbacks: the callback namespace is empty");
    report(open_port(&port, "m4sq-cb"), "callbacks: the port opens");
    report(advance(&port, M4_STATE_KEYS_READY, 0, 0, 0, false, &result) ==
                   M4_STATE_STATUS_FAIL &&
               !result.committed,
           "callbacks: keys_ready is refused when no identity is present");
    m4_state_port_deinit(&port);

    g_identity.present = true;
    g_identity.digest_ok = false;
    report(open_port(&port, "m4sq-cd"), "callbacks: the digest port opens");
    report(advance(&port, M4_STATE_KEYS_READY, 0, 0, 0, false, &result) ==
                   M4_STATE_STATUS_BLOCKED &&
               !result.committed,
           "callbacks: a failing identity digest blocks adoption");
    m4_state_port_deinit(&port);

    g_identity.digest_ok = true;
}

// ------------------------------------------------------ durability phase --

static void run_durable_write(void)
{
    m4_state_port_t port;
    m4_state_result_t result;
    m4_state_decision_t decision;

    report(erase_namespace(DURABLE_NAMESPACE),
           "durability: the durable namespace starts empty");
    report(open_port(&port, DURABLE_NAMESPACE),
           "durability: the durable port opens");
    report(advance(&port, M4_STATE_KEYS_READY, 0, 0, 0, false, &result) ==
                   M4_STATE_STATUS_PASS &&
               result.committed,
           "durability: keys_ready commits before the reset");
    report(m4_state_boot(m4_state_port_ops(&port), 0, &decision) ==
                   M4_STATE_STATUS_PASS &&
               decision.state == M4_STATE_KEYS_READY,
           "durability: the record reads back before the reset");
    report(slot_verifies(&port, "slot0"),
           "durability: the slot HMAC verifies before the reset");
    m4_state_port_deinit(&port);
}

static void run_second_boot(void)
{
    m4_state_port_t port;
    m4_state_decision_t decision;

    report(open_port(&port, DURABLE_NAMESPACE),
           "durability: the port reopens the namespace after the reset");
    report(m4_state_boot(m4_state_port_ops(&port), 0, &decision) ==
                   M4_STATE_STATUS_PASS &&
               decision.state == M4_STATE_KEYS_READY &&
               decision.counter == 1,
           "durability: keys_ready survives the reset at counter 1");
    report(has_slot(DURABLE_NAMESPACE, "slot0"),
           "durability: slot0 is present after the reset");
    report(slot_verifies(&port, "slot0"),
           "durability: the slot HMAC verifies after the reset");
    m4_state_port_deinit(&port);

    (void)clear_phase();
    printf("\nSTATE-PORT-QUAL: RESULT pass=%d fail=%d\n", g_pass, g_fail);
    if (g_fail == 0) {
        printf("STATE-PORT-QUAL: PASS\n");
    } else {
        printf("STATE-PORT-QUAL: FAIL\n");
    }
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}

void app_main(void)
{
    printf("\nSTATE-PORT-QUAL: BEGIN\n");
    printf("STATE-PORT-QUAL: real NVS backend, H2 durability and recovery\n");

    if (!nvs_ready()) {
        printf("STATE-PORT-QUAL: FAIL nvs_flash_init\n");
        return;
    }

    unsigned phase = get_phase();
    printf("STATE-PORT-QUAL: boot phase %u\n", phase);

    if (phase == DURABLE_PHASE) {
        run_second_boot();
        return;
    }

    run_slot_tests();
    run_lifecycle();
    run_power_loss();
    run_isolation_and_callbacks();
    run_durable_write();

    printf("\nSTATE-PORT-QUAL: RESULT pass=%d fail=%d\n", g_pass, g_fail);
    if (g_fail == 0 && set_phase(DURABLE_PHASE)) {
        printf("STATE-PORT-QUAL: BOOT1 PASS, rebooting for durability\n");
        fflush(stdout);
        esp_restart();
    }

    printf("STATE-PORT-QUAL: FAIL\n");
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
