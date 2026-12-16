// SPDX-License-Identifier: MIT
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "driver/uart.h"
#include "esp_bt.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "hid.h"
#include "sdp.h"
#include "network.h"

enum {
    HCI_COMMAND = 1,
    HCI_ACL = 2,
    HCI_EVENT = 4,
    CREATE_CONNECTION = 0x0405,
    DISCONNECT = 0x0406,
    ACCEPT_CONNECTION = 0x0409,
    REJECT_CONNECTION = 0x040a,
    KEY_REPLY = 0x040b,
    KEY_NEGATIVE = 0x040c,
    PIN_REPLY = 0x040d,
    PIN_NEGATIVE = 0x040e,
    AUTH_REQUEST = 0x0411,
    SCAN_ENABLE = 0x0c1a,
    POWER_REASON = 0x15,
    NORMAL_REASON = 0x13,
    NO_HANDLE = 0xffff,
    ADDRESS_SIZE = 6,
    KEY_SIZE = 16,
    CONSOLE_UART = UART_NUM_0,
};

enum operation {
    IDLE,
    SYNC_WINDOW,
    SYNC_LINK,
    PAGE_POWER,
    SHUTDOWN_HID,
    SHUTDOWN_HOLD,
    CLOSING,
    FAULT,
};

enum power_request {
    WAKE,
    AUTHENTICATED_POWER,
    PROBE,
    SHUTDOWN,
};

struct packet {
    uint16_t length;
    uint8_t data[1029];
};

struct command {
    uint16_t length;
    uint8_t data[252];
};

struct bond {
    uint8_t address[ADDRESS_SIZE]; // HCI wire order.
    uint8_t key[KEY_SIZE];
};

static const char *TAG = "wii";
static SemaphoreHandle_t bridge_lock;
static const char *last_result = "none";
static const char *const states[] = {
    "idle", "sync window", "sync link", "power connection",
    "opening shutdown HID", "shutdown hold", "disconnecting", "fault"
};
static const char *BOND_KEY = "console_v2";
static QueueHandle_t incoming;
static QueueHandle_t commands;
static QueueHandle_t acl_output;
static unsigned command_credits = 1;
static unsigned acl_credits;
static unsigned acl_capacity;
static uint16_t handle = NO_HANDLE;
static uint8_t acl_reassembly[1024];
static size_t acl_used;
static size_t acl_expected;

static nvs_handle_t storage;
static struct bond saved;
static struct bond candidate;
static bool has_bond;
static bool got_key;
static bool authenticated;
static bool sync_auth_requested;
static bool sync_bond_saved;
static bool power_sent;
static enum power_request power_request;
static bool shutdown_neutral_sent;
static bool storage_ready;

static enum operation operation;
static int64_t deadline;

static void send_acl(uint16_t cid, const uint8_t *data, size_t length);

static uint16_t read16(const uint8_t *p)
{
    return p[0] | (p[1] << 8);
}

static void write16(uint8_t *p, uint16_t value)
{
    p[0] = value;
    p[1] = value >> 8;
}

static bool same_address(const uint8_t *left, const uint8_t *right)
{
    return memcmp(left, right, ADDRESS_SIZE) == 0;
}

static void state(enum operation next, unsigned milliseconds)
{
    operation = next;
    deadline = milliseconds ? esp_timer_get_time() + milliseconds * INT64_C(1000) : 0;
}

static int receive_packet(uint8_t *bytes, uint16_t length)
{
    if (length == 0 || length > sizeof(((struct packet *)0)->data)) {
        return -1;
    }
    struct packet packet = {.length = length};
    memcpy(packet.data, bytes, length);
    return xQueueSend(incoming, &packet, 0) == pdTRUE ? 0 : -1;
}

static void send_available(void)
{
    // The host task polls VHCI alongside the UART and its operation deadlines.
}

static bool queue_command(uint16_t opcode, const void *parameters, uint8_t length)
{
    struct command packet = {.length = length + 4, .data = {HCI_COMMAND}};
    if (length > sizeof(packet.data) - 4) {
        return false;
    }
    write16(packet.data + 1, opcode);
    packet.data[3] = length;
    if (length) {
        memcpy(packet.data + 4, parameters, length);
    }
    if (xQueueSend(commands, &packet, 0) == pdTRUE) {
        return true;
    }
    ESP_LOGE(TAG, "HCI command queue full; reset the bridge");
    state(FAULT, 0);
    return false;
}

