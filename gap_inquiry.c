/*
 * Copyright (C) 2014 BlueKitchen GmbH
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the copyright holders nor the names of
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific prior written permission.
 * 4. Any redistribution, use, or modification is done solely for
 *    personal benefit and not for any commercial purpose or for
 *    monetary gain.
 *
 * THIS SOFTWARE IS PROVIDED BY BLUEKITCHEN GMBH AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL BLUEKITCHEN
 * GMBH OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS
 * OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF
 * THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 * Please inquire about commercial licensing options at
 * contact@bluekitchen-gmbh.com
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "btstack.h"
#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"
#include "gap_inquiry.h"
#include "a2dp_beep.h"
#include "main.h"

#define MAX_DEVICES 20
#define INQUIRY_INTERVAL 4       // ~5.12 seconds per scan cycle (N * 1.28s)
#define DEVICE_TIMEOUT_MS 15000  // Remove device if not seen for 15 seconds.

typedef struct {
    bool active;
    bd_addr_t address;
    uint8_t pageScanRepetitionMode;
    uint16_t clockOffset;
    uint32_t cod;
    int8_t rssi;
    char name[64];
    bool name_resolved;
    uint32_t last_seen_ms;
} bt_device_t;

static bt_device_t devices[MAX_DEVICES];
static btstack_packet_callback_registration_t hci_event_callback_registration;
static int active_name_index = -1;
static bool inquiry_active;
static bool connection_requested;
static bool discovery_paused;
static bool target_authentication_pending;
static bd_addr_t pending_connection_address;
static uint16_t target_connection_handle;

static void start_inquiry(void) {
    if (discovery_paused) {
        return;
    }
    inquiry_active = true;
    gap_inquiry_start(INQUIRY_INTERVAL);
}

static int find_device_index(bd_addr_t addr) {
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (devices[i].active && memcmp(devices[i].address, addr, 6) == 0) {
            return i;
        }
    }
    return -1;
}

static int allocate_device_slot(bd_addr_t addr) {
    int idx = find_device_index(addr);
    if (idx != -1) return idx;

    for (int i = 0; i < MAX_DEVICES; i++) {
        if (!devices[i].active) {
            memset(&devices[i], 0, sizeof(bt_device_t));
            devices[i].active = true;
            memcpy(devices[i].address, addr, 6);
            strcpy(devices[i].name, "Unknown");
            return i;
        }
    }
    return -1;
}

static void prune_stale_devices(void) {
    uint32_t now = to_ms_since_boot(get_absolute_time());
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (devices[i].active && (now - devices[i].last_seen_ms > DEVICE_TIMEOUT_MS)) {
            devices[i].active = false;
        }
    }
}

void gap_inquiry_print_devices(void) {
    prune_stale_devices();
    printf("\n=== AVAILABLE DEVICES ===\n");
    int count = 0;
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (devices[i].active) {
            printf("[%d] MAC: %s | Name: \"%s\" | RSSI: %d dBm | COD: 0x%06x\n",
                   count + 1,
                   bd_addr_to_str(devices[i].address),
                   devices[i].name,
                   devices[i].rssi,
                   (unsigned int)devices[i].cod);
            count++;
        }
    }
    if (count == 0) {
        printf("(No discoverable devices found)\n");
    }
    printf("=========================\n");
}

size_t gap_inquiry_get_device_count(void) {
    prune_stale_devices();
    size_t count = 0;
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (devices[i].active) {
            count++;
        }
    }
    return count;
}

bool gap_inquiry_get_device(size_t index, gap_inquiry_device_t *device) {
    if (device == NULL) {
        return false;
    }

    prune_stale_devices();
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (!devices[i].active) {
            continue;
        }
        if (index-- == 0) {
            memcpy(device->address, devices[i].address, sizeof(bd_addr_t));
            device->page_scan_repetition_mode = devices[i].pageScanRepetitionMode;
            device->clock_offset = devices[i].clockOffset;
            device->class_of_device = devices[i].cod;
            device->rssi = devices[i].rssi;
            memcpy(device->name, devices[i].name, sizeof(device->name));
            device->name[sizeof(device->name) - 1] = '\0';
            return true;
        }
    }
    return false;
}

bool gap_inquiry_connect_to_device(const gap_inquiry_device_t *device) {
    if (device == NULL || connection_requested) {
        return false;
    }

    memcpy(pending_connection_address, device->address, sizeof(bd_addr_t));
    connection_requested = true;
    discovery_paused = true;
    if (inquiry_active) {
        int status = gap_inquiry_stop();
        printf("Stopping inquiry before connection (status 0x%02x)\n", status);
    }
    return true;
}

static void request_next_remote_name(void) {
    if (connection_requested) {
        connection_requested = false;
        uint8_t status = gap_connect(pending_connection_address, BD_ADDR_TYPE_ACL);
        printf("BTstack Classic ACL request returned status 0x%02x\n", status);
        return;
    }

    if (discovery_paused) {
        return;
    }

    for (int i = 0; i < MAX_DEVICES; i++) {
        if (devices[i].active && !devices[i].name_resolved) {
            active_name_index = i;
            gap_remote_name_request(
                devices[i].address,
                devices[i].pageScanRepetitionMode,
                devices[i].clockOffset | 0x8000
            );
            return;
        }
    }
    // All names resolved -> print updated list and start next inquiry cycle
    active_name_index = -1;
    start_inquiry();
}

static void packet_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    UNUSED(channel);
    UNUSED(size);

    if (packet_type != HCI_EVENT_PACKET) return;

    bd_addr_t addr;
    uint8_t event = hci_event_packet_get_type(packet);

    switch (event) {
        case BTSTACK_EVENT_STATE:
            if (btstack_event_state_get_state(packet) == HCI_STATE_WORKING) {
                start_inquiry();
            }
            break;

        case GAP_EVENT_INQUIRY_RESULT: {
            gap_event_inquiry_result_get_bd_addr(packet, addr);
            int idx = allocate_device_slot(addr);
            if (idx != -1) {
                devices[idx].pageScanRepetitionMode = gap_event_inquiry_result_get_page_scan_repetition_mode(packet);
                devices[idx].clockOffset = gap_event_inquiry_result_get_clock_offset(packet);
                devices[idx].cod = gap_event_inquiry_result_get_class_of_device(packet);
                devices[idx].rssi = gap_event_inquiry_result_get_rssi_available(packet)
                                        ? (int8_t)gap_event_inquiry_result_get_rssi(packet)
                                        : 0;
                devices[idx].last_seen_ms = to_ms_since_boot(get_absolute_time());

                // Extract name directly if included in Extended Inquiry Response (EIR)
                if (gap_event_inquiry_result_get_name_available(packet)) {
                    int name_len = gap_event_inquiry_result_get_name_len(packet);
                    if (name_len >= (int)sizeof(devices[idx].name)) {
                        name_len = sizeof(devices[idx].name) - 1;
                    }
                    memcpy(devices[idx].name, gap_event_inquiry_result_get_name(packet), name_len);
                    devices[idx].name[name_len] = '\0';
                    devices[idx].name_resolved = true;
                }
            }
            break;
        }

        case GAP_EVENT_INQUIRY_COMPLETE:
            inquiry_active = false;
            printf("Inquiry completed (status 0x%02x)\n", packet[2]);
            request_next_remote_name();
            break;

        case HCI_EVENT_REMOTE_NAME_REQUEST_COMPLETE:
            if (active_name_index != -1) {
                if (packet[2] == 0) { // Success
                    const char *remote_name = (const char *)&packet[9];
                    strncpy(devices[active_name_index].name, remote_name, sizeof(devices[active_name_index].name) - 1);
                    devices[active_name_index].name[sizeof(devices[active_name_index].name) - 1] = '\0';
                    // Strip trailing newlines if present
                    devices[active_name_index].name[strcspn(devices[active_name_index].name, "\r\n")] = '\0';
                }
                devices[active_name_index].name_resolved = true;
                request_next_remote_name();
            }
            break;

        case HCI_EVENT_CONNECTION_COMPLETE:
        {
            bd_addr_t connected_address;
            hci_event_connection_complete_get_bd_addr(packet, connected_address);
            uint8_t status = hci_event_connection_complete_get_status(packet);
            printf("Classic ACL connection to %s %s (status 0x%02x)\n",
                   bd_addr_to_str(connected_address),
                   status == ERROR_CODE_SUCCESS ? "established" : "failed",
                   status);
            if (status == ERROR_CODE_SUCCESS &&
                memcmp(connected_address, pending_connection_address, sizeof(bd_addr_t)) == 0) {
                target_connection_requested = true;
                target_connection_handle = hci_event_connection_complete_get_connection_handle(packet);
                target_authentication_pending = true;
                printf("Requesting Classic authentication before A2DP\n");
                hci_send_cmd(&hci_authentication_requested, target_connection_handle);
            }
            else if (status == ERROR_CODE_SUCCESS) {
                printf("Connected to non-target device %s; disconnecting\n", bd_addr_to_str(connected_address));
                hci_send_cmd(&hci_disconnect, hci_event_connection_complete_get_connection_handle(packet), 0x13);
            }
            break;
        }

        case HCI_EVENT_AUTHENTICATION_COMPLETE:
            if (target_authentication_pending &&
                hci_event_authentication_complete_get_connection_handle(packet) == target_connection_handle) {
                uint8_t status = hci_event_authentication_complete_get_status(packet);
                target_authentication_pending = false;
                printf("Classic authentication %s (status 0x%02x)\n",
                       status == ERROR_CODE_SUCCESS ? "succeeded" : "failed", status);
                if (status == ERROR_CODE_SUCCESS) {
                    a2dp_beep_start(pending_connection_address);
                }
            }
            break;

        case HCI_EVENT_USER_CONFIRMATION_REQUEST:
            hci_event_user_confirmation_request_get_bd_addr(packet, addr);
            if (memcmp(addr, pending_connection_address, sizeof(bd_addr_t)) == 0) {
                printf("Confirming SSP pairing with target %s\n", bd_addr_to_str(addr));
                gap_ssp_confirmation_response(addr);
            } else {
                gap_ssp_confirmation_negative(addr);
            }
            break;

        case HCI_EVENT_PIN_CODE_REQUEST:
            hci_event_pin_code_request_get_bd_addr(packet, addr);
            printf("Legacy PIN pairing requested by %s; rejecting rather than guessing a PIN\n",
                   bd_addr_to_str(addr));
            gap_pin_code_negative(addr);
            break;

        case HCI_EVENT_COMMAND_STATUS:
            if (hci_event_command_status_get_command_opcode(packet) == hci_create_connection.opcode) {
                printf("Create Connection command status: 0x%02x\n",
                       hci_event_command_status_get_status(packet));
            }
            break;

        default:
            break;
    }
}

int btstack_main(int argc, const char * argv[]) {
    UNUSED(argc);
    UNUSED(argv);

    uint8_t status = a2dp_beep_init();
    if (status != ERROR_CODE_SUCCESS) {
        printf("A2DP beep initialization failed (status 0x%02x)\n", status);
    }

    hci_event_callback_registration.callback = &packet_handler;
    hci_add_event_handler(&hci_event_callback_registration);

    gap_ssp_set_io_capability(SSP_IO_CAPABILITY_NO_INPUT_NO_OUTPUT);
    hci_set_inquiry_mode(INQUIRY_MODE_RSSI_AND_EIR);

    hci_power_control(HCI_POWER_ON);
    return 0;
}
