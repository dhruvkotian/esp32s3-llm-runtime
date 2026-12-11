// SPDX-License-Identifier: GPL-3.0-only
// Eleven-stage D_SIGN qualification engine.

#include "m4q_engine.h"

#include <stdio.h>
#include <string.h>

#include "bootloader_random.h"

#include "esp_efuse.h"
#include "esp_efuse_table.h"
#include "esp_mac.h"
#include "nvs_flash.h"

#include "m4_dsign.h"

#include "m4q_console.h"
#include "m4q_crypto.h"
#include "m4q_efuse.h"
#include "m4q_flash.h"
#include "m4q_store.h"
#include "m4q_test_key.h"

#ifndef M4Q_ALLOW_IRREVERSIBLE
#define M4Q_ALLOW_IRREVERSIBLE 0
#endif

typedef enum {
    M4Q_PHASE_IDLE = 0,
    M4Q_PHASE_IDENTITY,
    M4Q_PHASE_ENCRYPTED,
    M4Q_PHASE_PENDING,
    M4Q_PHASE_KEY3,
    M4Q_PHASE_PROTECTED,
    M4Q_PHASE_SIGNED,
    M4Q_PHASE_READY
} m4q_phase_t;

typedef struct {
    m4q_store_t store;
    bool store_ready;
    bool preflight_done;
    bool key2_ok;
    bool ds_ok;
    bool key2_done;
    uint8_t mac[6];
    m4q_efuse_snapshot_t initial;

    m4q_phase_t phase;
    m4q_key_t *key;
    m4_ds_params_t params;
    uint8_t hmac_key[32];
    bool have_hmac;
    uint8_t iv[16];
    uint8_t attempt_id[32];
    bool have_attempt;
    uint8_t pem[M4_DSIGN_DEVICE_PEM_MAX];
    size_t pem_len;
    uint8_t public_hash[32];
    uint8_t record[M4Q_DS_RECORD_BYTES];
    uint8_t stored[M4Q_DS_STORED_BYTES];
    uint8_t ds_hash[32];
    bool have_ds;
    m4_dsign_pending_t pending;
    bool have_pending;
    uint8_t digest[32];
    uint8_t signature[384];
    bool have_signature;
} m4q_engine_t;

static m4q_engine_t g;

static const char *phase_name(m4q_phase_t phase)
{
    switch (phase) {
    case M4Q_PHASE_IDLE:
        return "idle";
    case M4Q_PHASE_IDENTITY:
        return "identity staged in RAM";
    case M4Q_PHASE_ENCRYPTED:
        return "m4ds written and verified";
    case M4Q_PHASE_PENDING:
        return "dsign_pending written";
    case M4Q_PHASE_KEY3:
        return "KEY3 burned";
    case M4Q_PHASE_PROTECTED:
        return "read-disable map frozen";
    case M4Q_PHASE_SIGNED:
        return "DS signature verified";
    case M4Q_PHASE_READY:
        return "keys_ready";
    }
    return "unknown";
}

static bool armed_build(void)
{
    return M4Q_ALLOW_IRREVERSIBLE != 0;
}

static void wipe_identity(void)
{
    if (g.key != NULL) {
        m4q_key_free(g.key);
        g.key = NULL;
    }
    m4q_wipe(&g.params, sizeof(g.params));
    m4q_wipe(g.hmac_key, sizeof(g.hmac_key));
    g.have_hmac = false;
    m4q_wipe(g.iv, sizeof(g.iv));
    m4q_wipe(g.attempt_id, sizeof(g.attempt_id));
    g.have_attempt = false;
    m4q_wipe(g.pem, sizeof(g.pem));
    g.pem_len = 0;
    m4q_wipe(g.public_hash, sizeof(g.public_hash));
    m4q_wipe(g.record, sizeof(g.record));
    m4q_wipe(g.stored, sizeof(g.stored));
    m4q_wipe(g.ds_hash, sizeof(g.ds_hash));
    g.have_ds = false;
    m4q_wipe(&g.pending, sizeof(g.pending));
    g.have_pending = false;
    m4q_wipe(g.digest, sizeof(g.digest));
    m4q_wipe(g.signature, sizeof(g.signature));
    g.have_signature = false;
    g.phase = M4Q_PHASE_IDLE;
}

static bool read_snapshot(m4q_efuse_snapshot_t *snap)
{
    if (m4q_efuse_read_snapshot(snap) != ESP_OK) {
        printf("[efuse] FAIL  snapshot read failed\n");
        return false;
    }
    return true;
}

static m4_dsign_key3_state_t key3_state(const m4q_efuse_snapshot_t *snap)
{
    return m4_dsign_classify_key3(snap->block_unused[3], snap->purpose[3],
                                  snap->rd_dis_key3, snap->wr_dis_key3,
                                  snap->wr_dis_purpose3);
}

static bool key3_fully_protected(const m4q_efuse_snapshot_t *snap)
{
    return key3_state(snap) == M4_DSIGN_KEY3_PURPOSE7_PROTECTED;
}

static void print_key3_state(const m4q_efuse_snapshot_t *snap)
{
    printf("[KEY3] state %s\n",
           m4_dsign_key3_state_name(key3_state(snap)));
}

static bool parse_mac_match(const char *text, uint8_t out[6])
{
    uint8_t actual[6];

    if (!m4q_console_parse_mac(text, out)) {
        printf("[gate] FAIL  MAC is not 12 hex digits\n");
        return false;
    }
    if (esp_read_mac(actual, ESP_MAC_WIFI_STA) != ESP_OK) {
        printf("[gate] FAIL  cannot read the device MAC\n");
        return false;
    }
    if (!m4q_console_mac_equal(out, actual)) {
        m4q_console_print_mac("[gate] FAIL  expected MAC ", out);
        m4q_console_print_mac("[gate] FAIL  actual MAC   ", actual);
        return false;
    }
    return true;
}