static void transmit(void)
{
    struct command packet;
    if (command_credits && esp_vhci_host_check_send_available() &&
        xQueueReceive(commands, &packet, 0) == pdTRUE) {
        --command_credits;
        esp_vhci_host_send_packet(packet.data, packet.length);
    }
    if (acl_credits && esp_vhci_host_check_send_available() &&
        xQueueReceive(acl_output, &packet, 0) == pdTRUE) {
        --acl_credits;
        esp_vhci_host_send_packet(packet.data, packet.length);
    }
}

static bool command_result(const struct packet *packet, uint16_t *opcode, uint8_t *status)
{
    const uint8_t *p = packet->data;
    if (packet->length < 7 || p[0] != HCI_EVENT || p[2] + 3 != packet->length) {
        return false;
    }
    switch (p[1]) {
    case 0x0e: // Command Complete
        command_credits = p[3];
        *opcode = read16(p + 4);
        *status = p[6];
        return true;
    case 0x0f: // Command Status
        command_credits = p[4];
        *opcode = read16(p + 5);
        *status = p[3];
        return true;
    default:
        return false;
    }
}

static bool configure(uint16_t opcode, const void *parameters, uint8_t length,
                      struct packet *response)
{
    if (!queue_command(opcode, parameters, length)) {
        return false;
    }
    int64_t until = esp_timer_get_time() + INT64_C(2000000);
    while (esp_timer_get_time() < until) {
        transmit();
        if (xQueueReceive(incoming, response, 1) == pdTRUE) {
            uint16_t result_opcode;
            uint8_t status;
            if (command_result(response, &result_opcode, &status) && result_opcode == opcode) {
                if (status == 0) {
                    return true;
                }
                ESP_LOGE(TAG, "Controller setup 0x%04x failed, HCI status 0x%02x", opcode, status);
                return false;
            }
        }
    }
    ESP_LOGE(TAG, "Controller setup 0x%04x timed out", opcode);
    return false;
}

static bool configure_controller(void)
{
    struct packet response;
    const uint8_t classic_events[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0x1f, 0, 0};
    const uint8_t identity[248] = "Nintendo RVL-CNT-01";
    const uint8_t device_class[] = {0x04, 0x25, 0x00};
    const uint8_t inquiry_codes[] = {2, 0x00, 0x8b, 0x9e, 0x33, 0x8b, 0x9e};
    const uint8_t page_timeout[] = {0x00, 0x20}; // 5.12 seconds.
    const uint8_t disabled = 0;

    if (!configure(0x0c03, NULL, 0, &response) ||
        !configure(0x0c01, classic_events, sizeof(classic_events), &response) ||
        !configure(0x1005, NULL, 0, &response) || response.length != 14) {
        return false;
    }
    acl_capacity = read16(response.data + 10);
    acl_credits = acl_capacity;
    if (acl_capacity == 0 || read16(response.data + 7) < 64) {
        ESP_LOGE(TAG, "Unusable controller ACL buffer");
        return false;
    }
    return configure(0x0c13, identity, sizeof(identity), &response) &&
           configure(0x0c24, device_class, sizeof(device_class), &response) &&
           configure(0x0c3a, inquiry_codes, sizeof(inquiry_codes), &response) &&
           configure(0x0c18, page_timeout, sizeof(page_timeout), &response) &&
           configure(SCAN_ENABLE, &disabled, 1, &response);
}

static void end_link(uint8_t reason)
{
    uint8_t parameters[3] = {0, 0, reason};
    write16(parameters, handle);
    if (queue_command(DISCONNECT, parameters, sizeof(parameters))) {
        state(CLOSING, 3000);
    }
}

static void request_auth(void)
{
    uint8_t parameters[2];
    write16(parameters, handle);
    queue_command(AUTH_REQUEST, parameters, sizeof(parameters));
}

static void send_power_disconnect(void)
{
    uint8_t reason = power_request == PROBE ? NORMAL_REASON : POWER_REASON;
    ESP_LOGI(TAG, "Requesting HCI disconnect reason 0x%02x", reason);
    power_sent = reason == POWER_REASON;
    end_link(reason);
}

