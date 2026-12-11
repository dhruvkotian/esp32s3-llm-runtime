// SPDX-License-Identifier: GPL-3.0-only
// Parser for the line-oriented factory manifest. See the header.

#include "m4_preflight_manifest.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

static char *trim(char *s)
{
    char *end;

    while (*s != '\0' && isspace((unsigned char)*s)) {
        s++;
    }
    end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) {
        end--;
    }
    *end = '\0';
    return s;
}

static bool name_char(char c)
{
    return isalnum((unsigned char)c) || c == '_' || c == '.';
}

static bool word_is(const char *s, const char *word)
{
    while (*s != '\0' && *word != '\0') {
        if (tolower((unsigned char)*s) != *word) {
            return false;
        }
        s++;
        word++;
    }
    return *s == '\0' && *word == '\0';
}

static bool parse_value(const char *s, int64_t *out)
{
    bool neg = false;
    int base = 10;
    int64_t value = 0;

    if (word_is(s, "true") || word_is(s, "yes") || word_is(s, "on")) {
        *out = 1;
        return true;
    }
    if (word_is(s, "false") || word_is(s, "no") || word_is(s, "off")) {
        *out = 0;
        return true;
    }

    if (*s == '+' || *s == '-') {
        neg = *s == '-';
        s++;
    }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        s += 2;
    } else if (s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) {
        base = 2;
        s += 2;
    }
    if (*s == '\0') {
        return false;
    }

    for (; *s != '\0'; s++) {
        int digit;

        if (*s >= '0' && *s <= '9') {
            digit = *s - '0';
        } else if (*s >= 'a' && *s <= 'f') {
            digit = *s - 'a' + 10;
        } else if (*s >= 'A' && *s <= 'F') {
            digit = *s - 'A' + 10;
        } else {
            return false;
        }
        if (digit >= base) {
            return false;
        }
        if (value > (INT64_MAX - digit) / base) {
            return false;
        }
        value = value * base + digit;
    }

    *out = neg ? -value : value;
    return true;
}

bool m4_manifest_parse(m4_manifest_t *out, const char *text, size_t len,
                       char *err, size_t err_cap)
{
    size_t pos = 0;
    unsigned line = 0;

    if (out == NULL || (text == NULL && len != 0)) {
        if (err != NULL && err_cap > 0) {
            snprintf(err, err_cap, "invalid arguments");
        }
        return false;
    }
    out->count = 0;

    while (pos < len) {
        const char *start = text + pos;
        const char *nl = memchr(start, '\n', len - pos);
        size_t n = nl != NULL ? (size_t)(nl - start) : len - pos;
        char linebuf[256];
        char *s;
        char *eq;
        char *name;
        char *value;
        int64_t parsed;
        size_t i;

        pos += n + (nl != NULL ? 1 : 0);
        line++;

        if (n >= sizeof(linebuf)) {
            if (err != NULL && err_cap > 0) {
                snprintf(err, err_cap, "line %u is too long", line);
            }
            return false;
        }
        memcpy(linebuf, start, n);
        linebuf[n] = '\0';
        if (n > 0 && linebuf[n - 1] == '\r') {
            linebuf[n - 1] = '\0';
        }

        s = strchr(linebuf, '#');
        if (s != NULL) {
            *s = '\0';
        }
        s = trim(linebuf);
        if (*s == '\0') {
            continue;
        }

        eq = strchr(s, '=');
        if (eq == NULL) {
            if (err != NULL && err_cap > 0) {
                snprintf(err, err_cap, "line %u has no '='", line);
            }
            return false;
        }
        *eq = '\0';
        name = trim(s);
        value = trim(eq + 1);

        if (*name == '\0' || strlen(name) >= M4_MANIFEST_NAME_MAX) {
            if (err != NULL && err_cap > 0) {
                snprintf(err, err_cap, "line %u has an invalid name", line);
            }
            return false;
        }
        for (i = 0; name[i] != '\0'; i++) {
            if (!name_char(name[i])) {
                if (err != NULL && err_cap > 0) {
                    snprintf(err, err_cap, "line %u has an invalid name", line);
                }
                return false;
            }
        }
        if (!parse_value(value, &parsed)) {
            if (err != NULL && err_cap > 0) {
                snprintf(err, err_cap, "line %u has an invalid value", line);
            }
            return false;
        }
        if (m4_manifest_get(out, name, NULL)) {
            if (err != NULL && err_cap > 0) {
                snprintf(err, err_cap, "line %u duplicates '%s'", line, name);
            }
            return false;
        }
        if (out->count >= M4_MANIFEST_MAX_ENTRIES) {
            if (err != NULL && err_cap > 0) {
                snprintf(err, err_cap, "too many entries");
            }
            return false;
        }

        memcpy(out->entries[out->count].name, name, strlen(name) + 1);
        out->entries[out->count].value = parsed;
        out->count++;
    }

    if (err != NULL && err_cap > 0) {
        err[0] = '\0';
    }
    return true;
}

bool m4_manifest_get(const m4_manifest_t *m, const char *name, int64_t *out)
{
    size_t i;

    if (m == NULL || name == NULL) {
        return false;
    }
    for (i = 0; i < m->count; i++) {
        if (strcmp(m->entries[i].name, name) == 0) {
            if (out != NULL) {
                *out = m->entries[i].value;
            }
            return true;
        }
    }
    return false;
}
