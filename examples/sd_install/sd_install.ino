// SPDX-License-Identifier: GPL-3.0-only
// SD installer: receive a file over USB serial and write it to the card.
//
// The host has no SD reader, so model 2 has to reach the card through the
// board. This sketch is deliberately small and has no runtime dependency: it
// mounts the card with the same 1-bit SDMMC pins the library uses, then speaks
// a tiny line protocol on USB CDC.
//
// File I/O is plain POSIX on the VFS mount at /sdcard, not the Arduino SD
// object. The SD object mounts at /sd, so mixing the two would write to a
// different place than the runtime reads.
//
// Host side: tools/sd_install.py
//
//   INSTALL <bytes> <sha256-hex> <path>   write exactly <bytes> to <path>
//   SHA <path>                            hash a file already on the card
//   LS <dir>                              list a directory
//   RM <path>                             remove a file
//   MKDIR <path>                          create a directory (idempotent)
//   INFO                                  mount state
//
// Every reply is one line, so the host can wait for it without guessing.
// The SHA-256 is computed while the bytes are written and compared with the
// value the host sent; a mismatch removes the partial file.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <driver/sdmmc_host.h>
#include <esp_err.h>
#include <esp_vfs_fat.h>
#include <mbedtls/sha256.h>
#include <sdmmc_cmd.h>

static const int PIN_CMD = 38;
static const int PIN_CLK = 39;
static const int PIN_D0 = 40;

static sdmmc_card_t *g_card = nullptr;
static esp_err_t g_mountErr = ESP_OK;

static bool mountCard() {
  struct stat st;
  if (stat("/sdcard", &st) == 0) {
    return true;
  }
  esp_vfs_fat_sdmmc_mount_config_t mc = {};
  mc.format_if_mount_failed = false;
  mc.max_files = 5;
  mc.allocation_unit_size = 16 * 1024;

  sdmmc_host_t host = SDMMC_HOST_DEFAULT();
  host.max_freq_khz = 40000;

  sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
  slot.width = 1;
  slot.clk = (gpio_num_t)PIN_CLK;
  slot.cmd = (gpio_num_t)PIN_CMD;
  slot.d0 = (gpio_num_t)PIN_D0;
  slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

  esp_err_t err = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mc,
                                          &g_card);
  g_mountErr = err;
  if (err == ESP_ERR_INVALID_STATE) {
    g_card = nullptr;
    return true;
  }
  return err == ESP_OK;
}

static void hexOf(const uint8_t *in, size_t n, char *out) {
  static const char *d = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) {
    out[i * 2] = d[in[i] >> 4];
    out[i * 2 + 1] = d[in[i] & 15];
  }
  out[n * 2] = '\0';
}

// Read one LF-terminated line into buf. Returns false on timeout.
static bool readLine(char *buf, size_t cap, uint32_t timeoutMs) {
  size_t n = 0;
  uint32_t start = millis();
  while (millis() - start < timeoutMs) {
    while (Serial.available()) {
      int c = Serial.read();
      if (c < 0) {
        break;
      }
      if (c == '\n') {
        buf[n] = '\0';
        return true;
      }
      if (c != '\r' && n + 1 < cap) {
        buf[n++] = (char)c;
      }
      start = millis();
    }
    delay(1);
  }
  buf[n] = '\0';
  return n > 0;
}

