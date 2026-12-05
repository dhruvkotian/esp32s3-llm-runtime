// SPDX-License-Identifier: GPL-3.0-only
// Manifest verifier and key manager.

#include "secure/rt_sec_verify.h"

#include <string.h>

static const uint8_t LABEL_ENC[] = "esp32s3-llm/model-encryption/v1";
static const uint8_t LABEL_MAC[] = "esp32s3-llm/model-authentication/v1";

static void wr32be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void wr16be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

// label || model_id(32) || u32be(model_version) || u16be(format_version)
static size_t make_info(const uint8_t *label, size_t label_len,
                        const rt_sec_package_t *pkg, uint8_t *out,
                        size_t cap)
{
    size_t need = label_len + RT_SEC_MODEL_ID_BYTES + 4 + 2;
    if (need > cap) {
        return 0;
    }
    memcpy(out, label, label_len);
    size_t off = label_len;
    memcpy(out + off, pkg->model_id, RT_SEC_MODEL_ID_BYTES);
    off += RT_SEC_MODEL_ID_BYTES;
    wr32be(out + off, pkg->model_version);
    off += 4;
    wr16be(out + off, pkg->format_version);
    off += 2;
    return off;
}

int rt_sec_verify_publisher(const rt_sec_package_t *pkg,
                            const char *publisher_pem,
                            const rt_sec_crypto_ops_t *ops)
{
    if (!pkg || !publisher_pem || !ops || !ops->verify_pkcs1_sha256) {
        return RT_SEC_ERR_ARG;
    }
    size_t body_len = 0;
    const uint8_t *body = rt_sec_signed_body(pkg, &body_len);
    const uint8_t *sig = rt_sec_signature(pkg);
    if (!body || !sig || body_len == 0 || pkg->signature_len == 0) {
        return RT_SEC_ERR_FORMAT;
    }
    int rc = ops->verify_pkcs1_sha256(publisher_pem, body, body_len, sig,
                                      pkg->signature_len,
                                      pkg->signature_len);
    return rc == 0 ? RT_SEC_OK : RT_SEC_ERR_SIGNATURE;
}

int rt_sec_keys_open(rt_sec_keys_t *keys, const rt_sec_package_t *pkg,
                     const char *device_priv_pem,
                     const rt_sec_crypto_ops_t *ops)
{
    if (!keys || !pkg || !device_priv_pem || !ops ||
        !ops->unwrap_oaep_sha256 || !ops->hkdf_sha256) {
        return RT_SEC_ERR_ARG;
    }
    memset(keys, 0, sizeof(*keys));

    const uint8_t *env = rt_sec_envelope(pkg);
    if (!env || pkg->envelope_len == 0) {
        return RT_SEC_ERR_FORMAT;
    }

    uint8_t dek[RT_SEC_DEK_BYTES];
    int rc = ops->unwrap_oaep_sha256(device_priv_pem, env, pkg->envelope_len,
                                     dek);
    if (rc != 0) {
        memset(dek, 0, sizeof(dek));
        return RT_SEC_ERR_ENVELOPE;
    }

    uint8_t info[80];
    size_t info_len = make_info(LABEL_ENC, sizeof(LABEL_ENC) - 1, pkg, info,
                                sizeof(info));
    if (info_len == 0) {
        memset(dek, 0, sizeof(dek));
        return RT_SEC_ERR_FORMAT;
    }
    rc = ops->hkdf_sha256(dek, sizeof(dek), pkg->package_nonce,
                          RT_SEC_NONCE_BYTES, info, info_len, keys->k_enc);
    if (rc == 0) {
        info_len = make_info(LABEL_MAC, sizeof(LABEL_MAC) - 1, pkg, info,
                             sizeof(info));
        if (info_len == 0) {
            rc = -1;
        } else {
            rc = ops->hkdf_sha256(dek, sizeof(dek), pkg->package_nonce,
                                  RT_SEC_NONCE_BYTES, info, info_len,
                                  keys->k_mac);
        }
    }
    memset(dek, 0, sizeof(dek));
    memset(info, 0, sizeof(info));
    if (rc != 0) {
        rt_sec_keys_wipe(keys);
        return RT_SEC_ERR_KEY;
    }
    keys->ready = true;
    return RT_SEC_OK;
}

void rt_sec_keys_wipe(rt_sec_keys_t *keys)
{
    if (keys) {
        memset(keys, 0, sizeof(*keys));
    }
}
