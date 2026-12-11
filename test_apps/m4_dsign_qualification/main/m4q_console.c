// SPDX-License-Identifier: GPL-3.0-only
// Small UART console helpers for the qualification application.

#include "m4q_console.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

bool m4q_console_read_line(char *line, size_t cap)
{
    if (line == NULL || cap < 2u) {
        return false;
    }
    if (fgets(line, (int)cap, stdin) == NULL) {
        return false;
    }
    size_t len = strlen(line);
    while (len > 0u && (line[len - 1u] == '\n' || line[len - 1u] == '\r')) {
        line[--len] = '\0';
    }
    // A full buffer with no newline means the operator typed more than we can
    // hold; drain the rest and reject the line.
    if (len + 1u == cap && len > 0u) {
        int c;
        while ((c = fgetc(stdin)) != EOF && c != '\n') {
        }
        return false;
    }
    return true;
}

bool m4q_console_parse_token(const char *text, uint8_t out[32])
{
    if (text == NULL || out == NULL || strlen(text) != 64u) {
        return false;
    }
    bool nonzero = false;
    for (size_t i = 0; i < 32u; i++) {
        int hi = hex_value(text[i * 2u]);
        int lo = hex_value(text[i * 2u + 1u]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
        if (out[i] != 0u) {
            nonzero = true;
        }
    }
    return nonzero;
}

bool m4q_console_parse_mac(const char *text, uint8_t out[6])
{
    char compact[13];
    size_t at = 0;

    if (text == NULL || out == NULL) {
        return false;
    }
    for (const char *p = text; *p != '\0'; p++) {
        if (*p == ':' || *p == '-') {
            continue;
        }
        if (!isxdigit((unsigned char)*p) || at >= sizeof(compact) - 1u) {
            return false;
        }
        compact[at++] = *p;
    }
    compact[at] = '\0';
    if (at != 12u) {
        return false;
    }
    for (size_t i = 0; i < 6u; i++) {
        int hi = hex_value(compact[i * 2u]);
        int lo = hex_value(compact[i * 2u + 1u]);
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

size_t m4q_console_parse_hex(const char *text, uint8_t *out, size_t cap)
{
    size_t len;

    if (text == NULL || out == NULL) {
        return 0u;
    }
    len = strlen(text);
    if (len == 0u || (len % 2u) != 0u || (len / 2u) > cap) {
        return 0u;
    }
    for (size_t i = 0; i < len / 2u; i++) {
        int hi = hex_value(text[i * 2u]);
        int lo = hex_value(text[i * 2u + 1u]);
        if (hi < 0 || lo < 0) {
            return 0u;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return len / 2u;
}

void m4q_console_print_hex(const char *label, const uint8_t *data, size_t len)
{
    if (label != NULL) {
        printf("%s", label);
    }
    for (size_t i = 0; i < len; i++) {
        printf("%02x", data[i]);
    }
    printf("\n");
}

void m4q_console_print_mac(const char *label, const uint8_t mac[6])
{
    if (label != NULL) {
        printf("%s", label);
    }
    printf("%02x:%02x:%02x:%02x:%02x:%02x\n", mac[0], mac[1], mac[2], mac[3],
           mac[4], mac[5]);
}

bool m4q_console_mac_equal(const uint8_t a[6], const uint8_t b[6])
{
    if (a == NULL || b == NULL) {
        return false;
    }
    return memcmp(a, b, 6u) == 0;
}
