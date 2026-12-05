// SPDX-License-Identifier: GPL-3.0-only
// Tile verifier/decryptor and artifact reconstruction.

#include "secure/rt_sec_load.h"

#include <string.h>

static void wipe(void *p, size_t bytes)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (bytes--) {
        *v++ = 0;
    }
}

int rt_sec_entry_verify(const rt_sec_package_t *pkg,
                        const rt_sec_keys_t *keys,
                        const rt_sec_crypto_ops_t *ops,
                        const rt_sec_payload_t *payload, uint32_t entry_index,
                        uint8_t *tile_buf, size_t tile_cap,
                        rt_sec_out_t *out, uint8_t root_out[32])
{
    if (!pkg || !keys || !keys->ready || !ops || !ops->hmac_sha256 ||
        !ops->aes256_ctr || !payload || !tile_buf || !root_out ||
        entry_index >= pkg->entry_count) {
        return RT_SEC_ERR_ARG;
    }
    if (tile_cap < (size_t)pkg->tile_size + RT_SEC_TAG_BYTES) {
        return RT_SEC_ERR_BOUNDS;
    }
    const rt_sec_entry_t *entry = &pkg->entries[entry_index];
    size_t start = out ? out->len : 0;
    rt_sec_sha256_t root;
    rt_sec_sha256_init(&root);
    int rc = RT_SEC_OK;

    for (uint32_t t = 0; t < entry->tile_count; t++) {
        uint64_t offset = 0;
        uint32_t plain_len = 0;
        rc = rt_sec_tile_record(entry, t, &offset, &plain_len);
        if (rc != RT_SEC_OK) {
            goto fail;
        }
        if ((size_t)plain_len + RT_SEC_TAG_BYTES > tile_cap) {
            rc = RT_SEC_ERR_BOUNDS;
            goto fail;
        }
        rc = rt_sec_payload_read(payload, offset, tile_buf,
                                 (size_t)plain_len + RT_SEC_TAG_BYTES);
        if (rc != RT_SEC_OK) {
            goto fail;
        }

        uint8_t aad[RT_SEC_AAD_BYTES];
        rc = rt_sec_tile_aad(pkg, entry, t, aad);
        if (rc != RT_SEC_OK) {
            goto fail;
        }
        uint8_t mac[32];
        rc = ops->hmac_sha256(keys->k_mac, sizeof(keys->k_mac), aad,
                              sizeof(aad), tile_buf, plain_len, mac);
        if (rc != 0) {
            wipe(mac, sizeof(mac));
            rc = RT_SEC_ERR_KEY;
            goto fail;
        }
        // The tag is checked before the ciphertext is decrypted. This is the
        // fail-closed boundary: no plaintext exists for a bad tag.
        bool ok = rt_sec_ct_equal(mac, tile_buf + plain_len, RT_SEC_TAG_BYTES);
        wipe(mac, sizeof(mac));
        if (!ok) {
            rc = RT_SEC_ERR_TAG;
            goto fail;
        }
        rt_sec_sha256_update(&root, tile_buf + plain_len, RT_SEC_TAG_BYTES);

        if (out) {
            if (out->len > out->cap ||
                (size_t)plain_len > out->cap - out->len) {
                rc = RT_SEC_ERR_NOMEM;
                goto fail;
            }
            uint8_t counter[16];
            rt_sec_tile_counter(t, counter);
            rc = ops->aes256_ctr(keys->k_enc, counter, tile_buf, plain_len);
            wipe(counter, sizeof(counter));
            if (rc != 0) {
                rc = RT_SEC_ERR_KEY;
                goto fail;
            }
            memcpy(out->buf + out->len, tile_buf, plain_len);
            out->len += plain_len;
        }
        wipe(tile_buf, (size_t)plain_len + RT_SEC_TAG_BYTES);
    }

    uint8_t computed[32];
    rt_sec_sha256_final(&root, computed);
    if (!rt_sec_ct_equal(computed, entry->root, sizeof(computed))) {
        wipe(computed, sizeof(computed));
        rc = RT_SEC_ERR_ROOT;
        goto fail;
    }
    if (out && out->len - start != entry->plaintext_bytes) {
        rc = RT_SEC_ERR_BOUNDS;
        goto fail;
    }
    memcpy(root_out, computed, sizeof(computed));
    wipe(computed, sizeof(computed));
    return RT_SEC_OK;

fail:
    if (out) {
        if (out->len > start) {
            wipe(out->buf + start, out->len - start);
        }
        out->len = start;
    }
    wipe(tile_buf, tile_cap);
    return rc;
}

