// SPDX-License-Identifier: GPL-3.0-only
// Eleven-stage D_SIGN qualification engine.
//
// The stage order mirrors docs/M4-PROVISIONING.md section 13.5. Nothing runs on
// boot: every stage is an explicit console command. The build is disarmed by
// default, and each eFuse burn additionally requires the exact board MAC, the
// expected prior fuse state and a non-zero 32-byte authorisation token.
//
//  1 inspect     read-only fuse, partition and store status
//  2 preflight   exact MAC and expected initial state
//  3 key2        burn the public test root into KEY2 as HMAC_UP
//  4 kat         HMAC known-answer test for K_wrap, K_floor, K_state
//  5 identity    D_UNWRAP seal, RSA-3072 D_SIGN key, temporary DS HMAC key
//  6 encrypt     esp_ds_encrypt_params(), write and verify m4ds
//  7 pending     write and authenticate dsign_pending, before KEY3
//  8 key3        burn KEY3 as purpose 7
//  9 protect     burn WR_DIS.RD_DIS
// 10 sign        DS self-test signature and on-device verification
// 11 ready       authenticated keys_ready, pending removed atomically
//
// A reset before stage 8 restarts from stage 5. A reset after stage 8 resumes
// from the stored m4ds record and never regenerates the key or DS parameters.

#ifndef M4Q_ENGINE_H
#define M4Q_ENGINE_H

#include <stdbool.h>

#include "esp_err.h"

esp_err_t m4q_engine_init(void);

void m4q_engine_status(void);
bool m4q_engine_inspect(void);
bool m4q_engine_preflight(const char *mac_text);
bool m4q_engine_key2_burn(const char *mac_text, const char *token_text);
bool m4q_engine_kat(void);
bool m4q_engine_identity(void);
bool m4q_engine_encrypt(void);
bool m4q_engine_pending(void);
bool m4q_engine_key3_burn(const char *mac_text, const char *token_text);
bool m4q_engine_protect_burn(const char *mac_text, const char *token_text);
bool m4q_engine_sign(void);
bool m4q_engine_ready(void);
bool m4q_engine_resume(void);
bool m4q_engine_reset(const char *mac_text);
bool m4q_engine_export(void);

#endif
