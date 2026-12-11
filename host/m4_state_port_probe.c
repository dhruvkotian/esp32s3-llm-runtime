// SPDX-License-Identifier: GPL-3.0-only
// Behavioural probe for the provisioning-state NVS port.
//
// The probe compiles the real components/m4_state_port/m4_state_port.c against
// fake ESP-IDF headers. It exercises the behaviours a compile check cannot:
// HMAC domain separation, MAC mismatch, invalid and truncated slots, failed
// commits, two independent ports, namespace isolation, caller callback
// failures and power-loss points.
//
// It is a host model, not board qualification. The HMAC peripheral, NVS
// durability and the silicon TRNG remain H1 and H2.

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "m4_provisioning_state.h"
#include "m4_state_port.h"
#include "port_fakes.h"
#include "sha256.h"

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

static void hex(const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        printf("%02x", data[i]);
    }
}

static bool digest_ok;
static bool digest_fails;
static uint8_t digest[32];

static bool identity_present(void *ctx)
{
    (void)ctx;
    return true;
}

static bool identity_digest(void *ctx, uint8_t out[32])
{
    (void)ctx;
    if (digest_fails) {
        return false;
    }
    memcpy(out, digest, 32);
    return true;
}

static bool no_identity(void *ctx)
{
    (void)ctx;
    return false;
}

static bool power_point = false;
static m4_state_point_t power_at;
static int power_calls;

static bool power_lost(void *ctx, m4_state_point_t point)
{
    (void)ctx;
    power_calls++;
    return power_point && point == power_at;
}

static void reset_callbacks(void)
{
    digest_ok = true;
    digest_fails = false;
    memset(digest, 0x11, sizeof(digest));
    power_point = false;
    power_at = M4_STATE_POINT_PENDING_WRITTEN;
    power_calls = 0;
}

static bool open_port(m4_state_port_t *port, const char *ns,
                      m4_state_port_identity_present_fn present)
{
    m4_state_port_config_t config;
    memset(&config, 0, sizeof(config));
    config.namespace_name = ns;
    config.identity_present = present;
    config.identity_digest = identity_digest;
    config.power_lost = power_lost;
    return m4_state_port_init(port, &config);
}

static m4_state_status_t advance(m4_state_port_t *port, m4_state_t target,
                                 uint32_t model, uint32_t release,
                                 uint32_t generation, bool committed,
                                 m4_state_result_t *result)
{
    return m4_state_advance(m4_state_port_ops(port), target, model, release,
                            generation, committed, result);
}

// --------------------------------------------------------------- HMAC KAT --

static void test_hmac_mapping(void)
{
    fake_reset();
    reset_callbacks();

    m4_state_port_t port;
    check(open_port(&port, "hmac", identity_present), "hmac: port opens");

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
    memcpy(record.identity_digest, digest, sizeof(digest));

    uint8_t fields[M4_STATE_RECORD_BYTES];
    m4_state_record_encode(&record, fields);

    uint8_t kstate[32];
    uint8_t want[32];
    fake_hmac_sha256(fake_hmac_root, sizeof(fake_hmac_root),
                     (const uint8_t *)M4_STATE_PORT_KSTATE_DOMAIN,
                     M4_STATE_PORT_KSTATE_DOMAIN_BYTES, kstate);
    fake_hmac_sha256(kstate, sizeof(kstate), fields, M4_STATE_FIELDS_BYTES, want);

    fake_hmac_calls = 0;
    fake_hmac_last_key = -1;
    fake_hmac_last_msg_len = 0;
    memset(fake_hmac_last_msg, 0, sizeof(fake_hmac_last_msg));

    bool sealed = port.ops.seal_record(&port, &record);
    check(sealed, "hmac: seal_record succeeds");
    check(fake_hmac_calls == 1, "hmac: one peripheral derivation per seal");
    check(fake_hmac_last_key == 2, "hmac: derivation uses eFuse KEY2");
    check(fake_hmac_last_msg_len == 24u,
          "hmac: derivation message is 24 bytes");
    check(memcmp(fake_hmac_last_msg, "m4/provisioning-state/v1", 24u) == 0,
          "hmac: derivation message is the documented domain");
    check(memcmp(record.hmac, want, 32u) == 0,
          "hmac: tag matches HMAC-SHA256(K_state, first 96 bytes)");

    printf("KAT-DOMAIN ");
    hex((const uint8_t *)M4_STATE_PORT_KSTATE_DOMAIN, 24u);
    printf("\nKAT-TAG ");
    hex(record.hmac, 32u);
    printf("\n");
}