int rt_sec_verify_package_root(const rt_sec_package_t *pkg,
                               const rt_sec_keys_t *keys,
                               const rt_sec_crypto_ops_t *ops,
                               const rt_sec_payload_t *payload,
                               uint8_t *tile_buf, size_t tile_cap)
{
    if (!pkg || !keys || !ops || !payload || !tile_buf) {
        return RT_SEC_ERR_ARG;
    }
    rt_sec_sha256_t package;
    rt_sec_sha256_init(&package);
    for (uint32_t i = 0; i < pkg->entry_count; i++) {
        uint8_t root[32];
        int rc = rt_sec_entry_verify(pkg, keys, ops, payload, i, tile_buf,
                                     tile_cap, NULL, root);
        if (rc != RT_SEC_OK) {
            wipe(root, sizeof(root));
            return rc;
        }
        rt_sec_sha256_update(&package, root, sizeof(root));
        wipe(root, sizeof(root));
    }
    uint8_t computed[32];
    rt_sec_sha256_final(&package, computed);
    bool ok = rt_sec_ct_equal(computed, pkg->package_root, sizeof(computed));
    wipe(computed, sizeof(computed));
    return ok ? RT_SEC_OK : RT_SEC_ERR_PACKAGE_ROOT;
}

int rt_sec_reconstruct(const rt_sec_package_t *pkg,
                       const rt_sec_keys_t *keys,
                       const rt_sec_crypto_ops_t *ops,
                       const rt_sec_payload_t *payload, uint16_t artifact_id,
                       uint8_t *dst, size_t dst_cap, size_t *dst_len,
                       uint8_t dst_sha[32], uint8_t *tile_buf,
                       size_t tile_cap)
{
    if (!pkg || !keys || !ops || !payload || !dst || !dst_len || !dst_sha ||
        !tile_buf || dst_cap == 0) {
        return RT_SEC_ERR_ARG;
    }
    *dst_len = 0;
    memset(dst_sha, 0, 32);

    bool have_source = false;
    bool have_data = false;
    uint8_t source[32];
    memset(source, 0, sizeof(source));
    size_t total = 0;
    int rc = RT_SEC_OK;
    rt_sec_sha256_t package;
    rt_sec_sha256_init(&package);

    for (uint32_t i = 0; i < pkg->entry_count; i++) {
        const rt_sec_entry_t *entry = &pkg->entries[i];
        uint8_t root[32];
        if (entry->artifact_id == artifact_id &&
            entry->kind == RT_SEC_KIND_SOURCE) {
            if (have_source) {
                rc = RT_SEC_ERR_FORMAT;
                goto fail;
            }
            uint8_t tmp[32];
            rt_sec_out_t src = {tmp, sizeof(tmp), 0};
            rc = rt_sec_entry_verify(pkg, keys, ops, payload, i, tile_buf,
                                     tile_cap, &src, root);
            if (rc != RT_SEC_OK) {
                wipe(tmp, sizeof(tmp));
                goto fail;
            }
            if (src.len != 32) {
                wipe(tmp, sizeof(tmp));
                rc = RT_SEC_ERR_BOUNDS;
                goto fail;
            }
            memcpy(source, tmp, sizeof(source));
            have_source = true;
            wipe(tmp, sizeof(tmp));
        } else if (entry->artifact_id == artifact_id &&
                   entry->kind != RT_SEC_KIND_SOURCE) {
            rt_sec_out_t out = {dst + total, dst_cap - total, 0};
            rc = rt_sec_entry_verify(pkg, keys, ops, payload, i, tile_buf,
                                     tile_cap, &out, root);
            if (rc != RT_SEC_OK) {
                goto fail;
            }
            total += out.len;
            have_data = true;
        } else {
            rc = rt_sec_entry_verify(pkg, keys, ops, payload, i, tile_buf,
                                     tile_cap, NULL, root);
            if (rc != RT_SEC_OK) {
                goto fail;
            }
        }
        rt_sec_sha256_update(&package, root, sizeof(root));
        wipe(root, sizeof(root));
    }

    uint8_t package_root[32];
    rt_sec_sha256_final(&package, package_root);
    if (!rt_sec_ct_equal(package_root, pkg->package_root,
                         sizeof(package_root))) {
        wipe(package_root, sizeof(package_root));
        rc = RT_SEC_ERR_PACKAGE_ROOT;
        goto fail;
    }
    wipe(package_root, sizeof(package_root));

    if (!have_source || !have_data) {
        rc = RT_SEC_ERR_SOURCE_HASH;
        goto fail;
    }

    uint8_t digest[32];
    rt_sec_sha256(dst, total, digest);
    if (!rt_sec_ct_equal(digest, source, sizeof(digest))) {
        wipe(digest, sizeof(digest));
        rc = RT_SEC_ERR_SOURCE_HASH;
        goto fail;
    }
    memcpy(dst_sha, digest, sizeof(digest));
    wipe(digest, sizeof(digest));
    *dst_len = total;
    return RT_SEC_OK;

fail:
    wipe(source, sizeof(source));
    if (dst && total) {
        wipe(dst, total);
    }
    *dst_len = 0;
    return rc;
}
