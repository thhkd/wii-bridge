// SPDX-License-Identifier: MIT
#include "hid.h"

#include "sdp.h"

#include <stdbool.h>
#include <string.h>

#include "esp_log.h"

enum {
    SIGNALING = 1,
    SDP = 0x40,
    CONTROL = 0x41,
    INTERRUPT = 0x42,
};

struct channel {
    uint16_t peer;
    uint8_t connection_id;
    bool local_configured;
    bool peer_configured;
};

static struct channel channels[3];
static bool session_started;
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
    session_started = false;
}

static bool channel_ready(uint16_t cid)
{
    const struct channel *channel = &channels[cid - SDP];
    return channel->peer && channel->local_configured && channel->peer_configured;
}

bool hid_control_ready(void)
{
    return channel_ready(CONTROL);
}

bool hid_session_started(void)
{
    return session_started;
}

static void signal(hid_send_fn send, uint8_t code, uint8_t id,
                   const uint8_t *body, size_t length)
{
    uint8_t message[16] = {code, id, length, 0};
    memcpy(message + 4, body, length);
    send(SIGNALING, message, length + 4);
}

static uint8_t new_identifier(void)
{
    if (++next_identifier == 0) {
        ++next_identifier;
    }
    return next_identifier;
}

static void configure_channel(const struct channel *channel, hid_send_fn send)
{
    uint8_t request[4] = {0};
    write16(request, channel->peer);
    signal(send, 0x04, new_identifier(), request, sizeof(request));
}

bool hid_link_ready(void)
{
    return channel_ready(CONTROL) && channel_ready(INTERRUPT);
}

void hid_send_neutral(hid_send_fn send)
{
    if (hid_link_ready()) {
        const uint8_t report[] = {0xa1, 0x30, 0, 0};
        send(channels[INTERRUPT - SDP].peer, report, sizeof(report));
    }
}

void hid_connect(hid_send_fn send)
{
    uint16_t cid = hid_control_ready() ? INTERRUPT : CONTROL;
    struct channel *channel = &channels[cid - SDP];
    if (channel->peer || channel->connection_id) {
        return;
    }

    const uint16_t psm = cid == CONTROL ? 0x11 : 0x13;
    uint8_t request[4];
    write16(request, psm);
    write16(request + 2, cid);
    channel->connection_id = new_identifier();
    signal(send, 0x02, channel->connection_id, request, sizeof(request));
    ESP_LOGI("hid", "Requested outgoing L2CAP PSM 0x%02x", psm);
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
        uint16_t local = psm == 0x01 ? SDP : psm == 0x11 ? CONTROL : psm == 0x13 ? INTERRUPT : 0;
        if (!local || peer < 0x40 || channels[local - SDP].peer) {
            write16(reply + 2, peer);
            write16(reply + 4, local ? 0x04 : 0x02);
            signal(send, 0x03, id, reply, 8);
            return;
        }
        channels[local - SDP].peer = peer;
        ESP_LOGI("hid", "Accepted L2CAP PSM 0x%02x", psm);
        write16(reply, local);
        write16(reply + 2, peer);
        signal(send, 0x03, id, reply, 8);

        configure_channel(&channels[local - SDP], send);
        return;
    }
    case 0x03: { // Connection Response
        if (length != 8) {
            return;
        }
        uint16_t local = read16(body + 2);
        if (local < CONTROL || local > INTERRUPT) {
            return;
        }
        struct channel *channel = &channels[local - SDP];
        if (!channel->connection_id || channel->connection_id != id) {
            return;
        }
        uint16_t result = read16(body + 4);
        if (result == 0x01) {
            return; // The peer will send its final response with the same identifier.
        }
        uint16_t peer = read16(body);
        if (result != 0 || peer < 0x40) {
            ESP_LOGW("hid", "Outgoing L2CAP CID 0x%04x rejected, result 0x%04x", local, result);
            return; // The bridge's session timeout bounds this attempt.
        }
        channel->connection_id = 0;
        channel->peer = peer;
        ESP_LOGI("hid", "Opened outgoing L2CAP CID 0x%04x", local);
        configure_channel(channel, send);
        return;
    }
    case 0x04: { // Configuration Request
        if (length < 4) {
            return;
        }
        uint16_t local = read16(body);
        if (local < SDP || local > INTERRUPT || !channels[local - SDP].peer) {
            return;
        }
        struct channel *channel = &channels[local - SDP];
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
        if (local >= SDP && local <= INTERRUPT &&
            read16(body + 2) == 0 && read16(body + 4) == 0) {
            channels[local - SDP].local_configured = true;
        }
        return;
    }
    case 0x06: { // Disconnection Request
        if (length != 4) {
            return;
        }
        uint16_t local = read16(body);
        if (local >= SDP && local <= INTERRUPT &&
            channels[local - SDP].peer == read16(body + 2)) {
            signal(send, 0x07, id, body, 4);
            channels[local - SDP] = (struct channel){0};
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

    if (cid == SDP && channel_ready(SDP)) {
        uint8_t reply[SDP_MAX_RESPONSE];
        size_t size = sdp_respond(data, length, reply);
        if (size) {
            ESP_LOGI("hid", "SDP request 0x%02x, response 0x%02x", data[0], reply[0]);
            send(channels[0].peer, reply, size);
        }
        return;
    }

    const struct channel *interrupt = &channels[INTERRUPT - SDP];
    if ((cid != CONTROL && cid != INTERRUPT) || length < 3 ||
        (data[0] != 0xa2 && data[0] != 0x52)) {
        return;
    }
    if (data[0] == 0x52 && cid == CONTROL && channel_ready(CONTROL)) {
        const uint8_t handshake = 0;
        send(channels[CONTROL - SDP].peer, &handshake, 1);
    }
    if (!channel_ready(INTERRUPT)) {
        return;
    }

    if (!session_started) {
        ESP_LOGI("hid", "Wii HID session started with report 0x%02x", data[1]);
        session_started = true;
    }
    switch (data[1]) {
    case 0x11:
        leds = data[2] & 0xf0;
        break;
    case 0x12: {
        if (length >= 4 && data[3] == 0x30) {
            hid_send_neutral(send);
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
