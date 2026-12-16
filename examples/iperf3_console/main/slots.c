/*
 * `slots` and `boot` console commands: with several app partitions, list
 * what each holds and restart into another one. Used to switch between test
 * builds without reflashing.
 *
 * SPDX-License-Identifier: MIT
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include "esp_console.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "slots.h"

static int cmd_slots(int argc, char **argv)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, NULL);
    for (int i = 0; it; i++, it = esp_partition_next(it)) {
        const esp_partition_t *p = esp_partition_get(it);
        esp_app_desc_t d;
        bool ok = esp_ota_get_partition_description(p, &d) == ESP_OK;
        printf("%c %d %-8s 0x%06" PRIx32 "  %s\n", p == running ? '*' : ' ', i, p->label, p->address,
               ok ? d.version : "(empty)");
    }
    esp_partition_iterator_release(it);
    return 0;
}

static int cmd_boot(int argc, char **argv)
{
    if (argc != 2) {
        printf("usage: boot <slot>, slots as listed by `slots`\n");
        return 1;
    }
    int want = atoi(argv[1]);
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, NULL);
    const esp_partition_t *p = NULL;
    for (int i = 0; it; i++, it = esp_partition_next(it)) {
        if (i == want) {
            p = esp_partition_get(it);
        }
    }
    esp_partition_iterator_release(it);
    esp_app_desc_t d;
    if (!p || esp_ota_get_partition_description(p, &d) != ESP_OK) {
        printf("no app in slot %d\n", want);
        return 1;
    }
    esp_err_t err = esp_ota_set_boot_partition(p);
    if (err != ESP_OK) {
        printf("cannot boot %s: %s\n", p->label, esp_err_to_name(err));
        return 1;
    }
    printf("restarting into %s (%s)\n", p->label, d.version);
    fflush(stdout);
    esp_restart();
    return 0;
}

void slots_register_cmds(void)
{
    const esp_console_cmd_t slots = {
        .command = "slots",
        .help = "List the app partitions and the build in each",
        .func = cmd_slots,
    };
    const esp_console_cmd_t boot = {
        .command = "boot",
        .help = "Restart into the build in another app partition",
        .hint = "<slot>",
        .func = cmd_boot,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&slots));
    ESP_ERROR_CHECK(esp_console_cmd_register(&boot));
}