static bool parse_token(const char *text, uint8_t token[32])
{
    if (!m4q_console_parse_token(text, token)) {
        printf("[gate] FAIL  token must be 64 hex digits and non-zero\n");
        return false;
    }
    return true;
}

// The DS stages are only meaningful after Secure Boot and flash encryption are
// active. The blank board stops here; that is a real gate, not a workaround.
// Qualification profile: only the canonical development-mode state (1) is
// accepted. Release mode (7) has its own validated profile and is not accepted
// here. Raw 3 leaves flash encryption disabled and must never pass.
static bool crypt_cnt_is_expected(uint8_t raw)
{
    return m4_dsign_crypt_cnt_state(raw) == M4_DSIGN_CRYPT_CNT_DEV_ENABLED;
}

static const char *crypt_cnt_reason(uint8_t raw)
{
    return m4_dsign_crypt_cnt_state_name(m4_dsign_crypt_cnt_state(raw));
}

static bool ds_prerequisites(bool require_key3_blank, bool print)
{
    m4q_efuse_snapshot_t snap;
    bool ok = true;

    if (!read_snapshot(&snap)) {
        return false;
    }
    if (!snap.secure_boot_en) {
        if (print) {
            printf("[gate] BLOCKED  SECURE_BOOT_EN is 0\n");
        }
        ok = false;
    }
    if (!crypt_cnt_is_expected(snap.spi_boot_crypt_cnt)) {
        if (print) {
            printf("[gate] BLOCKED  SPI_BOOT_CRYPT_CNT is %u (%s), need 1\n",
                   (unsigned)snap.spi_boot_crypt_cnt,
                   crypt_cnt_reason(snap.spi_boot_crypt_cnt));
        }
        ok = false;
    }
    if (snap.secure_version != 0u) {
        if (print) {
            printf("[gate] BLOCKED  SECURE_VERSION is not 0\n");
        }
        ok = false;
    }
    if (require_key3_blank && !m4q_efuse_key3_blank(&snap)) {
        if (print) {
            print_key3_state(&snap);
            printf("[gate] BLOCKED  KEY3 is not the expected blank state\n");
        }
        ok = false;
    }
    if (snap.wr_dis_rd_dis) {
        if (print) {
            printf("[gate] BLOCKED  WR_DIS.RD_DIS is already set\n");
        }
        ok = false;
    }
    if (m4q_flash_m4ds() == NULL) {
        if (print) {
            printf("[gate] BLOCKED  m4ds: %s\n", m4q_flash_partition_error());
        }
        ok = false;
    }
    if (m4q_flash_m4keys() == NULL) {
        if (print) {
            printf("[gate] BLOCKED  m4keys: %s\n", m4q_flash_partition_error());
        }
        ok = false;
    }
    if (g.store_ready && m4q_store_production_active(&g.store)) {
        if (print) {
            printf("[gate] BLOCKED  production_active is set\n");
        }
        ok = false;
    }
    return ok;
}

static bool burn_gate(const char *mac_text, const char *token_text)
{
    uint8_t mac[6];
    uint8_t token[32];

    if (!armed_build()) {
        printf("[gate] REFUSED  this is a DISARMED build "
               "(M4Q_ALLOW_IRREVERSIBLE=0)\n");
        return false;
    }
    if (!g.preflight_done) {
        printf("[gate] REFUSED  run preflight <mac> first\n");
        return false;
    }
    if (!parse_mac_match(mac_text, mac) ||
        !m4q_console_mac_equal(mac, g.mac)) {
        return false;
    }
    if (!parse_token(token_text, token)) {
        return false;
    }
    m4q_wipe(token, sizeof(token));
    return true;
}

static void record_fault(m4_dsign_status_t status, m4_dsign_step_t step,
                         const char *why)
{
    m4_dsign_result_t result;
    m4q_efuse_snapshot_t snap;

    if (!g.store_ready) {
        return;
    }
    memset(&result, 0, sizeof(result));
    result.status = status;
    result.failed_step = step;
    result.why = why;
    if (read_snapshot(&snap)) {
        result.key3_state = key3_state(&snap);
    }
    if (g.have_attempt) {
        memcpy(result.attempt_id, g.attempt_id, sizeof(result.attempt_id));
    }
    if (g.pem_len > 0u) {
        memcpy(result.public_key_hash, g.public_hash,
               sizeof(result.public_key_hash));
    }
    if (g.have_ds) {
        memcpy(result.ds_record_hash, g.ds_hash,
               sizeof(result.ds_record_hash));
    }
    if (m4q_store_write_fault(&g.store, &result)) {
        printf("[fault] terminal record written: %s at %s (%s)\n",
               m4_dsign_status_name(result.status),
               m4_dsign_step_name(result.failed_step),
               why != NULL ? why : "no reason");
    }
}

// ------------------------------------------------------------------ stages --

esp_err_t m4q_engine_init(void)
{
    esp_err_t err = nvs_flash_init();

    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        printf("[store] NVS requires erase, then re-init\n");
        (void)nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        return err;
    }
    if (m4q_store_init(&g.store) != ESP_OK) {
        return ESP_FAIL;
    }
    g.store_ready = true;
    if (esp_read_mac(g.mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        return ESP_FAIL;
    }
    g.phase = M4Q_PHASE_IDLE;
    return ESP_OK;
}

void m4q_engine_status(void)
{
    printf("[stage] phase: %s\n", phase_name(g.phase));
    printf("[stage] preflight %s, KEY2 %s\n",
           g.preflight_done ? "done" : "not run",
           g.key2_done ? "done" : "not done");
    if (g.preflight_done) {
        printf("[stage] DS gate %s\n", g.ds_ok ? "open" : "blocked");
    } else {
        printf("[stage] DS gate: run preflight <mac>\n");
    }
    m4q_console_print_mac("[stage] board MAC ", g.mac);
    if (g.store_ready) {
        m4q_store_print_state(&g.store);
    }
}

