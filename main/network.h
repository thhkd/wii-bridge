// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>

#include "esp_err.h"

enum bridge_action { BRIDGE_STATUS, BRIDGE_WAKE, BRIDGE_SHUTDOWN, BRIDGE_PAIR, BRIDGE_UNPAIR };

struct bridge_status {
    const char *operation;
    const char *last_result;
    bool paired;
    bool available;
};

typedef esp_err_t (*bridge_control_fn)(enum bridge_action action, struct bridge_status *status);

esp_err_t network_start(bridge_control_fn control);
void network_show_setup(void);
void network_enter_setup(void);