static void save_bond_if_complete(void)
{
    if (operation != SYNC_LINK || sync_bond_saved || !authenticated ||
        !got_key || !hid_session_started()) {
        return;
    }

    esp_err_t result = nvs_set_blob(storage, BOND_KEY, &candidate, sizeof(candidate));
    if (result == ESP_OK) {
        result = nvs_commit(storage);
    }
    if (result == ESP_OK) {
        saved = candidate;
        has_bond = true;
        sync_bond_saved = true;
        last_result = "bond stored";
        ESP_LOGI(TAG, "Wii bond stored after HID initialization");
        state(SYNC_LINK, 8000);
    } else {
        ESP_LOGE(TAG, "Could not persist Wii bond: %s", esp_err_to_name(result));
        end_link(NORMAL_REASON);
    }
    got_key = false;
}

static void handle_connection_request(const uint8_t *p)
{
    const uint8_t wii_class[] = {0x48, 0x04, 0x00};
    bool is_wii = memcmp(p + 6, wii_class, sizeof(wii_class)) == 0 ||
                  (has_bond && same_address(p, saved.address));
    uint8_t parameters[7];
    memcpy(parameters, p, ADDRESS_SIZE);
    if (operation != SYNC_WINDOW || !is_wii || p[9] != 1) {
        parameters[6] = 0x0f; // Unacceptable address for this operation.
        queue_command(REJECT_CONNECTION, parameters, sizeof(parameters));
        ESP_LOGI(TAG, "Ignored inbound connection, class %02x%02x%02x", p[8], p[7], p[6]);
        return;
    }
    memset(&candidate, 0, sizeof(candidate));
    memcpy(candidate.address, p, ADDRESS_SIZE);
    got_key = false;
    authenticated = false;
    sync_auth_requested = false;
    sync_bond_saved = false;
    parameters[6] = 1; // Accept as peripheral for the console-initiated page.
    ESP_LOGI(TAG, "Accepting Wii synchronization connection");
    if (queue_command(ACCEPT_CONNECTION, parameters, sizeof(parameters))) {
        const uint8_t disabled = 0;
        if (queue_command(SCAN_ENABLE, &disabled, 1)) {
            state(SYNC_LINK, 15000);
        }
    }
}

static void handle_connection_complete(const uint8_t *p)
{
    if (operation != PAGE_POWER && operation != SYNC_LINK) {
        // A late successful page should not be allowed to hold a link indefinitely.
        if (p[0] == 0 && p[9] == 1 && handle == NO_HANDLE) {
            handle = read16(p + 1);
            end_link(NORMAL_REASON);
        }
        return;
    }
    if (p[0]) {
        last_result = "Bluetooth connection failed";
        ESP_LOGW(TAG, "Connection failed, HCI status 0x%02x", p[0]);
        state(IDLE, 0);
        return;
    }

    const uint8_t *expected = operation == PAGE_POWER ? saved.address : candidate.address;
    handle = read16(p + 1);
    ESP_LOGI(TAG, "ACL connected, handle 0x%03x, encrypted=%u", handle, p[10]);
    if (!same_address(p + 3, expected) || p[9] != 1) {
        ESP_LOGW(TAG, "Unexpected ACL peer");
        end_link(NORMAL_REASON);
    } else if (operation == PAGE_POWER &&
               (power_request == AUTHENTICATED_POWER || power_request == SHUTDOWN)) {
        request_auth();
    } else if (operation == PAGE_POWER) {
        // Match the observed Wii Remote sequence: no HID, no extra authentication round trip.
        send_power_disconnect();
    }
}

static void handle_key_request(const uint8_t *p)
{
    if ((operation == PAGE_POWER || operation == SYNC_LINK) &&
        has_bond && same_address(p, saved.address)) {
        uint8_t reply[ADDRESS_SIZE + KEY_SIZE];
        memcpy(reply, p, ADDRESS_SIZE);
        memcpy(reply + ADDRESS_SIZE, saved.key, KEY_SIZE);
        queue_command(KEY_REPLY, reply, sizeof(reply));
        ESP_LOGI(TAG, "Provided stored bond to controller");
    } else {
        queue_command(KEY_NEGATIVE, p, ADDRESS_SIZE);
    }
}

