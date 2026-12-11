// SPDX-License-Identifier: GPL-3.0-only
// Fake ESP-IDF implementations for the host port probes.

#include "port_fakes.h"

#include <string.h>

#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_flash_partitions.h"
#include "esp_hmac.h"
#include "esp_image_format.h"
#include "esp_ota_ops.h"
#include "esp_rom_crc.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "sha256.h"

fake_nvs_ns_t fake_nvs[FAKE_MAX_NAMESPACES];
int fake_nvs_ns_count;
int fake_set_fail_next;
int fake_commit_fail_next;
int fake_get_fail_next;
int fake_truncate_next;
int fake_open_fail_next;

uint8_t fake_hmac_root[32];
int fake_hmac_last_key = -1;
uint8_t fake_hmac_last_msg[256];
size_t fake_hmac_last_msg_len;
int fake_hmac_calls;

fake_part_t fake_parts[FAKE_MAX_PARTITIONS];
int fake_parts_count;
const esp_partition_t *fake_running;
int fake_image_verify_calls;
int fake_image_verify_last_mode;
uint32_t fake_image_verify_last_offset;
uint32_t fake_image_verify_last_size;

void fake_reset(void)
{
    memset(fake_nvs, 0, sizeof(fake_nvs));
    fake_nvs_ns_count = 0;
    fake_set_fail_next = 0;
    fake_commit_fail_next = 0;
    fake_get_fail_next = 0;
    fake_truncate_next = 0;
    fake_open_fail_next = 0;
    for (unsigned i = 0; i < sizeof(fake_hmac_root); i++) {
        fake_hmac_root[i] = (uint8_t)(0x40u + i);
    }
    fake_hmac_last_key = -1;
    memset(fake_hmac_last_msg, 0, sizeof(fake_hmac_last_msg));
    fake_hmac_last_msg_len = 0;
    fake_hmac_calls = 0;
    memset(fake_parts, 0, sizeof(fake_parts));
    fake_parts_count = 0;
    fake_running = NULL;
    fake_image_verify_calls = 0;
    fake_image_verify_last_mode = -1;
    fake_image_verify_last_offset = 0;
    fake_image_verify_last_size = 0;
}

fake_nvs_ns_t *fake_ns(const char *name)
{
    for (int i = 0; i < fake_nvs_ns_count; i++) {
        if (fake_nvs[i].used && strncmp(fake_nvs[i].name, name,
                                        sizeof(fake_nvs[i].name)) == 0) {
            return &fake_nvs[i];
        }
    }
    return NULL;
}

fake_nvs_blob_t *fake_blob(const char *name, const char *key)
{
    fake_nvs_ns_t *ns = fake_ns(name);
    if (ns == NULL) {
        return NULL;
    }
    for (int i = 0; i < FAKE_MAX_BLOBS; i++) {
        if (ns->blobs[i].used &&
            strncmp(ns->blobs[i].key, key, sizeof(ns->blobs[i].key)) == 0) {
            return &ns->blobs[i];
        }
    }
    return NULL;
}

int fake_store(const char *name, const char *key, const void *data, size_t len)
{
    fake_nvs_ns_t *ns = fake_ns(name);
    if (ns == NULL) {
        if (fake_nvs_ns_count >= FAKE_MAX_NAMESPACES) {
            return 0;
        }
        ns = &fake_nvs[fake_nvs_ns_count++];
        ns->used = 1;
        strncpy(ns->name, name, sizeof(ns->name) - 1);
    }
    fake_nvs_blob_t *blob = fake_blob(name, key);
    if (blob == NULL) {
        for (int i = 0; i < FAKE_MAX_BLOBS; i++) {
            if (!ns->blobs[i].used) {
                blob = &ns->blobs[i];
                blob->used = 1;
                strncpy(blob->key, key, sizeof(blob->key) - 1);
                break;
            }
        }
    }
    if (blob == NULL || len > sizeof(blob->data)) {
        return 0;
    }
    memcpy(blob->data, data, len);
    blob->len = len;
    return 1;
}

// --------------------------------------------------------------------- NVS --

