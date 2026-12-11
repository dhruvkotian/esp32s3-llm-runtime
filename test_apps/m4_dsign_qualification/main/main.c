// SPDX-License-Identifier: GPL-3.0-only
// M4-I3 D_SIGN qualification console.
//
// Nothing runs automatically. Each stage is an explicit command. The default
// build is disarmed and every eFuse burn refuses before touching hardware.

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_err.h"
#include "esp_system.h"

#include "m4q_console.h"
#include "m4q_engine.h"

#ifndef M4Q_ALLOW_IRREVERSIBLE
#define M4Q_ALLOW_IRREVERSIBLE 0
#endif

#define M4Q_LINE_MAX 160u

static void print_help(void)
{
    printf("\n");
    printf("M4-I3 D_SIGN qualification console\n");
    printf("  stage1  / inspect                 read-only fuse and store view\n");
    printf("  stage2  / preflight <mac>         exact MAC and initial state\n");
    printf("  stage3  / key2 burn <mac> <token> burn the KEY2 test root\n");
    printf("  stage4  / kat                     HMAC known-answer test\n");
    printf("  stage5  / identity                D_UNWRAP, RSA-3072, DS key\n");
    printf("  stage6  / encrypt                 encrypt params, write m4ds\n");
    printf("  stage7  / pending                 write dsign_pending\n");
    printf("  stage8  / key3 burn <mac> <token> burn KEY3 purpose 7\n");
    printf("  stage9  / protect burn <mac> <token> protection and RD_DIS\n");
    printf("  stage10 / sign                    DS signature and verify\n");
    printf("  stage11 / ready                   write keys_ready\n");
    printf("  resume                            finish a post-KEY3 attempt\n");
    printf("  reset <mac>                       erase a pre-KEY3 attempt\n");
    printf("  export                            print public key evidence\n");
    printf("  status                            current stage and store state\n");
    printf("  help                              this text\n");
    printf("\n");
    printf("token is 64 hex digits. It is a local interlock; the real\n");
    printf("authorisation is the separate written decision for each burn.\n");
    printf("\n");
}

static void print_result(bool ok)
{
    printf("[result] %s\n\n", ok ? "PASS" : "FAIL");
}

// Route stdin and stdout through the UART driver so that fgets() blocks for a
// whole line. The ROM console path returns "no data" immediately, which would
// turn every prompt into an error. Enter from a serial terminal is CR, so the
// receiver maps CR to LF before the VFS sees it.
static bool console_init(void)
{
    const uart_config_t config = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    fflush(stdout);
    fsync(fileno(stdout));
    uart_param_config(UART_NUM_0, &config);
    if (uart_driver_install(UART_NUM_0, 256, 0, 0, NULL, 0) != ESP_OK) {
        return false;
    }
    uart_vfs_dev_use_driver(UART_NUM_0);
    uart_vfs_dev_port_set_rx_line_endings(UART_NUM_0, ESP_LINE_ENDINGS_CR);
    uart_vfs_dev_port_set_tx_line_endings(UART_NUM_0, ESP_LINE_ENDINGS_CRLF);
    setvbuf(stdin, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);
    return true;
}