static void handle_pin_request(const uint8_t *p)
{
    if (operation != SYNC_LINK || !same_address(p, candidate.address)) {
        queue_command(PIN_NEGATIVE, p, ADDRESS_SIZE);
        ESP_LOGW(TAG, "Refused legacy PIN outside synchronization");
        return;
    }
    uint8_t reply[ADDRESS_SIZE + 1 + KEY_SIZE] = {0};
    memcpy(reply, p, ADDRESS_SIZE);
    reply[ADDRESS_SIZE] = ADDRESS_SIZE;
    // The standard-sync PIN is the Wii's address, in the same byte order as HCI.
    memcpy(reply + ADDRESS_SIZE + 1, p, ADDRESS_SIZE);
    queue_command(PIN_REPLY, reply, sizeof(reply));
    ESP_LOGI(TAG, "Answered legacy Wii PIN request");
}

static void handle_authentication(const uint8_t *p)
{
    if (read16(p + 1) != handle || (operation != SYNC_LINK && operation != PAGE_POWER)) {
        return;
    }
    if (p[0]) {
        last_result = "Bluetooth authentication failed";
        ESP_LOGW(TAG, "Authentication failed, HCI status 0x%02x", p[0]);
        end_link(NORMAL_REASON);
        return;
    }
    ESP_LOGI(TAG, "Authentication succeeded");
    authenticated = true;
    if (operation == PAGE_POWER && power_request == SHUTDOWN) {
        shutdown_neutral_sent = false;
        state(SHUTDOWN_HID, 8000);
        hid_connect(send_acl);
    } else if (operation == PAGE_POWER) {
        send_power_disconnect();
    } else {
        if (has_bond && !got_key && same_address(candidate.address, saved.address)) {
            memcpy(candidate.key, saved.key, KEY_SIZE);
            got_key = true;
        }
        save_bond_if_complete();
    }
}

static void handle_disconnection(const uint8_t *p)
{
    if (read16(p + 1) != handle) {
        return;
    }
    ESP_LOGI(TAG, "ACL disconnected, status 0x%02x, local reason 0x%02x", p[0], p[3]);
    if (p[0]) {
        return;
    }
    if (power_sent) {
        last_result = p[3] == 0x16 ? "power disconnect completed; Wii state unknown"
                                   : "Wii closed the link; power result unknown";
        ESP_LOGI(TAG, "Power transaction finished at HCI; observe the Wii LED");
    }
    if (operation == SYNC_LINK && !sync_bond_saved) {
        ESP_LOGW(TAG, "Sync ended before bond verification (auth=%u, key=%u, HID=%u)",
                 authenticated, got_key, hid_session_started());
    }
    if (operation == SHUTDOWN_HID || operation == SHUTDOWN_HOLD) {
        last_result = "Wii disconnected before shutdown request";
    }
    power_sent = false;
    handle = NO_HANDLE;
    acl_credits = acl_capacity;
    acl_used = 0;
    xQueueReset(acl_output);
    hid_reset();
    state(IDLE, 0);
}

static void send_acl(uint16_t cid, const uint8_t *data, size_t length)
{
    if (length > SDP_MAX_RESPONSE || handle == NO_HANDLE) {
        return;
    }
    struct command packet = {.length = length + 9, .data = {HCI_ACL}};
    write16(packet.data + 1, handle | 0x2000);
    write16(packet.data + 3, length + 4);
    write16(packet.data + 5, length);
    write16(packet.data + 7, cid);
    memcpy(packet.data + 9, data, length);
    if (xQueueSend(acl_output, &packet, 0) != pdTRUE) {
        ESP_LOGW(TAG, "L2CAP transmit queue full");
    }
}

static void handle_acl(const struct packet *packet)
{
    if ((operation != SYNC_LINK && operation != SHUTDOWN_HID &&
         operation != SHUTDOWN_HOLD) || packet->length < 5) {
        return;
    }
    const uint8_t *p = packet->data;
    uint16_t flags = read16(p + 1);
    size_t length = read16(p + 3);
    if ((flags & 0x0fff) != handle || length + 5 != packet->length) {
        return;
    }
    if ((flags & 0x3000) != 0x1000) {
        acl_used = 0;
        if (length < 4) {
            return;
        }
        acl_expected = read16(p + 5) + 4;
    } else if (!acl_used) {
        return;
    }
    if (acl_expected > sizeof(acl_reassembly) || acl_used + length > acl_expected) {
        acl_used = 0;
        return;
    }
    memcpy(acl_reassembly + acl_used, p + 5, length);
    acl_used += length;
    if (acl_used == acl_expected) {
        hid_receive(read16(acl_reassembly + 2), acl_reassembly + 4, acl_used - 4, send_acl);
        acl_used = 0;
        if (operation == SYNC_LINK) {
            if (hid_control_ready() && !sync_auth_requested && !authenticated) {
                sync_auth_requested = true;
                request_auth();
            }
            save_bond_if_complete();
        } else if (operation == SHUTDOWN_HID) {
            if (!hid_link_ready()) {
                hid_connect(send_acl);
            } else if (!shutdown_neutral_sent) {
                hid_send_neutral(send_acl);
                shutdown_neutral_sent = true;
                ESP_LOGI(TAG, "Shutdown HID channels are open; waiting for Wii output");
            }

        }
    }
}