bool m4q_engine_inspect(void)
{
    m4q_efuse_snapshot_t snap;
    m4_dsign_pending_t ready;
    size_t len = 0;
    uint8_t pem[M4_DSIGN_DEVICE_PEM_MAX];

    printf("=== stage 1: read-only inspection ===\n");
    if (!read_snapshot(&snap)) {
        return false;
    }
    m4q_efuse_print_snapshot(&snap);
    print_key3_state(&snap);
    printf("[inspect] KEY2 blank %s\n",
           m4q_efuse_key2_blank(&snap) ? "yes" : "no");
    printf("[inspect] KEY3 blank %s\n",
           m4q_efuse_key3_blank(&snap) ? "yes" : "no");
    printf("[inspect] m4ds %s\n",
           m4q_flash_m4ds() != NULL ? "identity and encryption flag OK"
                                    : m4q_flash_partition_error());
    printf("[inspect] m4keys %s\n",
           m4q_flash_m4keys() != NULL ? "identity and encryption flag OK"
                                      : m4q_flash_partition_error());
    if (g.store_ready) {
        m4q_store_print_state(&g.store);
    }
    if (g.store_ready && m4q_store_read_ready(&g.store, &ready)) {
        printf("[inspect] keys_ready counter %u\n", (unsigned)ready.counter);
    }
    if (g.store_ready &&
        m4q_store_read_public_pem(&g.store, pem, sizeof(pem), &len)) {
        uint8_t hash[32];
        if (m4q_sha256(pem, len, hash)) {
            m4q_console_print_hex("[inspect] public PEM sha256 ", hash, 32u);
        }
        m4q_wipe(pem, sizeof(pem));
    }
    return true;
}

bool m4q_engine_preflight(const char *mac_text)
{
    m4q_efuse_snapshot_t snap;
    uint8_t expected[6];

    printf("=== stage 2: prerequisite validation ===\n");
    if (!parse_mac_match(mac_text, expected) ||
        !m4q_console_mac_equal(expected, g.mac)) {
        return false;
    }
    if (!read_snapshot(&snap)) {
        return false;
    }
    g.initial = snap;
    g.preflight_done = true;
    g.key2_ok = m4q_efuse_key2_blank(&snap);
    printf("[gate] exact MAC matched\n");
    m4q_efuse_print_snapshot(&snap);
    print_key3_state(&snap);

    if (g.key2_ok) {
        printf("[gate] KEY2 is blank and ready for the qualification test root\n");
    } else {
        printf("[gate] KEY2 is NOT blank; the KEY2 stage will refuse\n");
    }
    if (m4q_efuse_key3_blank(&snap)) {
        printf("[gate] KEY3 is blank and ready for a new attempt\n");
    } else {
        printf("[gate] KEY3 is not blank; only resume or the recorded policy "
               "applies\n");
    }
    // KEY3 blank is a requirement for a new attempt, not for the DS stages
    // themselves. The blank-state check stays in the stage 3 and stage 5
    // handlers, so a post-KEY3 continue still reports the real gate here.
    g.ds_ok = ds_prerequisites(false, true);
    if (g.ds_ok) {
        printf("[gate] D_SIGN prerequisites are open\n");
    } else {
        printf("[gate] D_SIGN stages 5 to 11 are BLOCKED on this board.\n");
        printf("[gate] Secure Boot and flash encryption are a separate "
               "irreversible decision.\n");
    }
    return true;
}

bool m4q_engine_key2_burn(const char *mac_text, const char *token_text)
{
    m4q_efuse_snapshot_t before;
    m4q_efuse_snapshot_t after;

    printf("=== stage 3: KEY2 qualification test root ===\n");
    if (!burn_gate(mac_text, token_text)) {
        return false;
    }
    if (!read_snapshot(&before)) {
        return false;
    }
    if (memcmp(&before, &g.initial, sizeof(before)) != 0) {
        printf("[gate] REFUSED  eFuse state changed since preflight\n");
        return false;
    }
    if (!m4q_efuse_key2_blank(&before)) {
        printf("[gate] REFUSED  KEY2 is not blank\n");
        return false;
    }
    printf("[burn] BEFORE\n");
    m4q_efuse_print_snapshot(&before);
    if (m4q_efuse_provision_key2(M4Q_TEST_ROOT_KEY) != ESP_OK) {
        printf("[burn] FAIL  KEY2 write did not verify\n");
        return false;
    }
    if (!read_snapshot(&after)) {
        return false;
    }
    printf("[burn] AFTER\n");
    m4q_efuse_print_snapshot(&after);
    if (!after.rd_dis_key2 || !after.wr_dis_key2 || !after.wr_dis_purpose2 ||
        after.purpose[2] != (uint8_t)ESP_EFUSE_KEY_PURPOSE_HMAC_UP) {
        printf("[burn] FAIL  KEY2 protection or purpose is wrong\n");
        return false;
    }
    g.initial = after;
    g.key2_done = true;

    m4q_store_deinit(&g.store);
    if (m4q_store_init(&g.store) != ESP_OK) {
        printf("[store] FAIL  reopen after KEY2\n");
        return false;
    }
    printf("[burn] PASS  KEY2 is HMAC_UP, read and write disabled\n");
    printf("[store] K_state %s\n",
           m4q_store_kstate_ready(&g.store) ? "available" : "UNAVAILABLE");
    return true;
}

bool m4q_engine_kat(void)
{
    printf("=== stage 4: HMAC known-answer test ===\n");
    if (m4q_efuse_hmac_kat() != ESP_OK) {
        printf("[hmac] FAIL  K_wrap, K_floor and K_state did not all match\n");
        return false;
    }
    printf("[hmac] PASS  all three values match the public vectors\n");
    return true;
}

