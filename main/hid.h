// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef void (*hid_send_fn)(uint16_t cid, const uint8_t *data, size_t length);

void hid_reset(void);
void hid_receive(uint16_t cid, const uint8_t *data, size_t length, hid_send_fn send);