esp_err_t nvs_open(const char *name, nvs_open_mode_t open_mode,
                   nvs_handle_t *out_handle)
{
    (void)open_mode;
    if (name == NULL || out_handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (fake_open_fail_next > 0) {
        fake_open_fail_next--;
        return ESP_FAIL;
    }
    fake_nvs_ns_t *ns = fake_ns(name);
    if (ns == NULL) {
        if (fake_nvs_ns_count >= FAKE_MAX_NAMESPACES) {
            return ESP_ERR_NVS_NOT_FOUND;
        }
        ns = &fake_nvs[fake_nvs_ns_count];
        ns->used = 1;
        strncpy(ns->name, name, sizeof(ns->name) - 1);
        *out_handle = (nvs_handle_t)fake_nvs_ns_count;
        fake_nvs_ns_count++;
        return ESP_OK;
    }
    for (int i = 0; i < fake_nvs_ns_count; i++) {
        if (&fake_nvs[i] == ns) {
            *out_handle = (nvs_handle_t)i;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

void nvs_close(nvs_handle_t handle)
{
    (void)handle;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out_value,
                       size_t *length)
{
    if (fake_get_fail_next > 0) {
        fake_get_fail_next--;
        return ESP_FAIL;
    }
    if (handle >= (nvs_handle_t)fake_nvs_ns_count || key == NULL ||
        length == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    fake_nvs_blob_t *blob = fake_blob(fake_nvs[handle].name, key);
    if (blob == NULL) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    if (out_value == NULL) {
        *length = blob->len;
        return ESP_OK;
    }
    if (*length < blob->len) {
        *length = blob->len;
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(out_value, blob->data, blob->len);
    *length = blob->len;
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key,
                       const void *value, size_t length)
{
    if (fake_set_fail_next > 0) {
        fake_set_fail_next--;
        return ESP_FAIL;
    }
    if (handle >= (nvs_handle_t)fake_nvs_ns_count || key == NULL ||
        value == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t stored = length;
    if (fake_truncate_next > 0) {
        fake_truncate_next--;
        stored = length > 0u ? length - 1u : 0u;
    }
    if (!fake_store(fake_nvs[handle].name, key, value, stored)) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle)
{
    (void)handle;
    if (fake_commit_fail_next > 0) {
        fake_commit_fail_next--;
        return ESP_FAIL;
    }
    return ESP_OK;
}

// -------------------------------------------------------------------- HMAC --

esp_err_t esp_hmac_calculate(hmac_key_id_t key_id, const uint8_t *message,
                             int message_len, uint8_t *result)
{
    if (message == NULL || result == NULL || message_len < 0) {
        return ESP_ERR_INVALID_ARG;
    }
    fake_hmac_last_key = (int)key_id;
    fake_hmac_calls++;
    size_t copy = (size_t)message_len;
    if (copy > sizeof(fake_hmac_last_msg)) {
        copy = sizeof(fake_hmac_last_msg);
    }
    memcpy(fake_hmac_last_msg, message, copy);
    fake_hmac_last_msg_len = (size_t)message_len;
    fake_hmac_sha256(fake_hmac_root, sizeof(fake_hmac_root), message,
                     (size_t)message_len, result);
    return ESP_OK;
}

// ----------------------------------------------------------------- mbedTLS --

static const mbedtls_md_info_t sha256_info = {MBEDTLS_MD_SHA256};

const mbedtls_md_info_t *mbedtls_md_info_from_type(mbedtls_md_type_t md_type)
{
    return md_type == MBEDTLS_MD_SHA256 ? &sha256_info : NULL;
}

int mbedtls_md_hmac(const mbedtls_md_info_t *md_info, const unsigned char *key,
                    size_t keylen, const unsigned char *input, size_t ilen,
                    unsigned char *output)
{
    if (md_info != &sha256_info || output == NULL ||
        (key == NULL && keylen > 0u) || (input == NULL && ilen > 0u)) {
        return -1;
    }
    fake_hmac_sha256(key, keylen, input, ilen, output);
    return 0;
}

int mbedtls_sha256(const unsigned char *input, size_t ilen,
                   unsigned char output[32], int is224)
{
    if (output == NULL || is224) {
        return -1;
    }
    fake_sha256(input, ilen, output);
    return 0;
}

// --------------------------------------------------------------- partition --

uint32_t esp_rom_crc32_le(uint32_t crc, uint8_t const *buf, uint32_t len)
{
    crc = ~crc;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (unsigned bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

fake_part_t *fake_add_part(esp_partition_type_t type,
                           esp_partition_subtype_t subtype, uint32_t address,
                           uint32_t size)
{
    if (fake_parts_count >= FAKE_MAX_PARTITIONS) {
        return NULL;
    }
    fake_part_t *part = &fake_parts[fake_parts_count++];
    memset(part, 0, sizeof(*part));
    part->present = 1;
    part->part.address = address;
    part->part.size = size;
    part->part.type = type;
    part->part.subtype = subtype;
    part->desc_ok = 1;
    part->image_ok = 1;
    return part;
}

fake_part_t *fake_find_part(esp_partition_type_t type,
                            esp_partition_subtype_t subtype)
{
    for (int i = 0; i < fake_parts_count; i++) {
        if (fake_parts[i].present && fake_parts[i].part.type == type &&
            fake_parts[i].part.subtype == subtype) {
            return &fake_parts[i];
        }
    }
    return NULL;
}

const esp_partition_t *esp_partition_find_first(esp_partition_type_t type,
                                                esp_partition_subtype_t subtype,
                                                const char *label)
{
    (void)label;
    fake_part_t *part = fake_find_part(type, subtype);
    return part == NULL ? NULL : &part->part;
}

esp_err_t esp_partition_read(const esp_partition_t *partition, size_t src_offset,
                             void *dst, size_t size)
{
    if (partition == NULL || dst == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    for (int i = 0; i < fake_parts_count; i++) {
        fake_part_t *part = &fake_parts[i];
        if (part->part.address == partition->address &&
            part->part.size == partition->size) {
            if (src_offset + size > sizeof(part->data) ||
                src_offset + size > part->data_len) {
                return ESP_ERR_INVALID_ARG;
            }
            memcpy(dst, part->data + src_offset, size);
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

void fake_set_otadata(uint32_t seq0, uint32_t state0, int valid0,
                      uint32_t seq1, uint32_t state1, int valid1)
{
    fake_part_t *part = fake_find_part(ESP_PARTITION_TYPE_DATA,
                                       ESP_PARTITION_SUBTYPE_DATA_OTA);
    if (part == NULL) {
        part = fake_add_part(ESP_PARTITION_TYPE_DATA,
                             ESP_PARTITION_SUBTYPE_DATA_OTA, 0x9000, 0x2000);
    }
    esp_ota_select_entry_t entries[2];
    memset(entries, 0, sizeof(entries));
    entries[0].ota_seq = seq0;
    entries[0].ota_state = state0;
    entries[1].ota_seq = seq1;
    entries[1].ota_state = state1;
    for (int i = 0; i < 2; i++) {
        int valid = i == 0 ? valid0 : valid1;
        if (valid) {
            entries[i].crc = esp_rom_crc32_le(
                UINT32_MAX, (const uint8_t *)&entries[i].ota_seq,
                sizeof(entries[i].ota_seq));
        } else {
            entries[i].crc = 0xDEADBEEFu;
        }
    }
    // ESP-IDF stores the two entries in separate 4 KiB sectors. Mirroring the
    // real layout is what lets the host probe catch a port that reads them
    // contiguously.
    memset(part->data, 0xFF, sizeof(part->data));
    memcpy(part->data, &entries[0], sizeof(entries[0]));
    memcpy(part->data + 0x1000, &entries[1], sizeof(entries[1]));
    part->data_len = sizeof(part->data);
}

const esp_partition_t *esp_ota_get_running_partition(void)
{
    return fake_running;
}

esp_err_t esp_ota_get_partition_description(const esp_partition_t *partition,
                                            esp_app_desc_t *app_desc)
{
    if (partition == NULL || app_desc == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    for (int i = 0; i < fake_parts_count; i++) {
        fake_part_t *part = &fake_parts[i];
        if (part->part.address == partition->address &&
            part->part.size == partition->size) {
            if (!part->desc_ok) {
                return ESP_FAIL;
            }
            memset(app_desc, 0, sizeof(*app_desc));
            app_desc->magic_word = ESP_APP_DESC_MAGIC_WORD;
            app_desc->secure_version = part->secure_version;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

esp_err_t esp_image_verify(esp_image_load_mode_t mode,
                           const esp_partition_pos_t *part,
                           esp_image_metadata_t *data)
{
    fake_image_verify_calls++;
    fake_image_verify_last_mode = (int)mode;
    fake_image_verify_last_offset = part == NULL ? 0 : part->offset;
    fake_image_verify_last_size = part == NULL ? 0 : part->size;
    if (part == NULL || data == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    for (int i = 0; i < fake_parts_count; i++) {
        fake_part_t *candidate = &fake_parts[i];
        if (candidate->part.address == part->offset &&
            candidate->part.size == part->size) {
            if (!candidate->image_ok) {
                return ESP_FAIL;
            }
            memset(data, 0, sizeof(*data));
            data->image_len = 0x1000u;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}