static bool identity_run(void);

bool m4q_engine_identity(void)
{
    bool ok;

    // ESP32-S3 HWRNG is only a true source while the RF subsystem or the
    // internal entropy source is active. The bootloader disables its ADC-based
    // source before the application starts, so every fresh key and IV in stage
    // 5 is generated inside this explicit window. The window excludes ADC and
    // RF users and is closed before any other stage can run.
    bootloader_random_enable();
    ok = identity_run();
    bootloader_random_disable();
    return ok;
}

static bool identity_run(void)
{
    if (g.phase != M4Q_PHASE_IDLE) {
        printf("[stage 5] already staged: %s\n", phase_name(g.phase));
        return true;
    }
    printf("=== stage 5: D_UNWRAP, RSA-3072 identity, temporary DS HMAC key "
           "===\n");
    if (!g.preflight_done || !ds_prerequisites(true, true)) {
        printf("[stage 5] BLOCKED  prerequisites are not open\n");
        return false;
    }
    if (!m4q_store_kstate_ready(&g.store)) {
        printf("[stage 5] BLOCKED  K_state is unavailable; burn KEY2 first\n");
        return false;
    }

    m4_dsign_pending_t existing;
    if (m4q_store_read_ready(&g.store, &existing)) {
        printf("[stage 5] REFUSED  keys_ready already exists; export instead\n");
        return false;
    }
    if (m4q_store_read_fault(&g.store)) {
        printf("[stage 5] REFUSED  a terminal fault is recorded\n");
        return false;
    }
    if (m4q_store_read_pending(&g.store, &existing)) {
        printf("[stage 5] REFUSED  dsign_pending exists; run reset <mac> "
               "before a new attempt\n");
        return false;
    }

    printf("[stage 5] sealing D_UNWRAP into m4keys\n");
    if (!m4q_flash_seal_unwrap()) {
        printf("[stage 5] FAIL  D_UNWRAP seal: %s\n",
               m4q_flash_partition_error());
        return false;
    }
    printf("[stage 5] D_UNWRAP sealed, read back and unsealed once\n");

    printf("[stage 5] generating RSA-3072 D_SIGN key, may take a minute\n");
    g.key = m4q_key_generate();
    if (g.key == NULL) {
        printf("[stage 5] FAIL  RSA key generation failed\n");
        return false;
    }
    if (!m4q_key_build_params(g.key, &g.params)) {
        printf("[stage 5] FAIL  DS parameter conversion failed\n");
        wipe_identity();
        return false;
    }
    if (g.params.length != (M4_DSIGN_RSA_WORDS - 1u)) {
        printf("[stage 5] FAIL  DS length is not 3072 bits\n");
        wipe_identity();
        return false;
    }
    if (!m4q_key_public_pem(g.key, g.pem, sizeof(g.pem), &g.pem_len) ||
        !m4q_sha256(g.pem, g.pem_len, g.public_hash)) {
        printf("[stage 5] FAIL  public key export failed\n");
        wipe_identity();
        return false;
    }

    m4q_random(g.hmac_key, sizeof(g.hmac_key));
    m4q_random(g.iv, sizeof(g.iv));
    m4q_random(g.attempt_id, sizeof(g.attempt_id));
    g.have_hmac = true;
    g.have_attempt = true;

    printf("[stage 5] public key (public material only)\n");
    fwrite(g.pem, 1, g.pem_len, stdout);
    m4q_console_print_hex("[stage 5] public key sha256 ", g.public_hash, 32u);
    m4q_console_print_hex("[stage 5] attempt id        ", g.attempt_id, 32u);
    printf("[stage 5] the private key and the temporary DS HMAC key remain in "
           "RAM only\n");
    g.phase = M4Q_PHASE_IDENTITY;
    return true;
}

bool m4q_engine_encrypt(void)
{
    printf("=== stage 6: esp_ds_encrypt_params and m4ds ===\n");
    if (g.phase != M4Q_PHASE_IDENTITY) {
        printf("[stage 6] REFUSED  run identity in this boot first (phase %s)\n",
               phase_name(g.phase));
        return false;
    }
    if (!ds_prerequisites(true, true)) {
        printf("[stage 6] BLOCKED  prerequisites are not open\n");
        return false;
    }
    if (!m4q_encrypt_params(&g.params, g.hmac_key, g.iv, g.record)) {
        printf("[stage 6] FAIL  esp_ds_encrypt_params failed\n");
        record_fault(M4_DSIGN_FAIL, M4_DSIGN_STEP_ENCRYPT,
                     "esp_ds_encrypt_params failed");
        return false;
    }
    memset(g.stored, 0, sizeof(g.stored));
    memcpy(g.stored, g.record, sizeof(g.record));
    if (!m4q_sha256(g.stored, sizeof(g.stored), g.ds_hash)) {
        printf("[stage 6] FAIL  record hash failed\n");
        return false;
    }
    if (!m4q_flash_write_ds(g.record)) {
        printf("[stage 6] FAIL  m4ds write: %s\n",
               m4q_flash_partition_error());
        record_fault(M4_DSIGN_FAIL, M4_DSIGN_STEP_M4DS_WRITE,
                     "m4ds write failed");
        return false;
    }
    printf("[stage 6] PASS  m4ds erased, written, read back and validated\n");
    printf("[stage 6] record %u bytes, stored %u bytes, partition %u bytes\n",
           (unsigned)M4Q_DS_RECORD_BYTES, (unsigned)M4Q_DS_STORED_BYTES,
           (unsigned)M4Q_PARTITION_BYTES);
    m4q_console_print_hex("[stage 6] m4ds record sha256 ", g.ds_hash, 32u);
    // The plaintext DS operands are no longer needed once the encrypted
    // record is on flash. The DS peripheral signs from the record and KEY3.
    m4q_wipe(&g.params, sizeof(g.params));
    g.have_ds = true;
    g.phase = M4Q_PHASE_ENCRYPTED;
    return true;
}

