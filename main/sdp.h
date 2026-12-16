// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

enum { SDP_MAX_RESPONSE = 54 };

size_t sdp_respond(const uint8_t *request, size_t length, uint8_t response[SDP_MAX_RESPONSE]);
