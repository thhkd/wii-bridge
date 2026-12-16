// SPDX-License-Identifier: MIT
#include "hid.h"

#include <stdbool.h>
#include <string.h>

#include "esp_log.h"

enum {
    SIGNALING = 1,
    CONTROL = 0x40,
    INTERRUPT = 0x41,
};

struct channel {
    uint16_t peer;
    bool local_configured;
    bool peer_configured;
};

static struct channel channels[2];
static uint8_t next_identifier;
static uint8_t leds;

static uint16_t read16(const uint8_t *p)
{
    return p[0] | (p[1] << 8);
}

static void write16(uint8_t *p, uint16_t value)
{
    p[0] = value;
    p[1] = value >> 8;
}

void hid_reset(void)
{
    memset(channels, 0, sizeof(channels));
    next_identifier = 0;
    leds = 0;
}

static void signal(hid_send_fn send, uint8_t code, uint8_t id,
                   const uint8_t *body, size_t length)
{
    uint8_t message[16] = {code, id, length, 0};
    memcpy(message + 4, body, length);
    send(SIGNALING, message, length + 4);
}

static void receive_signal(hid_send_fn send, uint8_t code, uint8_t id,
                           const uint8_t *body, size_t length)
{
    uint8_t reply[12] = {0};

    switch (code) {
    case 0x02: { // Connection Request
        if (length != 4) {
            return;
        }
        uint16_t psm = read16(body);
        uint16_t peer = read16(body + 2);
        uint16_t local = psm == 0x11 ? CONTROL : psm == 0x13 ? INTERRUPT : 0;
        if (!local || peer < 0x40 || channels[local - CONTROL].peer) {
            write16(reply + 2, peer);
            write16(reply + 4, local ? 0x04 : 0x02);
            signal(send, 0x03, id, reply, 8);
            return;
        }
        channels[local - CONTROL].peer = peer;
        ESP_LOGI("hid", "Opened Wii HID PSM 0x%02x", psm);
        write16(reply, local);
        write16(reply + 2, peer);
        signal(send, 0x03, id, reply, 8);

        write16(reply, peer);
        write16(reply + 2, 0);
        if (++next_identifier == 0) {
            ++next_identifier;
        }
        signal(send, 0x04, next_identifier, reply, 4);
        return;
    }
    case 0x04: { // Configuration Request
        if (length < 4) {
            return;
        }
        uint16_t local = read16(body);
        if (local < CONTROL || local > INTERRUPT || !channels[local - CONTROL].peer) {
            return;
        }
        struct channel *channel = &channels[local - CONTROL];
        uint16_t flags = read16(body + 2) & 1;
        write16(reply, channel->peer);
        write16(reply + 2, flags);
        channel->peer_configured = flags == 0;
        signal(send, 0x05, id, reply, 6);
        return;
    }
    case 0x05: { // Configuration Response
        if (length < 6) {
            return;
        }
        uint16_t local = read16(body);
        if (local >= CONTROL && local <= INTERRUPT &&
            read16(body + 2) == 0 && read16(body + 4) == 0) {
            channels[local - CONTROL].local_configured = true;
        }
        return;
    }
    case 0x06: { // Disconnection Request
        if (length != 4) {
            return;
        }
        uint16_t local = read16(body);
        if (local >= CONTROL && local <= INTERRUPT &&
            channels[local - CONTROL].peer == read16(body + 2)) {
            signal(send, 0x07, id, body, 4);
            channels[local - CONTROL] = (struct channel){0};
        }
        return;
    }
    case 0x0a: { // Information Request
        if (length != 2) {
            return;
        }
        uint16_t type = read16(body);
        write16(reply, type);
        write16(reply + 2, type != 2);
        signal(send, 0x0b, id, reply, type == 2 ? 8 : 4);
        return;
    }
    default:
        return;
    }
}

void hid_receive(uint16_t cid, const uint8_t *data, size_t length, hid_send_fn send)
{
    if (cid == SIGNALING) {
        while (length >= 4) {
            size_t payload = read16(data + 2);
            if (payload > length - 4) {
                break;
            }
            receive_signal(send, data[0], data[1], data + 4, payload);
            data += payload + 4;
            length -= payload + 4;
        }
        return;
    }

    const struct channel *interrupt = &channels[INTERRUPT - CONTROL];
    if ((cid != CONTROL && cid != INTERRUPT) || length < 3 ||
        (data[0] != 0xa2 && data[0] != 0x52)) {
        return;
    }
    if (data[0] == 0x52 && cid == CONTROL && channels[0].peer) {
        const uint8_t handshake = 0;
        send(channels[0].peer, &handshake, 1);
    }
    if (!interrupt->peer_configured || !interrupt->local_configured) {
        return;
    }

    switch (data[1]) {
    case 0x11:
        leds = data[2] & 0xf0;
        break;
    case 0x12: {
        const uint8_t neutral[] = {0xa1, 0x30, 0, 0};
        if (length >= 4 && data[3] == 0x30) {
            send(interrupt->peer, neutral, sizeof(neutral));
        }
        break;
    }
    case 0x15: {
        const uint8_t status[] = {0xa1, 0x20, 0, 0, leds, 0, 0, 0xc0};
        send(interrupt->peer, status, sizeof(status));
        return;
    }
    case 0x17: { // Report an unavailable memory area, with the requested address.
        if (length >= 8) {
            const uint8_t error[] = {0xa1, 0x21, 0, 0, 0x08, data[4], data[5], 0};
            uint8_t report[23] = {0};
            memcpy(report, error, sizeof(error));
            send(interrupt->peer, report, sizeof(report));
        }
        return;
    }
    default:
        break;
    }
    if (data[2] & 2) {
        const uint8_t ack[] = {0xa1, 0x22, 0, 0, data[1], 0};
        send(interrupt->peer, ack, sizeof(ack));
    }
}