// Compare the authenticated payload of two pending records. The trailing HMAC
// is deliberately excluded: the engine builds its record with a zero tag, and
// the store only returns the real tag after a read. Comparing the whole struct
// would therefore always fail, which is exactly the kind of defect this check
// exists to catch.
static bool pending_payload_equal(const m4_dsign_pending_t *a,
                                  const m4_dsign_pending_t *b)
{
    uint8_t encoded_a[M4_DSIGN_PENDING_BYTES];
    uint8_t encoded_b[M4_DSIGN_PENDING_BYTES];
    bool equal;

    m4_dsign_pending_encode(a, encoded_a);
    m4_dsign_pending_encode(b, encoded_b);
    equal = memcmp(encoded_a, encoded_b,
                   M4_DSIGN_PENDING_BYTES - M4_DSIGN_HASH_BYTES) == 0;
    m4q_wipe(encoded_a, sizeof(encoded_a));
    m4q_wipe(encoded_b, sizeof(encoded_b));
    return equal;
}

bool m4q_engine_pending(void)
{
    m4_dsign_pending_t check;
    uint32_t counter = 0;

    printf("=== stage 7: dsign_pending before the irreversible burn ===\n");
    if (g.phase != M4Q_PHASE_ENCRYPTED) {
        printf("[stage 7] REFUSED  run encrypt in this boot first (phase %s)\n",
               phase_name(g.phase));
        return false;
    }
    if (!m4q_store_kstate_ready(&g.store)) {
        printf("[stage 7] REFUSED  K_state is unavailable\n");
        return false;
    }
    memset(&g.pending, 0, sizeof(g.pending));
    g.pending.magic[0] = M4_DSIGN_PENDING_MAGIC0;
    g.pending.magic[1] = M4_DSIGN_PENDING_MAGIC1;
    g.pending.magic[2] = M4_DSIGN_PENDING_MAGIC2;
    g.pending.magic[3] = M4_DSIGN_PENDING_MAGIC3;
    g.pending.version = M4_DSIGN_PENDING_VERSION;
    g.pending.flags = 0;
    memcpy(g.pending.public_key_hash, g.public_hash, 32u);
    memcpy(g.pending.ds_record_hash, g.ds_hash, 32u);
    memcpy(g.pending.attempt_id, g.attempt_id, 32u);
    if (!m4q_store_next_chain(&g.store, &counter, g.pending.prev_hash)) {
        printf("[stage 7] FAIL  state chain is unavailable\n");
        return false;
    }
    g.pending.counter = counter;
    if (!m4q_store_write_pending(&g.store, &g.pending, g.pem, g.pem_len)) {
        printf("[stage 7] FAIL  dsign_pending write failed\n");
        record_fault(M4_DSIGN_FAIL, M4_DSIGN_STEP_PENDING,
                     "dsign_pending write failed");
        return false;
    }
    if (!m4q_store_read_pending(&g.store, &check) ||
        !m4q_store_verify_pending(&g.store, &check) ||
        !pending_payload_equal(&check, &g.pending)) {
        printf("[stage 7] FAIL  dsign_pending did not read back authentic\n");
        record_fault(M4_DSIGN_FAIL, M4_DSIGN_STEP_PENDING,
                     "dsign_pending readback failed");
        return false;
    }
    g.have_pending = true;
    printf("[stage 7] PASS  dsign_pending is HMAC-SHA256(K_state) sealed\n");
    printf("[stage 7] counter %u\n", (unsigned)g.pending.counter);
    m4q_console_print_hex("[stage 7] public key hash ", g.public_hash, 32u);
    m4q_console_print_hex("[stage 7] ds record hash  ", g.ds_hash, 32u);
    m4q_console_print_hex("[stage 7] attempt id     ", g.attempt_id, 32u);
    m4q_console_print_hex("[stage 7] previous hash  ", g.pending.prev_hash,
                          32u);
    // The private key has done its only job. Signature generation now goes
    // through the DS peripheral with the encrypted record and KEY3.
    if (g.key != NULL) {
        m4q_key_free(g.key);
        g.key = NULL;
    }
    g.phase = M4Q_PHASE_PENDING;
    return true;
}

// Re-read everything that the next irreversible burn depends on. This rejects
// a changed flash between stage 7 and stage 8, before KEY3 is committed.
static bool verify_staged_commitments(void)
{
    m4_dsign_pending_t stored;
    uint8_t record[M4Q_DS_RECORD_BYTES];
    uint8_t stored_bytes[M4Q_DS_STORED_BYTES];
    uint8_t pem[M4_DSIGN_DEVICE_PEM_MAX];
    uint8_t hash[32];
    size_t pem_len = 0;

    if (!m4q_store_read_pending(&g.store, &stored) ||
        !m4q_store_verify_pending(&g.store, &stored) ||
        !pending_payload_equal(&stored, &g.pending)) {
        printf("[stage 8] REFUSED  dsign_pending is missing, altered or not "
               "authentic\n");
        return false;
    }
    if (!m4q_flash_read_ds(record, stored_bytes) ||
        !m4q_sha256(stored_bytes, sizeof(stored_bytes), hash) ||
        memcmp(hash, g.ds_hash, sizeof(hash)) != 0) {
        printf("[stage 8] REFUSED  m4ds no longer matches the pending "
               "commitment\n");
        return false;
    }
    if (!m4q_store_read_public_pem(&g.store, pem, sizeof(pem), &pem_len) ||
        !m4q_sha256(pem, pem_len, hash) ||
        memcmp(hash, g.public_hash, sizeof(hash)) != 0) {
        printf("[stage 8] REFUSED  the stored public key no longer matches\n");
        return false;
    }
    m4q_wipe(record, sizeof(record));
    m4q_wipe(stored_bytes, sizeof(stored_bytes));
    m4q_wipe(pem, sizeof(pem));
    m4q_wipe(hash, sizeof(hash));
    printf("[stage 8] PASS  pending, m4ds and public key all re-verified\n");
    return true;
}