static void install(const char *args) {
  unsigned long bytes = 0;
  char want[65];
  char path[128];
  if (sscanf(args, "%lu %64s %127s", &bytes, want, path) != 3 ||
      bytes == 0 || bytes > 4UL * 1024 * 1024) {
    Serial.println("ERR args");
    return;
  }
  if (path[0] != '/') {
    Serial.println("ERR path");
    return;
  }

  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0) {
    Serial.printf("ERR open %d\n", errno);
    return;
  }

  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  mbedtls_sha256_starts(&sha, 0);

  Serial.println("READY");
  uint8_t buf[4096];
  unsigned long written = 0;
  while (written < bytes) {
    // Chunked with a per-chunk acknowledgement. A single 150 KB write would
    // overrun the USB CDC receive buffer while the card is being written.
    char cmd[32];
    if (!readLine(cmd, sizeof(cmd), 15000) || strncmp(cmd, "DATA ", 5) != 0) {
      close(fd);
      unlink(path);
      mbedtls_sha256_free(&sha);
      Serial.println("ERR chunk");
      return;
    }
    unsigned long n = strtoul(cmd + 5, nullptr, 10);
    if (n == 0 || n > sizeof(buf) || written + n > bytes) {
      close(fd);
      unlink(path);
      mbedtls_sha256_free(&sha);
      Serial.println("ERR chunklen");
      return;
    }
    size_t got = Serial.readBytes(buf, n);
    if (got != n) {
      close(fd);
      unlink(path);
      mbedtls_sha256_free(&sha);
      Serial.println("ERR short");
      return;
    }
    ssize_t put = write(fd, buf, got);
    if (put != (ssize_t)got) {
      close(fd);
      unlink(path);
      mbedtls_sha256_free(&sha);
      Serial.printf("ERR write %d\n", (int)put);
      return;
    }
    mbedtls_sha256_update(&sha, buf, got);
    written += got;
    Serial.println("ACK");
  }
  close(fd);

  uint8_t digest[32];
  char have[65];
  mbedtls_sha256_finish(&sha, digest);
  mbedtls_sha256_free(&sha);
  hexOf(digest, sizeof(digest), have);

  if (strcasecmp(have, want) != 0) {
    unlink(path);
    Serial.printf("ERR sha %s\n", have);
    return;
  }
  Serial.printf("OK %lu %s\n", bytes, have);
}

static void shaFile(const char *path) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    Serial.printf("ERR open %d\n", errno);
    return;
  }
  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  mbedtls_sha256_starts(&sha, 0);
  uint8_t buf[4096];
  size_t total = 0;
  ssize_t n;
  while ((n = read(fd, buf, sizeof(buf))) > 0) {
    mbedtls_sha256_update(&sha, buf, (size_t)n);
    total += (size_t)n;
  }
  close(fd);
  if (n < 0) {
    mbedtls_sha256_free(&sha);
    Serial.println("ERR read");
    return;
  }
  uint8_t digest[32];
  char have[65];
  mbedtls_sha256_finish(&sha, digest);
  mbedtls_sha256_free(&sha);
  hexOf(digest, sizeof(digest), have);
  Serial.printf("OK %u %s\n", (unsigned)total, have);
}

static void list(const char *dir) {
  DIR *d = opendir(dir);
  if (!d) {
    Serial.printf("ERR opendir %d\n", errno);
    return;
  }
  struct dirent *e;
  while ((e = readdir(d)) != nullptr) {
    char full[448];
    snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
    struct stat st;
    unsigned size = stat(full, &st) == 0 ? (unsigned)st.st_size : 0;
    Serial.printf("ENTRY %s %u\n", e->d_name, size);
  }
  closedir(d);
  Serial.println("OK list");
}

void setup() {
  Serial.begin(921600);
  // Wait briefly for the host to attach; the board is on USB CDC.
  uint32_t start = millis();
  while (!Serial && millis() - start < 3000) {
    delay(10);
  }
  bool mounted = mountCard();
  Serial.printf("INSTALLER ready mount=%d err=%s\n", mounted ? 1 : 0,
                esp_err_to_name(g_mountErr));
}

void loop() {
  static char line[192];
  if (!readLine(line, sizeof(line), 1000)) {
    return;
  }
  if (strncmp(line, "INSTALL ", 8) == 0) {
    install(line + 8);
  } else if (strncmp(line, "SHA ", 4) == 0) {
    shaFile(line + 4);
  } else if (strncmp(line, "LS ", 3) == 0) {
    list(line + 3);
  } else if (strncmp(line, "RM ", 3) == 0) {
    Serial.println(unlink(line + 3) == 0 ? "OK rm" : "ERR rm");
  } else if (strncmp(line, "MKDIR ", 6) == 0) {
    int rc = mkdir(line + 6, 0777);
    Serial.println((rc == 0 || errno == EEXIST) ? "OK mkdir" : "ERR mkdir");
  } else if (strcmp(line, "INFO") == 0) {
    struct stat st;
    bool have = stat("/sdcard", &st) == 0;
    Serial.printf("OK info mount=%d stat=%d err=%s\n", g_card ? 1 : 0,
                  have ? 1 : 0, esp_err_to_name(g_mountErr));
  } else if (strcmp(line, "PING") == 0) {
    Serial.println("PONG");
  } else {
    Serial.println("ERR cmd");
  }
}
