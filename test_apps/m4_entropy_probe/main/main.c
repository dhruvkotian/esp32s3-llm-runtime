/*
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * ESP32-S3 hardware entropy probe.
 *
 * Two phases:
 *   A. esp_fill_random() before any RF or bootloader entropy window. This is
 *      diagnostic only: the early-boot RNG state is not expected to be fully
 *      conditioned on a cold boot.
 *   B. esp_fill_random() inside bootloader_random_enable()/disable(). This is
 *      the required path: the SAR ADC provides the physical entropy source.
 *
 * Each phase is checked for bit balance, byte chi-square, lag-1 serial
 * correlation, duplicate 32-bit words and a bit-run z score. Phase B runs three
 * times and every run must pass.
 *
 * This app writes no eFuse, flashes no partition and enables no secure boot.
 * It prints no secret and no board identifier.
 */

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bootloader_random.h"
#include "esp_idf_version.h"
#include "esp_random.h"
#include "esp_system.h"

#define SAMPLE_BYTES 4096u
#define SAMPLE_BITS (SAMPLE_BYTES * 8u)
#define HIST_BUCKETS 256u
#define WINDOW_RUNS 3

typedef struct {
    double ones_ratio;
    double chi_square;
    double serial_correlation;
    unsigned duplicate_words;
    double runs_z;
} stats_t;

static void collect(uint8_t *buf, size_t len, bool window)
{
    if (window) {
        bootloader_random_enable();
    }
    esp_fill_random(buf, len);
    if (window) {
        bootloader_random_disable();
    }
}

static stats_t analyse(const uint8_t *buf, size_t len)
{
    stats_t s = {0};
    unsigned hist[HIST_BUCKETS] = {0};
    size_t ones = 0;
    size_t i;
    double sum = 0.0;
    double sum_sq = 0.0;
    double cov = 0.0;

    for (i = 0; i < len; ++i) {
        unsigned b = buf[i];
        unsigned bit;
        hist[b]++;
        sum += (double)b;
        sum_sq += (double)b * (double)b;
        for (bit = 0; bit < 8; ++bit) {
            ones += (b >> bit) & 1u;
        }
    }
    s.ones_ratio = (double)ones / (double)(len * 8u);

    {
        double expected = (double)len / (double)HIST_BUCKETS;
        double chi = 0.0;
        for (i = 0; i < HIST_BUCKETS; ++i) {
            double d = (double)hist[i] - expected;
            chi += (d * d) / expected;
        }
        s.chi_square = chi;
    }

    {
        double mean = sum / (double)len;
        for (i = 0; i + 1 < len; ++i) {
            cov += ((double)buf[i] - mean) * ((double)buf[i + 1] - mean);
        }
        cov /= (double)(len - 1);
        {
            double var = (sum_sq / (double)len) - (mean * mean);
            s.serial_correlation = (var > 0.0) ? (cov / var) : 0.0;
        }
    }

    {
        size_t words = len / 4u;
        size_t a, b;
        unsigned dups = 0;
        for (a = 0; a < words; ++a) {
            uint32_t wa;
            memcpy(&wa, buf + (a * 4u), sizeof(wa));
            for (b = a + 1; b < words; ++b) {
                uint32_t wb;
                memcpy(&wb, buf + (b * 4u), sizeof(wb));
                if (wa == wb) {
                    dups++;
                }
            }
        }
        s.duplicate_words = dups;
    }

    {
        size_t transitions = 0;
        size_t bit_index;
        unsigned prev = buf[0] & 1u;
        for (bit_index = 1; bit_index < len * 8u; ++bit_index) {
            unsigned cur = (buf[bit_index / 8u] >> (bit_index % 8u)) & 1u;
            if (cur != prev) {
                transitions++;
            }
            prev = cur;
        }
        {
            // Runs of a fair independent bit sequence: each adjacent pair
            // differs with probability 1/2, so R = 1 + Binomial(n - 1, 1/2).
            // Mean (n+1)/2, variance (n-1)/4. The previous (2n-1)/3 mean is the
            // conditional Wald-Wolfowitz form, which does not apply here and
            // biased every random sample to a large negative z score.
            double n = (double)(len * 8u);
            double runs = (double)transitions + 1.0;
            double mean = (n + 1.0) / 2.0;
            double var = (n - 1.0) / 4.0;
            s.runs_z = (runs - mean) / (var > 0.0 ? sqrt(var) : 1.0);
        }
    }

    return s;
}

static bool pass_stats(const stats_t *s)
{
    return s->ones_ratio >= 0.49 && s->ones_ratio <= 0.51 &&
           s->chi_square < 330.0 &&
           s->serial_correlation > -0.05 && s->serial_correlation < 0.05 &&
           s->duplicate_words <= 1 &&
           s->runs_z > -4.0 && s->runs_z < 4.0;
}

static bool report(const char *label, const stats_t *s, bool required)
{
    bool ok = pass_stats(s);
    printf("%s ones=%.6f chi2=%.2f r=%.6f dups=%u runs_z=%.2f %s\n",
           label, s->ones_ratio, s->chi_square, s->serial_correlation,
           s->duplicate_words, s->runs_z, ok ? "PASS" : "FAIL");
    return required ? ok : true;
}

void app_main(void)
{
    static uint8_t buf[SAMPLE_BYTES];
    bool all_ok = true;
    int run;

    printf("\nM4 entropy probe\n");
    printf("idf=%d.%d.%d\n", ESP_IDF_VERSION_MAJOR, ESP_IDF_VERSION_MINOR,
           ESP_IDF_VERSION_PATCH);
    printf("sample_bytes=%u window_runs=%d\n", (unsigned)SAMPLE_BYTES, WINDOW_RUNS);

    printf("phase=early\n");
    collect(buf, sizeof(buf), false);
    {
        stats_t s = analyse(buf, sizeof(buf));
        (void)report("early", &s, false);
    }

    for (run = 0; run < WINDOW_RUNS; ++run) {
        char label[24];
        stats_t s;
        printf("phase=window run=%d\n", run + 1);
        collect(buf, sizeof(buf), true);
        s = analyse(buf, sizeof(buf));
        snprintf(label, sizeof(label), "window[%d]", run + 1);
        if (!report(label, &s, true)) {
            all_ok = false;
        }
    }

    memset(buf, 0, sizeof(buf));
    printf("ENTROPY-PROBE: %s\n", all_ok ? "PASS" : "FAIL");
}