bool m4q_engine_key3_burn(const char *mac_text, const char *token_text)
{
    m4q_efuse_snapshot_t before;
    m4q_efuse_snapshot_t after;

    printf("=== stage 8: KEY3 purpose 7 ===\n");
    if (g.phase != M4Q_PHASE_PENDING || !g.have_hmac) {
        printf("[stage 8] REFUSED  the temporary DS HMAC key exists only in "
               "this boot after stage 7 (phase %s)\n",
               phase_name(g.phase));
        return false;
    }
    if (!burn_gate(mac_text, token_text)) {
        return false;
    }
    if (!read_snapshot(&before)) {
        return false;
    }
    if (!m4q_efuse_key3_blank(&before)) {
        printf("[stage 8] REFUSED  KEY3 is not blank\n");
        print_key3_state(&before);
        return false;
    }
    if (!before.secure_boot_en ||
        !crypt_cnt_is_expected(before.spi_boot_crypt_cnt) ||
        before.secure_version != 0u) {
        printf("[stage 8] REFUSED  Secure Boot or flash encryption is not in "
               "the expected state\n");
        m4q_efuse_print_snapshot(&before);
        return false;
    }
    if (before.block_unused[2] ||
        before.purpose[2] != (uint8_t)ESP_EFUSE_KEY_PURPOSE_HMAC_UP ||
        !before.rd_dis_key2) {
        printf("[stage 8] REFUSED  KEY2 is not the expected HMAC_UP root\n");
        return false;
    }
    if (before.wr_dis_rd_dis) {
        printf("[stage 8] REFUSED  WR_DIS.RD_DIS is already set\n");
        return false;
    }
    if (!verify_staged_commitments()) {
        return false;
    }

    printf("[burn] BEFORE\n");
    m4q_efuse_print_snapshot(&before);
    if (m4q_efuse_provision_key3(g.hmac_key) != ESP_OK) {
        printf("[burn] FAIL  KEY3 write did not verify\n");
        record_fault(M4_DSIGN_FAIL, M4_DSIGN_STEP_KEY3_BURN,
                     "KEY3 burn failed");
        return false;
    }
    m4q_wipe(g.hmac_key, sizeof(g.hmac_key));
    g.have_hmac = false;
    if (!read_snapshot(&after)) {
        return false;
    }
    printf("[burn] AFTER\n");
    m4q_efuse_print_snapshot(&after);
    if (!key3_fully_protected(&after)) {
        printf("[burn] FAIL  KEY3 purpose or protection is wrong\n");
        record_fault(M4_DSIGN_FAIL, M4_DSIGN_STEP_KEY3_VERIFY,
                     "KEY3 purpose or protection bits are wrong");
        return false;
    }
    printf("[burn] PASS  KEY3 is purpose 7 and all three bits are set\n");
    g.phase = M4Q_PHASE_KEY3;
    return true;
}

bool m4q_engine_protect_burn(const char *mac_text, const char *token_text)
{
    m4q_efuse_snapshot_t before;
    m4q_efuse_snapshot_t after;

    printf("=== stage 9: KEY3 protection and WR_DIS.RD_DIS ===\n");
    if (!burn_gate(mac_text, token_text)) {
        return false;
    }
    if (!read_snapshot(&before)) {
        return false;
    }
    if (before.purpose[3] != M4_DSIGN_PURPOSE_DS) {
        printf("[stage 9] REFUSED  KEY3 is not purpose 7\n");
        print_key3_state(&before);
        return false;
    }
    if (before.wr_dis_rd_dis && key3_fully_protected(&before)) {
        printf("[stage 9] already complete\n");
        g.phase = M4Q_PHASE_PROTECTED;
        return true;
    }
    printf("[burn] BEFORE\n");
    m4q_efuse_print_snapshot(&before);
    if (m4q_efuse_protect_key3() != ESP_OK) {
        printf("[burn] FAIL  KEY3 protection bits did not verify\n");
        record_fault(M4_DSIGN_FAIL, M4_DSIGN_STEP_KEY3_VERIFY,
                     "KEY3 protection bits did not verify");
        return false;
    }
    if (m4q_efuse_burn_rd_dis() != ESP_OK) {
        printf("[burn] FAIL  WR_DIS.RD_DIS did not verify\n");
        record_fault(M4_DSIGN_FAIL, M4_DSIGN_STEP_MAP_FREEZE,
                     "WR_DIS.RD_DIS burn failed");
        return false;
    }
    if (!read_snapshot(&after)) {
        return false;
    }
    printf("[burn] AFTER\n");
    m4q_efuse_print_snapshot(&after);
    if (!key3_fully_protected(&after) || !after.wr_dis_rd_dis) {
        printf("[burn] FAIL  the protection state is incomplete\n");
        return false;
    }
    printf("[burn] PASS  KEY3 protected and WR_DIS.RD_DIS is 1\n");
    g.phase = M4Q_PHASE_PROTECTED;
    return true;
}

