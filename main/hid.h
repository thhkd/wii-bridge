// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef void (*hid_send_fn)(uint16_t cid, const uint8_t *data, size_t length);

void hid_reset(void);
bool hid_control_ready(void);
bool hid_session_started(void);
void hid_receive(uint16_t cid, const uint8_t *data, size_t length, hid_send_fn send);
