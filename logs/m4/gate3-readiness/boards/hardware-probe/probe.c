/* Read-only board probe: chip identity, SD card check and camera SCCB scan.
 *
 * It never writes to the card, never writes an eFuse and mounts no filesystem.
 * The card is initialised with the raw sdmmc driver and sectors are read only.
 *
 * SD pins follow the runtime's validated S3-CAM profile: CMD 38, CLK 39, D0 40,
 * 1-bit, internal pull-ups. The camera SCCB pins are SIOD 4 and SIOC 5, the
 * common ESP32-S3 WROOM CAM mapping.
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <inttypes.h>

#include "esp_chip_info.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "driver/sdmmc_host.h"
#include "driver/i2c.h"
#include "driver/ledc.h"
#include "sdmmc_cmd.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define PIN_CMD 38
#define PIN_CLK 39
#define PIN_D0  40
#define PIN_SIOD 4
#define PIN_SIOC 5

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void print_identity(void)
{
    esp_chip_info_t info;
    esp_chip_info(&info);
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);

    printf("\nPROBE START\n");
    printf("PROBE_BOARD mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    printf("PROBE chip=esp32s3 cores=%d rev=%d.%d\n",
           info.cores, info.revision / 100, info.revision % 100);
    printf("PROBE idf=%s\n", esp_get_idf_version());
    printf("PROBE reset_reason=%d\n", (int)esp_reset_reason());
}

static const char *fs_name(const uint8_t *b)
{
    if (memcmp(b + 3, "EXFAT   ", 8) == 0) return "exFAT";
    if (memcmp(b + 0x52, "FAT32   ", 8) == 0) return "FAT32";
    if (memcmp(b + 0x36, "FAT16   ", 8) == 0) return "FAT16";
    if (memcmp(b + 0x36, "FAT12   ", 8) == 0) return "FAT12";
    return "unknown";
}

static void parse_boot_sector(const uint8_t *b)
{
    uint32_t bps = le16(b + 11);
    uint32_t spc = b[13];
    uint32_t reserved = le16(b + 14);
    uint32_t fats = b[16];
    uint32_t total = le16(b + 0x13);
    if (total == 0) total = le32(b + 0x20);

    printf("PROBE_SD fs=%s\n", fs_name(b));
    printf("PROBE_SD bytes_per_sector=%" PRIu32 " sectors_per_cluster=%" PRIu32
           " reserved=%" PRIu32 " fats=%" PRIu32 " total_sectors=%" PRIu32 "\n",
           bps, spc, reserved, fats, total);
    if (bps && spc && total) {
        uint64_t bytes = (uint64_t)bps * total;
        printf("PROBE_SD volume_bytes=%" PRIu64 "\n", bytes);
        printf("PROBE_SD volume_gib=%" PRIu64 "\n", bytes / (1024ULL * 1024ULL * 1024ULL));
    }
}

static void sd_sector0(const sdmmc_card_t *card)
{
    uint8_t *b = (uint8_t *)malloc(512);
    if (!b) {
        printf("PROBE_SD sector0=no-memory\n");
        return;
    }
    if (sdmmc_read_sectors(card, b, 0, 1) != ESP_OK) {
        printf("PROBE_SD sector0=READ-FAIL\n");
        free(b);
        return;
    }
    printf("PROBE_SD sector0=");
    for (int i = 0; i < 16; i++) printf("%02x", b[i]);
    printf("\n");
    printf("PROBE_SD mbr_signature=%s\n",
           (b[0x1FE] == 0x55 && b[0x1FF] == 0xAA) ? "55AA" : "none");

    int found = 0;
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = b + 0x1BE + i * 16;
        uint8_t ptype = e[4];
        uint32_t lba = le32(e + 8);
        uint32_t count = le32(e + 12);
        if (ptype == 0 || count == 0) continue;
        found++;
        printf("PROBE_SD mbr_entry=%d type=0x%02x lba=%" PRIu32
               " sectors=%" PRIu32 "\n", i, ptype, lba, count);
    }

    if (found == 0) {
        parse_boot_sector(b);
    } else {
        const uint8_t *e = b + 0x1BE;
        uint32_t lba = le32(e + 8);
        if (sdmmc_read_sectors(card, b, lba, 1) == ESP_OK) {
            printf("PROBE_SD boot_sector_at=%" PRIu32 "\n", lba);
            parse_boot_sector(b);
        } else {
            printf("PROBE_SD boot_sector_at=%" PRIu32 " READ-FAIL\n", lba);
        }
    }
    free(b);
}

static bool try_freq(int attempt, uint32_t freq_khz)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = freq_khz;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = (gpio_num_t)PIN_CLK;
    slot.cmd = (gpio_num_t)PIN_CMD;
    slot.d0 = (gpio_num_t)PIN_D0;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    printf("PROBE_SD attempt=%d freq_khz=%" PRIu32 " pins=cmd%d clk%d d0%d width=1\n",
           attempt, freq_khz, PIN_CMD, PIN_CLK, PIN_D0);

    if (sdmmc_host_init() != ESP_OK) {
        printf("PROBE_SD host_init=FAIL\n");
        return false;
    }
    if (sdmmc_host_init_slot(SDMMC_HOST_SLOT_1, &slot) != ESP_OK) {
        printf("PROBE_SD slot_init=FAIL\n");
        sdmmc_host_deinit();
        return false;
    }

    sdmmc_card_t card;
    memset(&card, 0, sizeof(card));
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = sdmmc_card_init(&host, &card);
    int64_t dt = esp_timer_get_time() - t0;

    if (err != ESP_OK) {
        printf("PROBE_SD card_init=FAIL %s after_us=%lld\n",
               esp_err_to_name(err), (long long)dt);
        sdmmc_host_deinit();
        return false;
    }

    printf("PROBE_SD card_init=OK after_us=%lld\n", (long long)dt);
    sdmmc_card_print_info(stdout, &card);
    sd_sector0(&card);
    sdmmc_host_deinit();
    return true;
}

static esp_err_t sccb_read(uint8_t addr, uint16_t reg, int reg_bytes, uint8_t *val)
{
    i2c_cmd_handle_t c = i2c_cmd_link_create();
    i2c_master_start(c);
    i2c_master_write_byte(c, (addr << 1) | I2C_MASTER_WRITE, true);
    if (reg_bytes == 2) {
        i2c_master_write_byte(c, (uint8_t)(reg >> 8), true);
    }
    i2c_master_write_byte(c, (uint8_t)(reg & 0xFF), true);
    i2c_master_start(c);
    i2c_master_write_byte(c, (addr << 1) | I2C_MASTER_READ, true);
    i2c_master_read_byte(c, val, I2C_MASTER_NACK);
    i2c_master_stop(c);
    esp_err_t r = i2c_master_cmd_begin(I2C_NUM_0, c, 50 / portTICK_PERIOD_MS);
    i2c_cmd_link_delete(c);
    return r;
}

static void identify_sensor(uint8_t addr)
{
    uint8_t a = 0, b = 0, c = 0, d = 0;
    esp_err_t r1 = sccb_read(addr, 0x0A, 1, &a);
    esp_err_t r2 = sccb_read(addr, 0x0B, 1, &b);
    esp_err_t r3 = sccb_read(addr, 0x300A, 2, &c);
    esp_err_t r4 = sccb_read(addr, 0x300B, 2, &d);

    printf("PROBE_CAM id8=%s 0x%02x%02x\n",
           (r1 == ESP_OK && r2 == ESP_OK) ? "ok" : "fail", a, b);
    printf("PROBE_CAM id16=%s 0x%02x%02x\n",
           (r3 == ESP_OK && r4 == ESP_OK) ? "ok" : "fail", c, d);
}

static void start_xclk(void)
{
    ledc_timer_config_t t = {0};
    t.speed_mode = LEDC_LOW_SPEED_MODE;
    t.duty_resolution = LEDC_TIMER_1_BIT;
    t.timer_num = LEDC_TIMER_0;
    t.freq_hz = 20000000;
    t.clk_cfg = LEDC_AUTO_CLK;
    esp_err_t e1 = ledc_timer_config(&t);

    ledc_channel_config_t ch = {0};
    ch.gpio_num = 15;
    ch.speed_mode = LEDC_LOW_SPEED_MODE;
    ch.channel = LEDC_CHANNEL_0;
    ch.intr_type = LEDC_INTR_DISABLE;
    ch.timer_sel = LEDC_TIMER_0;
    ch.duty = 1;
    ch.hpoint = 0;
    esp_err_t e2 = ledc_channel_config(&ch);
    printf("PROBE_CAM xclk_gpio=15 timer=%s channel=%s\n",
           esp_err_to_name(e1), esp_err_to_name(e2));
    vTaskDelay(pdMS_TO_TICKS(50));
}

static void scan_sccb(void)
{
    start_xclk();
    i2c_config_t conf = {0};
    conf.mode = I2C_MODE_MASTER;
    conf.sda_io_num = PIN_SIOD;
    conf.scl_io_num = PIN_SIOC;
    conf.sda_pullup_en = GPIO_PULLUP_ENABLE;
    conf.scl_pullup_en = GPIO_PULLUP_ENABLE;
    conf.master.clk_speed = 100000;

    esp_err_t err = i2c_param_config(I2C_NUM_0, &conf);
    if (err != ESP_OK) {
        printf("PROBE_CAM i2c_config=FAIL %s\n", esp_err_to_name(err));
        return;
    }
    err = i2c_driver_install(I2C_NUM_0, I2C_MODE_MASTER, 0, 0, 0);
    if (err != ESP_OK) {
        printf("PROBE_CAM i2c_install=FAIL %s\n", esp_err_to_name(err));
        return;
    }

    int found = 0;
    for (uint8_t addr = 0x08; addr < 0x78; addr++) {
        i2c_cmd_handle_t cmd = i2c_cmd_link_create();
        i2c_master_start(cmd);
        i2c_master_write_byte(cmd, (addr << 1) | I2C_MASTER_WRITE, true);
        i2c_master_stop(cmd);
        esp_err_t r = i2c_master_cmd_begin(I2C_NUM_0, cmd, 50 / portTICK_PERIOD_MS);
        i2c_cmd_link_delete(cmd);
        if (r == ESP_OK) {
            printf("PROBE_CAM sccb_device=0x%02x\n", addr);
            identify_sensor(addr);
            found++;
        }
    }
    i2c_driver_delete(I2C_NUM_0);

    printf("PROBE_CAM sccb_pins=sda%d scl%d\n", PIN_SIOD, PIN_SIOC);
    printf("PROBE_CAM sccb_devices=%d\n", found);
    printf("PROBE_CAM result=%s\n", found ? "PRESENT" : "NOT-DETECTED");
}

void app_main(void)
{
    print_identity();

    bool ok = false;
    const uint32_t freqs[] = {40000, 20000, 4000};
    for (int i = 0; i < 3 && !ok; i++) {
        ok = try_freq(i + 1, freqs[i]);
    }
    printf("PROBE_SD result=%s\n", ok ? "PASS" : "FAIL");

    scan_sccb();

    printf("PROBE DONE\n");
    fflush(stdout);
}