// ------------------------------------------------------------- lifecycle --

static void test_lifecycle(void)
{
    fake_reset();
    reset_callbacks();

    m4_state_port_t port;
    check(open_port(&port, "life", identity_present), "life: port opens");

    m4_state_result_t result;
    m4_state_status_t st = advance(&port, M4_STATE_KEYS_READY, 0, 0, 0, false,
                                   &result);
    check(st == M4_STATE_STATUS_PASS && result.committed && result.staged,
          "life: blank to keys_ready commits");

    m4_state_decision_t decision;
    st = m4_state_boot(m4_state_port_ops(&port), 0, &decision);
    check(st == M4_STATE_STATUS_PASS && decision.state == M4_STATE_KEYS_READY &&
              decision.counter == 1,
          "life: boot reads keys_ready at counter 1");

    st = advance(&port, M4_STATE_PROVISIONED, 1024, 1, 0, false, &result);
    check(st == M4_STATE_STATUS_PASS && result.committed,
          "life: keys_ready to provisioned commits");
    st = m4_state_boot(m4_state_port_ops(&port), 0, &decision);
    check(decision.state == M4_STATE_PROVISIONED && decision.counter == 2,
          "life: boot reads provisioned at counter 2");

    st = advance(&port, M4_STATE_PRODUCTION_PENDING, 1024, 1, 0, false,
                 &result);
    check(st == M4_STATE_STATUS_PASS && result.committed,
          "life: production_pending commits");
    st = advance(&port, M4_STATE_PRODUCTION_ACTIVE, 1024, 1, 1, true, &result);
    check(st == M4_STATE_STATUS_PASS && result.committed,
          "life: production_active commits at G=1");
    st = m4_state_boot(m4_state_port_ops(&port), 1, &decision);
    check(st == M4_STATE_STATUS_PASS &&
              decision.state == M4_STATE_PRODUCTION_ACTIVE &&
              !decision.keys_allowed && decision.model_loadable,
          "life: boot at G=1 retires provisioning");

    check(advance(&port, M4_STATE_PRODUCTION_ACTIVE, 1024, 1, 1, true,
                  &result) == M4_STATE_STATUS_PASS && result.noop,
          "life: repeating the same state is a reported no-op");
}

// --------------------------------------------------------- slot failures --

static void test_mac_mismatch(void)
{
    fake_reset();
    reset_callbacks();

    m4_state_port_t port;
    check(open_port(&port, "mac", identity_present), "mac: port opens");

    m4_state_result_t result;
    advance(&port, M4_STATE_KEYS_READY, 0, 0, 0, false, &result);
    advance(&port, M4_STATE_PROVISIONED, 1024, 1, 0, false, &result);

    fake_nvs_blob_t *newest = fake_blob("mac", "slot1");
    check(newest != NULL && newest->len == M4_STATE_RECORD_BYTES,
          "mac: newest slot is a full record");
    if (newest != NULL) {
        newest->data[M4_STATE_FIELDS_BYTES] ^= 0x01u;
    }

    m4_state_decision_t decision;
    m4_state_status_t st = m4_state_boot(m4_state_port_ops(&port), 0, &decision);
    check(st == M4_STATE_STATUS_PASS && decision.state == M4_STATE_KEYS_READY &&
              decision.counter == 1,
          "mac: a bad MAC falls back to the older valid slot");

    fake_nvs_blob_t *oldest = fake_blob("mac", "slot0");
    if (oldest != NULL) {
        oldest->data[M4_STATE_FIELDS_BYTES] ^= 0x01u;
    }
    st = m4_state_boot(m4_state_port_ops(&port), 0, &decision);
    check(st == M4_STATE_STATUS_PASS && decision.state == M4_STATE_BLANK,
          "mac: two bad MACs resolve to blank, not a trusted state");

    st = advance(&port, M4_STATE_KEYS_READY, 0, 0, 0, false, &result);
    check(st == M4_STATE_STATUS_PASS && result.committed,
          "mac: adoption repairs after both slots are lost");
    st = m4_state_boot(m4_state_port_ops(&port), 0, &decision);
    check(decision.state == M4_STATE_KEYS_READY && decision.counter == 1,
          "mac: repaired state is readable again");
}

