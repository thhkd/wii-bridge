// SPDX-License-Identifier: MIT
#include "sdp.h"

#include <stdbool.h>
#include <string.h>

enum { HID_SERVICE = 0x1124, RECORD_HANDLE = 0x10000 };

#define BE16(n) ((n) >> 8) & 0xff, (n) & 0xff
#define UINT8_DE(n) 0x08, (n)
#define UINT16_DE(n) 0x09, BE16(n)
#define UUID16_DE(n) 0x19, BE16(n)
#define SEQUENCE(n) 0x35, (n)
#define BOOLEAN(n) 0x28, (n)
#define PROTOCOL_LIST(psm) SEQUENCE(13), SEQUENCE(6), UUID16_DE(0x0100), \
    UINT16_DE(psm), SEQUENCE(3), UUID16_DE(0x0011)

// Describe the data the bridge can exchange on a Wii Remote HID connection.
#define INPUT(id, n) 0x85, (id), 0x09, (id), 0x95, (n), 0x81, 0x02
#define OUTPUT(id, n) 0x85, (id), 0x09, (id), 0x95, (n), 0x91, 0x02
#define HID_REPORT_DESCRIPTOR \
    0x05, 0x01, 0x09, 0x05, 0xa1, 0x01, 0x06, 0x00, 0xff, \
    0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, \
    INPUT(0x20, 6), INPUT(0x21, 21), INPUT(0x22, 4), INPUT(0x30, 2), \
    OUTPUT(0x11, 1), OUTPUT(0x12, 2), OUTPUT(0x15, 1), OUTPUT(0x16, 21), OUTPUT(0x17, 6), \
    0xc0

enum { DESCRIPTOR_BYTES = sizeof((const uint8_t[]){HID_REPORT_DESCRIPTOR}) };

struct attribute {
    uint16_t id;
    uint8_t length;
    const uint8_t *value;
};

#define ATTRIBUTE(id, ...) {id, sizeof((const uint8_t[]){__VA_ARGS__}), (const uint8_t[]){__VA_ARGS__}}

static const struct attribute attributes[] = {
    ATTRIBUTE(0x0000, 0x0a, 0, 1, 0, 0),
    ATTRIBUTE(0x0001, SEQUENCE(3), UUID16_DE(HID_SERVICE)),
    ATTRIBUTE(0x0004, PROTOCOL_LIST(0x11)),
    ATTRIBUTE(0x0005, SEQUENCE(3), UUID16_DE(0x1002)),
    ATTRIBUTE(0x0006, SEQUENCE(9), UINT16_DE(0x656e), UINT16_DE(106), UINT16_DE(0x0100)),
    ATTRIBUTE(0x0009, SEQUENCE(8), SEQUENCE(6), UUID16_DE(HID_SERVICE), UINT16_DE(0x0100)),
    ATTRIBUTE(0x000d, SEQUENCE(15), PROTOCOL_LIST(0x13)),
    ATTRIBUTE(0x0100, 0x25, 19, 'N','i','n','t','e','n','d','o',' ','R','V','L','-','C','N','T','-','0','1'),
    ATTRIBUTE(0x0200, UINT16_DE(0x0100)),
    ATTRIBUTE(0x0201, UINT16_DE(0x0111)),
    ATTRIBUTE(0x0202, UINT8_DE(0x04)),
    ATTRIBUTE(0x0203, UINT8_DE(0x33)),
    ATTRIBUTE(0x0204, BOOLEAN(1)),
    ATTRIBUTE(0x0205, BOOLEAN(1)),
    ATTRIBUTE(0x0206, SEQUENCE(DESCRIPTOR_BYTES + 6), SEQUENCE(DESCRIPTOR_BYTES + 4),
        UINT8_DE(0x22), 0x25, DESCRIPTOR_BYTES, HID_REPORT_DESCRIPTOR),
    ATTRIBUTE(0x0207, SEQUENCE(8), SEQUENCE(6), UINT16_DE(0x0409), UINT16_DE(0x0100)),
    ATTRIBUTE(0x0208, BOOLEAN(0)),
    ATTRIBUTE(0x0209, BOOLEAN(1)),
    ATTRIBUTE(0x020a, BOOLEAN(1)),
    ATTRIBUTE(0x020b, UINT16_DE(0x0100)),
    ATTRIBUTE(0x020c, UINT16_DE(0x0c80)),
    ATTRIBUTE(0x020d, BOOLEAN(0)),
    ATTRIBUTE(0x020e, BOOLEAN(0)),
};

static uint16_t read16(const uint8_t *p)
{
    return (p[0] << 8) | p[1];
}

static void write16(uint8_t *p, uint16_t value)
{
    p[0] = value >> 8;
    p[1] = value;
}

static void write32(uint8_t *p, uint32_t value)
{
    write16(p, value >> 16);
    write16(p + 2, value);
}

static size_t sequence_size(const uint8_t *p, size_t length, size_t *header)
{
    if (length >= 2 && p[0] == 0x35 && p[1] <= length - 2) {
        *header = 2;
        return p[1];
    }
    if (length >= 3 && p[0] == 0x36 && read16(p + 1) <= length - 3) {
        *header = 3;
        return read16(p + 1);
    }
    *header = 0;
    return 0;
}

