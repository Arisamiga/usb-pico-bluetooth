#ifndef A2DP_BEEP_H
#define A2DP_BEEP_H

#include <stdint.h>

#include "btstack.h"

int a2dp_beep_init(void);
uint8_t a2dp_beep_start(const bd_addr_t address);

#endif