static void test_invalid_and_truncated(void)
{
    fake_reset();
    reset_callbacks();

    m4_state_port_t port;
    check(open_port(&port, "bad", identity_present), "bad: port opens");

    uint8_t garbage[M4_STATE_RECORD_BYTES];
    memset(garbage, 0xA5, sizeof(garbage));
    fake_store("bad", "slot0", garbage, sizeof(garbage));
    fake_store("bad", "slot1", garbage, 100u);

    m4_state_decision_t decision;
    m4_state_status_t st = m4_state_boot(m4_state_port_ops(&port), 0, &decision);
    check(st == M4_STATE_STATUS_PASS && decision.state == M4_STATE_BLANK,
          "bad: garbage and short slots are ignored");

    m4_state_result_t result;
    st = advance(&port, M4_STATE_KEYS_READY, 0, 0, 0, false, &result);
    check(st == M4_STATE_STATUS_PASS && result.committed,
          "bad: a valid record is written over the garbage slot");
}

static void test_failed_commit(void)
{
    fake_reset();
    reset_callbacks();

    m4_state_port_t port;
    check(open_port(&port, "commit", identity_present), "commit: port opens");

    m4_state_result_t result;
    m4_state_status_t st = advance(&port, M4_STATE_KEYS_READY, 0, 0, 0, false,
                                   &result);
    check(st == M4_STATE_STATUS_PASS && result.committed,
          "commit: baseline keys_ready commits");

    fake_commit_fail_next = 1;
    st = advance(&port, M4_STATE_PROVISIONED, 1024, 1, 0, false, &result);
    check(st == M4_STATE_STATUS_FAIL && !result.committed,
          "commit: a failed commit returns FAIL, not a silent success");

    m4_state_decision_t decision;
    st = m4_state_boot(m4_state_port_ops(&port), 0, &decision);
    check(st == M4_STATE_STATUS_PASS &&
              ((decision.state == M4_STATE_KEYS_READY &&
                decision.counter == 1) ||
               (decision.state == M4_STATE_PROVISIONED &&
                decision.counter == 2)),
          "commit: boot stays on a consistent committed record");

    m4_state_t next = decision.state == M4_STATE_KEYS_READY
                          ? M4_STATE_PROVISIONED
                          : M4_STATE_PRODUCTION_PENDING;
    st = advance(&port, next, 1024, 1, 0, false, &result);
    check(st == M4_STATE_STATUS_PASS && result.committed,
          "commit: the retry commits the successor once commit succeeds");
}

static void test_truncated_write(void)
{
    fake_reset();
    reset_callbacks();

    m4_state_port_t port;
    check(open_port(&port, "short", identity_present), "short: port opens");

    m4_state_result_t result;
    advance(&port, M4_STATE_KEYS_READY, 0, 0, 0, false, &result);

    fake_truncate_next = 1;
    m4_state_status_t st = advance(&port, M4_STATE_PROVISIONED, 1024, 1, 0,
                                   false, &result);
    check(st == M4_STATE_STATUS_FAIL && !result.committed,
          "short: a short write fails the readback and returns FAIL");

    m4_state_decision_t decision;
    st = m4_state_boot(m4_state_port_ops(&port), 0, &decision);
    check(decision.state == M4_STATE_KEYS_READY && decision.counter == 1,
          "short: the short slot is ignored and the old state boots");

    st = advance(&port, M4_STATE_PROVISIONED, 1024, 1, 0, false, &result);
    check(st == M4_STATE_STATUS_PASS && result.committed,
          "short: the retry rewrites a full record");
}

// -------------------------------------------------------- port isolation --