static bool matches_hid(const uint8_t *list, size_t length)
{
    return length == 3 && list[0] == 0x19 &&
           (read16(list + 1) == HID_SERVICE || read16(list + 1) == 0x1002);
}

static bool includes_attribute(const uint8_t *list, size_t length, uint16_t id)
{
    while (length > 0) {
        if (*list == 0x09 && length >= 3) {
            if (read16(list + 1) == id) {
                return true;
            }
            list += 3;
            length -= 3;
        } else if (*list == 0x0a && length >= 5) {
            if (read16(list + 1) <= id && id <= read16(list + 3)) {
                return true;
            }
            list += 5;
            length -= 5;
        } else {
            break;
        }
    }
    return false;
}

static size_t make_attribute_list(uint8_t *out, const uint8_t *filter, size_t filter_length,
                                  bool matches, bool wrap)
{
    size_t used = wrap ? 6 : 3;
    if (matches) {
        for (size_t i = 0; i < sizeof(attributes) / sizeof(attributes[0]); ++i) {
            const struct attribute *attribute = &attributes[i];
            if (!includes_attribute(filter, filter_length, attribute->id)) {
                continue;
            }
            out[used++] = 0x09;
            write16(out + used, attribute->id);
            used += 2;
            memcpy(out + used, attribute->value, attribute->length);
            used += attribute->length;
        }
    }
    if (wrap) {
        out[0] = 0x36;
        write16(out + 1, matches ? used - 3 : 0);
        if (!matches) {
            return 3;
        }
    }
    size_t start = wrap ? 3 : 0;
    out[start] = 0x36;
    write16(out + start + 1, used - start - 3);
    return used;
}

static size_t response_header(uint8_t *out, const uint8_t *request, uint8_t type,
                              size_t body_length)
{
    out[0] = type;
    memcpy(out + 1, request + 1, 2);
    write16(out + 3, body_length);
    return body_length + 5;
}

static size_t error_reply(uint8_t *out, const uint8_t *request, uint16_t error)
{
    write16(out + 5, error);
    return response_header(out, request, 1, 2);
}

size_t sdp_respond(const uint8_t *request, size_t length, uint8_t out[SDP_MAX_RESPONSE])
{
    if (length < 5) {
        return 0;
    }
    if (read16(request + 3) != length - 5) {
        return error_reply(out, request, 0x04);
    }
    const uint8_t type = request[0];
    const uint8_t *p = request + 5;
    size_t remaining = length - 5;
    bool matches = true;

    if (type == 0x02 || type == 0x06) {
        size_t header;
        size_t body = sequence_size(p, remaining, &header);
        if (!header || !body) {
            return error_reply(out, request, 0x03);
        }
        matches = matches_hid(p + header, body);
        p += header + body;
        remaining -= header + body;
    } else if (type == 0x04 && remaining >= 4) {
        if (p[0] != 0 || p[1] != 1 || read16(p + 2) != 0) {
            return error_reply(out, request, 0x02);
        }
        p += 4;
        remaining -= 4;
    } else {
        return error_reply(out, request, 0x03);
    }

    if (remaining < 3 || !read16(p)) {
        return error_reply(out, request, 0x03);
    }
    uint16_t limit = read16(p);
    p += 2;
    remaining -= 2;

    if (type == 0x02) {
        if (remaining != 1 || *p != 0) {
            return error_reply(out, request, 0x05);
        }
        write16(out + 5, matches);
        write16(out + 7, matches);
        if (matches) {
            write32(out + 9, RECORD_HANDLE);
        }
        out[matches ? 13 : 9] = 0;
        return response_header(out, request, 0x03, matches ? 9 : 5);
    }

    size_t header;
    size_t filter_length = sequence_size(p, remaining, &header);
    if (!header || remaining == header + filter_length) {
        return error_reply(out, request, 0x03);
    }
    const uint8_t *filter = p + header;
    p += header + filter_length;
    remaining -= header + filter_length;

    size_t offset = 0;
    if (remaining == 3 && *p == 2) {
        offset = read16(p + 1);
    } else if (remaining != 1 || *p != 0) {
        return error_reply(out, request, 0x05);
    }

    uint8_t list[512];
    size_t total = make_attribute_list(list, filter, filter_length, matches, type == 0x06);
    if (offset >= total) {
        return error_reply(out, request, 0x05);
    }
    size_t count = total - offset;
    if (count > limit) {
        count = limit;
    }
    if (count > SDP_MAX_RESPONSE - 10) {
        count = SDP_MAX_RESPONSE - 10;
    }
    write16(out + 5, count);
    memcpy(out + 7, list + offset, count);
    bool more = offset + count < total;
    out[7 + count] = more ? 2 : 0;
    if (more) {
        write16(out + 8 + count, offset + count);
    }
    return response_header(out, request, type + 1, count + (more ? 5 : 3));
}