void app_main(void)
{
    char line[M4Q_LINE_MAX];
    char *arg[6];

    if (!console_init()) {
        printf("[boot] FATAL  cannot install the UART console driver\n");
        return;
    }
    printf("\n");
    printf("M4-I3 D_SIGN qualification firmware\n");
    printf("build: %s\n",
           M4Q_ALLOW_IRREVERSIBLE != 0
               ? "ARMED (irreversible operations compile-enabled)"
               : "DISARMED (no irreversible operation is possible)");
    printf("This app never provisions on boot.\n");

    esp_err_t err = m4q_engine_init();
    if (err != ESP_OK) {
        printf("[boot] FATAL  engine init failed: %s\n", esp_err_to_name(err));
        return;
    }
    m4q_engine_status();
    print_help();

    for (;;) {
        unsigned count = 0;

        printf("m4q> ");
        if (!m4q_console_read_line(line, sizeof(line))) {
            printf("\n[console] line rejected or closed\n");
            continue;
        }
        if (line[0] == '\0') {
            continue;
        }
        char *save = NULL;
        char *token = strtok_r(line, " \t", &save);
        while (token != NULL && count < 6u) {
            arg[count++] = token;
            token = strtok_r(NULL, " \t", &save);
        }
        if (count == 0u) {
            continue;
        }

        const char *cmd = arg[0];
        if (strcmp(cmd, "help") == 0 || strcmp(cmd, "?") == 0) {
            print_help();
        } else if (strcmp(cmd, "status") == 0) {
            m4q_engine_status();
        } else if (strcmp(cmd, "inspect") == 0 || strcmp(cmd, "stage1") == 0) {
            print_result(m4q_engine_inspect());
        } else if (strcmp(cmd, "preflight") == 0 ||
                   strcmp(cmd, "stage2") == 0) {
            if (count < 2u) {
                printf("[usage] preflight <mac>\n");
                continue;
            }
            print_result(m4q_engine_preflight(arg[1]));
        } else if (strcmp(cmd, "key2") == 0 || strcmp(cmd, "stage3") == 0) {
            const char *mac = NULL;
            const char *tok = NULL;
            if (strcmp(cmd, "key2") == 0 && count >= 4u &&
                strcmp(arg[1], "burn") == 0) {
                mac = arg[2];
                tok = arg[3];
            } else if (strcmp(cmd, "stage3") == 0 && count >= 3u) {
                mac = arg[1];
                tok = arg[2];
            }
            if (mac == NULL || tok == NULL) {
                printf("[usage] key2 burn <mac> <token>\n");
                continue;
            }
            print_result(m4q_engine_key2_burn(mac, tok));
        } else if (strcmp(cmd, "kat") == 0 || strcmp(cmd, "stage4") == 0) {
            print_result(m4q_engine_kat());
        } else if (strcmp(cmd, "identity") == 0 ||
                   strcmp(cmd, "stage5") == 0) {
            print_result(m4q_engine_identity());
        } else if (strcmp(cmd, "encrypt") == 0 ||
                   strcmp(cmd, "stage6") == 0) {
            print_result(m4q_engine_encrypt());
        } else if (strcmp(cmd, "pending") == 0 ||
                   strcmp(cmd, "stage7") == 0) {
            print_result(m4q_engine_pending());
        } else if (strcmp(cmd, "key3") == 0 || strcmp(cmd, "stage8") == 0) {
            const char *mac = NULL;
            const char *tok = NULL;
            if (strcmp(cmd, "key3") == 0 && count >= 4u &&
                strcmp(arg[1], "burn") == 0) {
                mac = arg[2];
                tok = arg[3];
            } else if (strcmp(cmd, "stage8") == 0 && count >= 3u) {
                mac = arg[1];
                tok = arg[2];
            }
            if (mac == NULL || tok == NULL) {
                printf("[usage] key3 burn <mac> <token>\n");
                continue;
            }
            print_result(m4q_engine_key3_burn(mac, tok));
        } else if (strcmp(cmd, "protect") == 0 ||
                   strcmp(cmd, "stage9") == 0) {
            const char *mac = NULL;
            const char *tok = NULL;
            if (strcmp(cmd, "protect") == 0 && count >= 4u &&
                strcmp(arg[1], "burn") == 0) {
                mac = arg[2];
                tok = arg[3];
            } else if (strcmp(cmd, "stage9") == 0 && count >= 3u) {
                mac = arg[1];
                tok = arg[2];
            }
            if (mac == NULL || tok == NULL) {
                printf("[usage] protect burn <mac> <token>\n");
                continue;
            }
            print_result(m4q_engine_protect_burn(mac, tok));
        } else if (strcmp(cmd, "sign") == 0 || strcmp(cmd, "stage10") == 0) {
            print_result(m4q_engine_sign());
        } else if (strcmp(cmd, "ready") == 0 || strcmp(cmd, "stage11") == 0) {
            print_result(m4q_engine_ready());
        } else if (strcmp(cmd, "resume") == 0) {
            print_result(m4q_engine_resume());
        } else if (strcmp(cmd, "reset") == 0) {
            if (count < 2u) {
                printf("[usage] reset <mac>\n");
                continue;
            }
            print_result(m4q_engine_reset(arg[1]));
        } else if (strcmp(cmd, "export") == 0) {
            print_result(m4q_engine_export());
        } else {
            printf("[console] unknown command '%s'; type help\n", cmd);
        }
    }
}