static bool load_pending_and_record(m4_dsign_pending_t *pending)
{
    uint8_t record[M4Q_DS_RECORD_BYTES];
    uint8_t stored[M4Q_DS_STORED_BYTES];
    uint8_t hash[32];
    uint8_t pem[M4_DSIGN_DEVICE_PEM_MAX];
    size_t pem_len = 0;

    if (!m4q_store_read_pending(&g.store, pending) ||
        !m4q_store_verify_pending(&g.store, pending)) {
        printf("[resume] FAIL  dsign_pending is absent or not authentic\n");
        return false;
    }
    if (!m4q_flash_read_ds(record, stored)) {
        printf("[resume] FAIL  m4ds: %s\n", m4q_flash_partition_error());
        return false;
    }
    if (!m4q_sha256(stored, sizeof(stored), hash) ||
        memcmp(hash, pending->ds_record_hash, 32u) != 0) {
        printf("[resume] FAIL  m4ds does not match the pending commitment\n");
        return false;
    }
    if (!m4q_store_read_public_pem(&g.store, pem, sizeof(pem), &pem_len) ||
        !m4q_sha256(pem, pem_len, hash) ||
        memcmp(hash, pending->public_key_hash, 32u) != 0) {
        printf("[resume] FAIL  the stored public key does not match\n");
        return false;
    }
    memcpy(g.record, record, sizeof(g.record));
    memcpy(g.stored, stored, sizeof(g.stored));
    memcpy(g.ds_hash, pending->ds_record_hash, 32u);
    memcpy(g.public_hash, pending->public_key_hash, 32u);
    memcpy(g.attempt_id, pending->attempt_id, 32u);
    g.have_attempt = true;
    g.have_ds = true;
    memcpy(g.pem, pem, pem_len);
    g.pem[pem_len] = '\0';
    g.pem_len = pem_len;
    memcpy(&g.pending, pending, sizeof(g.pending));
    g.have_pending = true;
    m4q_wipe(record, sizeof(record));
    m4q_wipe(stored, sizeof(stored));
    m4q_wipe(pem, sizeof(pem));
    return true;
}

bool m4q_engine_sign(void)
{
    m4_dsign_pending_t ready;
    m4_dsign_pending_t pending;
    m4q_efuse_snapshot_t snap;
    uint8_t emsa[384];

    printf("=== stage 10: DS self-test signature and verification ===\n");
    if (!g.store_ready) {
        return false;
    }
    if (m4q_store_read_ready(&g.store, &ready)) {
        printf("[stage 10] keys_ready already exists; export, do not re-sign\n");
        g.phase = M4Q_PHASE_READY;
        return true;
    }
    if (m4q_store_read_fault(&g.store)) {
        printf("[stage 10] REFUSED  a terminal fault is recorded\n");
        return false;
    }
    if (!read_snapshot(&snap)) {
        return false;
    }
    print_key3_state(&snap);
    if (key3_state(&snap) == M4_DSIGN_KEY3_PURPOSE7_PARTIAL) {
        printf("[stage 10] REFUSED  finish the protection bits with "
               "protect burn first\n");
        return false;
    }
    if (!key3_fully_protected(&snap)) {
        printf("[stage 10] REFUSED  KEY3 is not fully protected\n");
        return false;
    }
    if (!snap.wr_dis_rd_dis) {
        printf("[stage 10] REFUSED  WR_DIS.RD_DIS is not set; run "
               "protect burn first\n");
        return false;
    }
    if (!snap.secure_boot_en ||
        !crypt_cnt_is_expected(snap.spi_boot_crypt_cnt) ||
        snap.secure_version != 0u) {
        printf("[stage 10] REFUSED  Secure Boot or flash encryption is not in "
               "the expected state\n");
        m4q_efuse_print_snapshot(&snap);
        return false;
    }
    if (!load_pending_and_record(&pending)) {
        // A purpose-7 block with a missing, unauthenticated or mismatched
        // record is section 13.6 quarantine: never regenerate, never retry.
        record_fault(M4_DSIGN_QUARANTINE, M4_DSIGN_STEP_M4DS_VERIFY,
                     "stored pending record does not match the device state");
        return false;
    }
    if (!m4q_self_test_digest(g.mac, pending.attempt_id, g.digest)) {
        printf("[stage 10] FAIL  self-test digest failed\n");
        return false;
    }
    m4_dsign_emsa_pkcs1_sha256(g.digest, emsa);
    if (!m4q_ds_sign(g.record, emsa, g.signature)) {
        printf("[stage 10] FAIL  DS sign failed\n");
        record_fault(M4_DSIGN_QUARANTINE, M4_DSIGN_STEP_SELFTEST,
                     "DS sign failed");
        return false;
    }
    if (!m4q_verify_pem(g.pem, g.pem_len, g.digest, g.signature)) {
        printf("[stage 10] FAIL  DS signature did not verify\n");
        record_fault(M4_DSIGN_QUARANTINE, M4_DSIGN_STEP_SELFTEST,
                     "DS self-test signature did not verify");
        return false;
    }

    // Negative control: a one-bit change to the digest must be rejected by the
    // same verifier. Without this, a verifier that always returns true would
    // still pass the positive check above.
    uint8_t tampered_digest[M4_DSIGN_HASH_BYTES];
    memcpy(tampered_digest, g.digest, sizeof(tampered_digest));
    tampered_digest[0] ^= 0x01u;
    if (m4q_verify_pem(g.pem, g.pem_len, tampered_digest, g.signature)) {
        m4q_wipe(tampered_digest, sizeof(tampered_digest));
        printf("[stage 10] FAIL  a modified digest verified\n");
        record_fault(M4_DSIGN_QUARANTINE, M4_DSIGN_STEP_SELFTEST,
                     "DS verification accepted a modified digest");
        return false;
    }
    m4q_wipe(tampered_digest, sizeof(tampered_digest));

    g.have_signature = true;
    g.phase = M4Q_PHASE_SIGNED;
    printf("[stage 10] PASS  the DS signature verifies against the stored "
           "public key\n");
    printf("[stage 10] PASS  a modified digest is rejected\n");
    m4q_console_print_hex("[stage 10] self-test digest ", g.digest, 32u);
    m4q_console_print_hex("[stage 10] signature        ", g.signature, 384u);
    printf("[stage 10] public key for independent Linux verification\n");
    fwrite(g.pem, 1, g.pem_len, stdout);
    return true;
}