static void test_instances(void)
{
    fake_reset();
    reset_callbacks();

    m4_state_port_t a;
    m4_state_port_t b;
    check(open_port(&a, "ns_a", identity_present) &&
              open_port(&b, "ns_b", identity_present),
          "instances: two ports open in different namespaces");

    m4_state_result_t result;
    advance(&a, M4_STATE_KEYS_READY, 0, 0, 0, false, &result);

    m4_state_decision_t decision;
    m4_state_status_t st = m4_state_boot(m4_state_port_ops(&b), 0, &decision);
    check(st == M4_STATE_STATUS_PASS && decision.state == M4_STATE_BLANK,
          "instances: a write in namespace A is not visible in namespace B");
    check(fake_blob("ns_a", "slot0") != NULL && fake_blob("ns_b", "slot0") == NULL,
          "instances: the stores are separate");

    m4_state_port_t a2;
    check(open_port(&a2, "ns_a", identity_present),
          "instances: a second port opens the same namespace");
    st = m4_state_boot(m4_state_port_ops(&a2), 0, &decision);
    check(decision.state == M4_STATE_KEYS_READY && decision.counter == 1,
          "instances: a second port sees the committed state");

    check(m4_state_port_ops(&a) != m4_state_port_ops(&a2),
          "instances: each port returns its own operations table");
}

// ------------------------------------------------------------- callbacks --

static void test_callbacks(void)
{
    fake_reset();
    reset_callbacks();

    m4_state_port_t port;
    check(open_port(&port, "cb", no_identity), "callbacks: port opens");

    m4_state_result_t result;
    m4_state_status_t st = advance(&port, M4_STATE_KEYS_READY, 0, 0, 0, false,
                                   &result);
    check(st == M4_STATE_STATUS_FAIL && !result.committed,
          "callbacks: keys_ready is refused when no identity is present");

    m4_state_decision_t decision;
    st = m4_state_boot(m4_state_port_ops(&port), 0, &decision);
    check(st == M4_STATE_STATUS_PASS && decision.state == M4_STATE_BLANK,
          "callbacks: no identity resolves to blank, not keys_ready");

    m4_state_port_t bad_digest;
    check(open_port(&bad_digest, "cb2", identity_present),
          "callbacks: a second port opens");
    digest_fails = true;
    st = advance(&bad_digest, M4_STATE_KEYS_READY, 0, 0, 0, false, &result);
    check(st == M4_STATE_STATUS_BLOCKED && !result.committed,
          "callbacks: a failing digest blocks adoption");

    digest_fails = false;
    fake_store("cb2", "slot0", (const uint8_t[128]){0}, 1u);
    st = m4_state_boot(m4_state_port_ops(&bad_digest), 0, &decision);
    check(st == M4_STATE_STATUS_PASS && decision.state == M4_STATE_BLANK,
          "callbacks: the bad short slot is ignored");
}

static void test_open_failure(void)
{
    fake_reset();
    reset_callbacks();

    fake_open_fail_next = 1;
    m4_state_port_t port;
    check(!open_port(&port, "openfail", identity_present),
          "errors: a failed namespace open returns false");
    check(m4_state_port_ops(&port) == NULL,
          "errors: an unopened port exposes no operations");
}

static void test_power_loss(void)
{
    fake_reset();
    reset_callbacks();

    m4_state_port_t port;
    check(open_port(&port, "power", identity_present), "power: port opens");

    power_point = true;
    power_at = M4_STATE_POINT_PENDING_WRITTEN;
    m4_state_result_t result;
    m4_state_status_t st = advance(&port, M4_STATE_KEYS_READY, 0, 0, 0, false,
                                   &result);
    check(st == M4_STATE_STATUS_PASS && result.staged && !result.committed &&
              power_calls == 1,
          "power: a cut after the pending write reports staged, not committed");

    m4_state_decision_t decision;
    st = m4_state_boot(m4_state_port_ops(&port), 0, &decision);
    check(st == M4_STATE_STATUS_PASS && decision.state == M4_STATE_KEYS_READY &&
              decision.counter == 1,
          "power: the next boot adopts the written record");

    power_point = false;
    st = advance(&port, M4_STATE_PROVISIONED, 1024, 1, 0, false, &result);
    check(st == M4_STATE_STATUS_PASS && result.committed,
          "power: the retry commits normally");
}

int main(void)
{
    test_hmac_mapping();
    test_lifecycle();
    test_mac_mismatch();
    test_invalid_and_truncated();
    test_failed_commit();
    test_truncated_write();
    test_instances();
    test_callbacks();
    test_open_failure();
    test_power_loss();

    printf("\n%d passed, %d failed\n", passes, failures);
    return failures == 0 ? 0 : 1;
}