static void handle_event(const struct packet *packet)
{
    const uint8_t *p = packet->data + 3;
    size_t n = packet->length - 3;
    uint16_t opcode;
    uint8_t status;
    if (command_result(packet, &opcode, &status)) {
        if (status == 0) {
            return;
        }
        ESP_LOGW(TAG, "HCI command 0x%04x rejected, status 0x%02x", opcode, status);
        if (opcode == CREATE_CONNECTION || opcode == ACCEPT_CONNECTION ||
            (opcode == SCAN_ENABLE && operation == SYNC_WINDOW)) {
            state(IDLE, 0);
        } else if (opcode == AUTH_REQUEST && status != 0x0c && handle != NO_HANDLE) {
            end_link(NORMAL_REASON);
        } else if (opcode == DISCONNECT) {
            state(FAULT, 0);
            ESP_LOGE(TAG, "Reboot the bridge before retrying");
        }
        return;
    }
    switch (packet->data[1]) {
    case 0x03:
        if (n == 11) {
            handle_connection_complete(p);
        }
        break;
    case 0x04:
        if (n == 10) {
            handle_connection_request(p);
        }
        break;
    case 0x05:
        if (n == 4) {
            handle_disconnection(p);
        }
        break;
    case 0x06:
        if (n == 3) {
            handle_authentication(p);
        }
        break;
    case 0x13: // Number Of Completed Packets
        if (n == 1 + 4u * p[0]) {
            for (size_t i = 1; i < n; i += 4) {
                if (read16(p + i) == handle) {
                    acl_credits += read16(p + i + 2);
                    if (acl_credits > acl_capacity) {
                        acl_credits = acl_capacity;
                    }
                }
            }
        }
        break;
    case 0x16:
        if (n == ADDRESS_SIZE) {
            handle_pin_request(p);
        }
        break;
    case 0x17:
        if (n == ADDRESS_SIZE) {
            handle_key_request(p);
        }
        break;
    case 0x18:
        if (n == ADDRESS_SIZE + KEY_SIZE + 1 && operation == SYNC_LINK &&
            same_address(candidate.address, p)) {
            memcpy(candidate.key, p + ADDRESS_SIZE, KEY_SIZE);
            got_key = true;
            ESP_LOGI(TAG, "Controller negotiated a link key");
            save_bond_if_complete();
        }
        break;
    default:
        break;
    }
}

static esp_err_t forget_bond(void)
{
    esp_err_t result = nvs_erase_key(storage, "console_v1");
    if (result == ESP_OK || result == ESP_ERR_NVS_NOT_FOUND) {
        result = nvs_erase_key(storage, BOND_KEY);
    }
    if (result == ESP_OK || result == ESP_ERR_NVS_NOT_FOUND) {
        result = nvs_commit(storage);
    }
    if (result == ESP_OK) {
        memset(&saved, 0, sizeof(saved));
        memset(&candidate, 0, sizeof(candidate));
        has_bond = false;
        last_result = "bond cleared";
        ESP_LOGI(TAG, "Local bond cleared");
    } else {
        ESP_LOGE(TAG, "Could not clear bond: %s", esp_err_to_name(result));
    }
    return result;
}

static esp_err_t start_pairing(void)
{
    const uint8_t scan = 3;
    if (!queue_command(SCAN_ENABLE, &scan, 1)) {
        return ESP_FAIL;
    }
    state(SYNC_WINDOW, 20000);
    last_result = "press Wii SYNC within 20 seconds";
    ESP_LOGI(TAG, "Sync window open for 20 seconds");
    return ESP_OK;
}

