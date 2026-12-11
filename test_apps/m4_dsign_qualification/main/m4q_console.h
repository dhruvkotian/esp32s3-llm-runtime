// SPDX-License-Identifier: GPL-3.0-only
// Small UART console helpers for the qualification application.

#ifndef M4Q_CONSOLE_H
#define M4Q_CONSOLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Read one line from the console. Blocks until a line is available and strips
// the trailing newline. Returns false when the line does not fit in cap.
bool m4q_console_read_line(char *line, size_t cap);

// Parse a 64-character hex string into 32 bytes. Rejects any other length or
// character and rejects an all-zero token.
bool m4q_console_parse_token(const char *text, uint8_t out[32]);

// Parse a MAC in the form 7ce8b1b047a4 or 7c:e8:b1:b0:47:a4.
bool m4q_console_parse_mac(const char *text, uint8_t out[6]);

// Parse a hex string of even length into out. Returns the byte count or 0 on
// error.
size_t m4q_console_parse_hex(const char *text, uint8_t *out, size_t cap);

void m4q_console_print_hex(const char *label, const uint8_t *data, size_t len);
void m4q_console_print_mac(const char *label, const uint8_t mac[6]);
bool m4q_console_mac_equal(const uint8_t a[6], const uint8_t b[6]);

#endif