bool m4q_engine_ready(void)
{
    m4_dsign_pending_t check;

    printf("=== stage 11: keys_ready ===\n");
    if (m4q_store_read_ready(&g.store, &check)) {
        printf("[stage 11] already complete; counter %u. Use export.\n",
               (unsigned)check.counter);
        g.phase = M4Q_PHASE_READY;
        return true;
    }
    if (!g.have_signature || g.phase != M4Q_PHASE_SIGNED) {
        printf("[stage 11] REFUSED  a verified signature is required first\n");
        return false;
    }
    if (!m4q_store_write_ready(&g.store, &g.pending)) {
        printf("[stage 11] FAIL  keys_ready write failed\n");
        record_fault(M4_DSIGN_FAIL, M4_DSIGN_STEP_KEYS_READY,
                     "keys_ready write failed");
        return false;
    }
    if (!m4q_store_read_ready(&g.store, &check) ||
        memcmp(check.public_key_hash, g.public_hash, 32u) != 0 ||
        memcmp(check.ds_record_hash, g.ds_hash, 32u) != 0) {
        printf("[stage 11] FAIL  keys_ready did not read back authentic\n");
        return false;
    }
    g.phase = M4Q_PHASE_READY;
    printf("[stage 11] PASS  keys_ready is authenticated and dsign_pending is "
           "gone\n");
    printf("[stage 11] counter %u\n", (unsigned)check.counter);
    m4q_console_print_hex("[stage 11] public key sha256 ", g.public_hash, 32u);
    m4q_console_print_hex("[stage 11] ds record hash  ", g.ds_hash, 32u);
    return true;
}

bool m4q_engine_resume(void)
{
    m4_dsign_pending_t ready;
    m4q_efuse_snapshot_t snap;

    printf("=== resume: stored parameters only, never regenerate ===\n");
    if (!g.store_ready) {
        return false;
    }
    if (m4q_store_read_ready(&g.store, &ready)) {
        printf("[resume] keys_ready is durable; re-export only\n");
        return m4q_engine_export();
    }
    if (m4q_store_read_fault(&g.store)) {
        printf("[resume] REFUSED  a terminal fault is recorded\n");
        return false;
    }
    if (!read_snapshot(&snap)) {
        return false;
    }
    print_key3_state(&snap);
    if (key3_state(&snap) == M4_DSIGN_KEY3_BLANK) {
        printf("[resume] nothing to resume. Run reset <mac> and restart from "
               "identity.\n");
        return false;
    }
    if (key3_state(&snap) == M4_DSIGN_KEY3_PARTIAL_KEY) {
        printf("[resume] SCRAP  KEY3 has a purpose other than 7\n");
        return false;
    }
    if (key3_state(&snap) == M4_DSIGN_KEY3_PURPOSE7_PARTIAL) {
        printf("[resume] protection is incomplete. Run protect burn with a "
               "separate authorisation.\n");
        return false;
    }
    if (!snap.wr_dis_rd_dis) {
        printf("[resume] WR_DIS.RD_DIS is not set. Run protect burn with a "
               "separate authorisation.\n");
        return false;
    }
    if (!m4q_engine_sign()) {
        return false;
    }
    return m4q_engine_ready();
}

bool m4q_engine_reset(const char *mac_text)
{
    uint8_t mac[6];
    m4q_efuse_snapshot_t snap;
    m4_dsign_pending_t ready;

    printf("=== reset: erase a pre-KEY3 attempt ===\n");
    if (!parse_mac_match(mac_text, mac) ||
        !m4q_console_mac_equal(mac, g.mac)) {
        return false;
    }
    if (!read_snapshot(&snap)) {
        return false;
    }
    if (!m4q_efuse_key3_blank(&snap)) {
        printf("[reset] REFUSED  KEY3 is no longer blank; use resume or the "
               "recorded policy\n");
        print_key3_state(&snap);
        return false;
    }
    if (g.store_ready && m4q_store_read_ready(&g.store, &ready)) {
        printf("[reset] REFUSED  keys_ready is durable\n");
        return false;
    }
    if (!m4q_store_erase_attempt(&g.store)) {
        printf("[reset] FAIL  could not erase the pending records\n");
        return false;
    }
    if (!m4q_flash_erase_ds()) {
        printf("[reset] FAIL  could not erase m4ds: %s\n",
               m4q_flash_partition_error());
        return false;
    }
    wipe_identity();
    printf("[reset] PASS  pending, fault and m4ds erased; restart at identity\n");
    return true;
}

bool m4q_engine_export(void)
{
    m4_dsign_pending_t ready;
    uint8_t pem[M4_DSIGN_DEVICE_PEM_MAX];
    size_t pem_len = 0;
    uint8_t hash[32];

    printf("=== export: public key and signature only ===\n");
    if (!g.store_ready || !m4q_store_read_ready(&g.store, &ready)) {
        printf("[export] REFUSED  keys_ready is not durable\n");
        return false;
    }
    if (!m4q_store_read_public_pem(&g.store, pem, sizeof(pem), &pem_len) ||
        !m4q_sha256(pem, pem_len, hash) ||
        memcmp(hash, ready.public_key_hash, 32u) != 0) {
        printf("[export] FAIL  the stored public key is inconsistent\n");
        return false;
    }
    printf("[export] keys_ready counter %u\n", (unsigned)ready.counter);
    m4q_console_print_hex("[export] public key sha256 ", hash, 32u);
    m4q_console_print_hex("[export] ds record hash  ", ready.ds_record_hash,
                          32u);
    fwrite(pem, 1, pem_len, stdout);
    if (g.have_signature) {
        m4q_console_print_hex("[export] self-test digest ", g.digest, 32u);
        m4q_console_print_hex("[export] signature        ", g.signature, 384u);
    } else {
        printf("[export] signature is in the stage 10 transcript from the boot "
               "that produced it\n");
    }
    m4q_wipe(pem, sizeof(pem));
    return true;
}