static esp_err_t page_wii(enum power_request request)
{
    if (!has_bond) {
        return ESP_ERR_NOT_FOUND;
    }
    power_request = request;
    uint8_t parameters[13] = {0, 0, 0, 0, 0, 0, 0x1e, 0xff, 1, 0, 0, 0, 1};
    memcpy(parameters, saved.address, ADDRESS_SIZE);
    if (!queue_command(CREATE_CONNECTION, parameters, sizeof(parameters))) {
        return ESP_FAIL;
    }
    state(PAGE_POWER, 12000);
    last_result = "paging paired Wii";
    ESP_LOGI(TAG, "Paging paired Wii");
    return ESP_OK;
}

static esp_err_t bridge_control(enum bridge_action action, struct bridge_status *status)
{
    if (xSemaphoreTake(bridge_lock, pdMS_TO_TICKS(500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t result = ESP_OK;
    if (action != BRIDGE_STATUS) {
        if (!storage_ready || operation != IDLE) {
            result = ESP_ERR_INVALID_STATE;
        } else if (action == BRIDGE_PAIR) {
            result = start_pairing();
        } else if (action == BRIDGE_UNPAIR) {
            result = forget_bond();
        } else {
            result = page_wii(action == BRIDGE_SHUTDOWN ? SHUTDOWN : WAKE);
        }
    }
    *status = (struct bridge_status){states[operation], last_result, has_bond,
                                     storage_ready && operation != FAULT};
    xSemaphoreGive(bridge_lock);
    return result;
}

static void serial_command(const char *line)
{
    if (!strcmp(line, "help")) {
        puts("Commands: pair, status, power, power auth, shutdown, probe, unpair, wifi, wifi setup");
    } else if (!strcmp(line, "wifi")) {
        network_show_setup();
    } else if (!strcmp(line, "wifi setup")) {
        network_enter_setup();
    } else if (!strcmp(line, "status")) {
        printf("Bridge: %s, bond: %s, Wii power: unknown\n", states[operation],
               has_bond ? "stored" : storage_ready ? "none" : "storage error");
    } else if (!strcmp(line, "shutdown") && operation == SYNC_LINK &&
               sync_bond_saved && hid_link_ready() && hid_controls_initialized()) {
        power_request = SHUTDOWN;
        ESP_LOGI(TAG, "Using the active sync HID session for the 2-second shutdown hold");
        state(SHUTDOWN_HOLD, 2000);
    } else if (operation != IDLE || !storage_ready) {
        puts("Bridge unavailable or busy. Use status.");
    } else if (!strcmp(line, "pair")) {
        start_pairing();
    } else if (!strcmp(line, "unpair")) {
        forget_bond();
    } else if (!strcmp(line, "power") || !strcmp(line, "power auth") ||
               !strcmp(line, "probe") || !strcmp(line, "shutdown")) {
        enum power_request request = WAKE;
        if (!strcmp(line, "power auth")) {
            request = AUTHENTICATED_POWER;
        } else if (!strcmp(line, "probe")) {
            request = PROBE;
        } else if (!strcmp(line, "shutdown")) {
            request = SHUTDOWN;
        }
        if (page_wii(request) == ESP_ERR_NOT_FOUND) {
            puts("No saved Wii bond. Use pair first.");
        }
    } else {
        puts("Unknown command. Use help.");
    }
}

static void check_timeout(void)
{
    if (!deadline || esp_timer_get_time() < deadline) {
        return;
    }
    if (operation == SYNC_WINDOW) {
        const uint8_t disabled = 0;
        if (queue_command(SCAN_ENABLE, &disabled, 1)) {
            state(IDLE, 0);
        }
        last_result = "pairing window expired";
        ESP_LOGI(TAG, "Sync window expired");
    } else if (operation == SHUTDOWN_HOLD && hid_link_ready() &&
               hid_controls_initialized() && handle != NO_HANDLE) {
        send_power_disconnect();
    } else if (handle != NO_HANDLE &&
               (operation == SYNC_LINK || operation == PAGE_POWER ||
                operation == SHUTDOWN_HID || operation == SHUTDOWN_HOLD)) {
        if (operation == SHUTDOWN_HID || operation == SHUTDOWN_HOLD) {
            last_result = "shutdown HID session did not initialize";
            ESP_LOGW(TAG, "Shutdown stopped because an active HID session was unavailable");
        }
        if (operation == SYNC_LINK && !sync_bond_saved) {
            ESP_LOGW(TAG, "Sync timed out (auth=%u, key=%u, HID=%u)",
                     authenticated, got_key, hid_session_started());
        }
        ESP_LOGI(TAG, "Link window ended; releasing ACL without a power request");
        end_link(NORMAL_REASON);
    } else {
        ESP_LOGE(TAG, "Controller did not finish the operation; reboot the bridge before retrying");
        state(FAULT, 0);
    }
}

void app_main(void)
{
    ESP_ERROR_CHECK(uart_driver_install(CONSOLE_UART, 512, 0, 0, NULL, 0));
    setvbuf(stdout, NULL, _IONBF, 0);

    esp_err_t result = nvs_flash_init();
    if (result == ESP_OK) {
        result = nvs_open("wii_bridge", NVS_READWRITE, &storage);
    }
    storage_ready = result == ESP_OK;
    if (storage_ready) {
        size_t bytes = sizeof(saved);
        result = nvs_get_blob(storage, BOND_KEY, &saved, &bytes);
        has_bond = result == ESP_OK && bytes == sizeof(saved);
        if (!has_bond && result != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "Stored bond unavailable: %s, size %u", esp_err_to_name(result),
                     (unsigned)bytes);
        }
    } else {
        ESP_LOGE(TAG, "NVS unavailable: %s", esp_err_to_name(result));
    }

    bridge_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(bridge_lock ? ESP_OK : ESP_ERR_NO_MEM);
    incoming = xQueueCreate(24, sizeof(struct packet));
    commands = xQueueCreate(8, sizeof(struct command));
    acl_output = xQueueCreate(12, sizeof(struct command));
    ESP_ERROR_CHECK(incoming && commands && acl_output ? ESP_OK : ESP_ERR_NO_MEM);

    esp_bt_controller_config_t config = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&config));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));
    static const esp_vhci_host_callback_t callbacks = {
        .notify_host_send_available = send_available,
        .notify_host_recv = receive_packet,
    };
    ESP_ERROR_CHECK(esp_vhci_host_register_callback(&callbacks));
    if (!configure_controller()) {
        state(FAULT, 0);
    }
    printf("Wii Bridge. Bluetooth controller %s. Type help and press Enter.\n",
           operation == FAULT ? "setup failed" : "ready");
    result = network_start(bridge_control);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "Network startup failed: %s", esp_err_to_name(result));
    }

    char line[32];
    size_t used = 0;
    bool overflow = false;
    while (true) {
        struct packet packet;
        // Keep the idle wait outside the lock so HTTP actions can inspect and use the bridge.
        bool received = xQueueReceive(incoming, &packet, 1) == pdTRUE;
        xSemaphoreTake(bridge_lock, portMAX_DELAY);
        transmit();
        if (received) {
            if (packet.data[0] == HCI_ACL) {
                handle_acl(&packet);
            } else if (packet.data[0] == HCI_EVENT && packet.length >= 3 &&
                       packet.data[2] + 3 == packet.length) {
                handle_event(&packet);
            }
        }

        uint8_t input[32];
        int count = uart_read_bytes(CONSOLE_UART, input, sizeof(input), 0);
        for (int i = 0; i < count; ++i) {
            uint8_t byte = input[i];
            if (byte == '\r' || byte == '\n') {
                if (overflow) {
                    puts("Command too long");
                } else if (used) {
                    line[used] = '\0';
                    serial_command(line);
                }
                used = 0;
                overflow = false;
            } else if (byte == 8 || byte == 127) {
                if (used && !overflow) {
                    --used;
                }
            } else if (!overflow && byte >= 0x20 && byte <= 0x7e) {
                if (used < sizeof(line) - 1) {
                    line[used++] = byte;
                } else {
                    overflow = true;
                }
            }
        }
        if ((operation == SYNC_LINK || operation == SHUTDOWN_HID || operation == SHUTDOWN_HOLD)
            && uxQueueSpacesAvailable(acl_output) >= 2) {
            hid_tick(esp_timer_get_time(), send_acl);
        }
        if (operation == SHUTDOWN_HID && hid_link_ready() && hid_controls_initialized()) {
            ESP_LOGI(TAG, "Wii HID initialization complete; starting 2-second shutdown hold");
            state(SHUTDOWN_HOLD, 2000);
        } else if (operation == SHUTDOWN_HOLD && !hid_controls_initialized()) {
            // Allow initialization reads to finish before starting the hold again.
            state(SHUTDOWN_HID, 8000);
        }
        check_timeout();
        xSemaphoreGive(bridge_lock);
    }
}
