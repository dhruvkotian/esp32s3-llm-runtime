// SPDX-License-Identifier: GPL-3.0-only
// Test hooks for the fake ESP-IDF APIs used by the host port probes.

#ifndef PORT_FAKES_H
#define PORT_FAKES_H

#include <stddef.h>
#include <stdint.h>

#include "esp_partition.h"

#define FAKE_MAX_NAMESPACES 8
#define FAKE_MAX_BLOBS 8
#define FAKE_MAX_PARTITIONS 8

typedef struct {
    char key[16];
    int used;
    uint8_t data[512];
    size_t len;
} fake_nvs_blob_t;

typedef struct {
    char name[16];
    int used;
    fake_nvs_blob_t blobs[FAKE_MAX_BLOBS];
} fake_nvs_ns_t;

extern fake_nvs_ns_t fake_nvs[FAKE_MAX_NAMESPACES];
extern int fake_nvs_ns_count;

// Failure injection, consumed one at a time.
extern int fake_set_fail_next;
extern int fake_commit_fail_next;
extern int fake_get_fail_next;
extern int fake_truncate_next;
extern int fake_open_fail_next;

// HMAC peripheral observation.
extern uint8_t fake_hmac_root[32];
extern int fake_hmac_last_key;
extern uint8_t fake_hmac_last_msg[256];
extern size_t fake_hmac_last_msg_len;
extern int fake_hmac_calls;

typedef struct {
    int present;
    esp_partition_t part;
    // Large enough for the two 4 KiB otadata sectors, not just the 32-byte
    // entries. The bootloader spaces the entries by SPI_SEC_SIZE.
    uint8_t data[0x2000];
    size_t data_len;
    int desc_ok;
    uint32_t secure_version;
    int image_ok;
} fake_part_t;

extern fake_part_t fake_parts[FAKE_MAX_PARTITIONS];
extern int fake_parts_count;
extern const esp_partition_t *fake_running;
extern int fake_image_verify_calls;
extern int fake_image_verify_last_mode;
extern uint32_t fake_image_verify_last_offset;
extern uint32_t fake_image_verify_last_size;

void fake_reset(void);
fake_nvs_ns_t *fake_ns(const char *name);
fake_nvs_blob_t *fake_blob(const char *name, const char *key);
int fake_store(const char *name, const char *key, const void *data, size_t len);

fake_part_t *fake_add_part(esp_partition_type_t type,
                           esp_partition_subtype_t subtype, uint32_t address,
                           uint32_t size);
fake_part_t *fake_find_part(esp_partition_type_t type,
                            esp_partition_subtype_t subtype);
void fake_set_otadata(uint32_t seq0, uint32_t state0, int valid0,
                      uint32_t seq1, uint32_t state1, int valid1);

#endif
