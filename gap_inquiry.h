#ifndef GAP_INQUIRY_H
#define GAP_INQUIRY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "btstack.h"

typedef struct {
    bd_addr_t address;
    uint8_t page_scan_repetition_mode;
    uint16_t clock_offset;
    uint32_t class_of_device;
    int8_t rssi;
    char name[64];
} gap_inquiry_device_t;

size_t gap_inquiry_get_device_count(void);
bool gap_inquiry_get_device(size_t index, gap_inquiry_device_t *device);
void gap_inquiry_print_devices(void);
bool gap_inquiry_connect_to_device(const gap_inquiry_device_t *device);

#endif