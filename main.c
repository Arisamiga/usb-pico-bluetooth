/**
 * Copyright (c) 2026 Raspberry Pi (Trading) Ltd.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "btstack.h"
#include "gap_inquiry.h"
#include "main.h"
#include <stdio.h>
#include <string.h>

int btstack_main(int argc, const char * argv[]);

#define DEVICE_PRINT_INTERVAL_MS 5000
#ifndef TARGET_DEVICE_ADDRESS
#define TARGET_DEVICE_ADDRESS "00:00:00:00:00:00"
#endif

bool target_connection_requested;

static btstack_timer_source_t device_print_timer;

static void connect_to_mac(const gap_inquiry_device_t *device) {
    if (target_connection_requested) {
        return;
    }

    if (gap_inquiry_connect_to_device(device)) {
        target_connection_requested = true;
        printf("Found target %s; requesting Classic ACL connection\n",
               TARGET_DEVICE_ADDRESS);
    }
}

static void check_for_target_device(void) {
    size_t device_count = gap_inquiry_get_device_count();
    for (size_t i = 0; i < device_count; i++) {
        gap_inquiry_device_t device;
        if (gap_inquiry_get_device(i, &device) &&
            strcmp(bd_addr_to_str(device.address), TARGET_DEVICE_ADDRESS) == 0) {
            connect_to_mac(&device);
            return;
        }
    }
}

static void device_print_timer_handler(struct btstack_timer_source *timer) {
    if (target_connection_requested) {
        btstack_run_loop_remove_timer(timer);
        return;
    }
    check_for_target_device();
    printf("Target found? %s\n", target_connection_requested ? "Yes" : "No");
    if (!target_connection_requested) {
        gap_inquiry_print_devices();
        btstack_run_loop_set_timer(timer, DEVICE_PRINT_INTERVAL_MS);
        btstack_run_loop_add_timer(timer);
    } else {
        btstack_run_loop_remove_timer(timer);
    }
}

int main(void) {
    stdio_init_all();

    if (cyw43_arch_init() != 0) {
        panic("failed to cyw43");
    }

    btstack_run_loop_set_timer_handler(&device_print_timer, device_print_timer_handler);
    btstack_run_loop_set_timer(&device_print_timer, DEVICE_PRINT_INTERVAL_MS);
    btstack_run_loop_add_timer(&device_print_timer);

    btstack_main(0, NULL);
    btstack_run_loop_execute();

    cyw43_arch_deinit();
    return 0;
}
