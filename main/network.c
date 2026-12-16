// SPDX-License-Identifier: MIT
#include "network.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"

struct wifi_credentials {
    char ssid[33];
    char password[64];
};

struct network_secrets {
    char reserved[33]; // Keep the on-flash layout of the setup password.
    char setup_password[17];
};

static const char *TAG = "network";
static const char bearer_prefix[] = "Bearer ";
static struct network_secrets secrets;
static nvs_handle_t network_storage;
static bridge_control_fn bridge_control;
static esp_netif_t *station;
static esp_timer_handle_t reboot_timer;
static esp_timer_handle_t retry_timer;
static bool setup_mode;
static const char initial_ap_password[] = "12345678";
static const char *ap_password;
static esp_netif_t *setup_ap;
static esp_timer_handle_t trial_timer;
static int64_t setup_deadline;

enum { MAX_NETWORKS = 32 };
struct discovered_network {
    char ssid[33];
    int rssi;
    bool supported;
};
static struct discovered_network discovered[MAX_NETWORKS];
static size_t discovered_count;
static SemaphoreHandle_t scan_lock;
static atomic_bool scan_running;
static atomic_bool scan_stop;
static atomic_uint scan_rounds;
static atomic_int scan_error;
static char setup_key[33];
static char integration_key[33];
static struct wifi_credentials trial_credentials;
static int64_t trial_deadline;
enum trial_state { TRIAL_NONE, TRIAL_JOINING, TRIAL_CONNECTED, TRIAL_FAILED };
static atomic_int trial_state;
static atomic_uint trial_reason;
static bool ready;
static bool restarting;
static char ap_name[24];

extern const char web_page[] asm("_binary_index_html_start");

static void random_hex(char *output, size_t chars)
{
    uint8_t bytes[16];
    const char hex[] = "0123456789abcdef";
    esp_fill_random(bytes, chars / 2);
    for (size_t i = 0; i < chars; ++i) {
        output[i] = hex[(i % 2 ? bytes[i / 2] : bytes[i / 2] >> 4) & 0x0f];
    }
    output[chars] = '\0';
}

static esp_err_t load_secrets(void)
{
    size_t length = sizeof(secrets);
    esp_err_t result = nvs_get_blob(network_storage, "secrets_v1", &secrets, &length);
    if (result == ESP_OK) {
        return length == sizeof(secrets) && secrets.setup_password[16] == '\0' &&
               strlen(secrets.setup_password) == 16 ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }
    if (result != ESP_ERR_NVS_NOT_FOUND) {
        return result;
    }
    random_hex(secrets.setup_password, 16);
    ESP_RETURN_ON_ERROR(nvs_set_blob(network_storage, "secrets_v1", &secrets, sizeof(secrets)),
                        TAG, "store device secrets");
    return nvs_commit(network_storage);
}

static void reboot(void *arg)
{
    (void)arg;
    esp_restart();
}

static void retry_wifi(void *arg)
{
    (void)arg;
    esp_err_t result = esp_wifi_connect();
    if (result != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi reconnect failed: %s", esp_err_to_name(result));
        esp_timer_start_once(retry_timer, 5000000);
    }
}

static void network_event(void *arg, esp_event_base_t base, int32_t id, void *event)
{
    (void)arg;
    if (setup_mode && base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *disconnect = event;
        atomic_store(&trial_reason, disconnect->reason);
        if (atomic_load(&trial_state) != TRIAL_NONE) {
            atomic_store(&trial_state, TRIAL_FAILED);
        }
        return;
    }
    if (setup_mode && base == WIFI_EVENT) {
        return;
    }
    if (base == WIFI_EVENT && (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED)) {
        if (id == WIFI_EVENT_STA_DISCONNECTED) {
            const wifi_event_sta_disconnected_t *disconnect = event;
            ESP_LOGW(TAG, "Wi-Fi disconnected, reason %u; retrying", disconnect->reason);
        }
        if (!esp_timer_is_active(retry_timer)) {
            esp_timer_start_once(retry_timer, id == WIFI_EVENT_STA_START ? 1000 : 3000000);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ip = event;
        if (setup_mode) {
            int joining = TRIAL_JOINING;
            atomic_compare_exchange_strong(&trial_state, &joining, TRIAL_CONNECTED);
        }
        ESP_LOGI(TAG, "Web controls at http://" IPSTR, IP2STR(&ip->ip_info.ip));
    }
}

static esp_err_t json(httpd_req_t *req, const char *status, const char *body)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

static bool authorized_key(httpd_req_t *req, const char key[33])
{
    char supplied[sizeof(bearer_prefix) + sizeof(integration_key)];
    if (httpd_req_get_hdr_value_str(req, "Authorization", supplied, sizeof(supplied)) != ESP_OK ||
        strlen(supplied) != sizeof(bearer_prefix) - 1 + 32) {
        return false;
    }
    unsigned mismatch = 0;
    for (size_t i = 0; i < sizeof(bearer_prefix) - 1; ++i) {
        mismatch |= supplied[i] ^ bearer_prefix[i];
    }
    for (size_t i = 0; i < 32; ++i) {
        mismatch |= supplied[sizeof(bearer_prefix) - 1 + i] ^ key[i];
    }
    return mismatch == 0;
}

static bool request_at(httpd_req_t *req, esp_netif_t *interface)
{
    struct sockaddr_storage local = {0};
    socklen_t length = sizeof(local);
    esp_netif_ip_info_t ip;
    if (getsockname(httpd_req_to_sockfd(req), (struct sockaddr *)&local, &length) != 0 ||
        esp_netif_get_ip_info(interface, &ip) != ESP_OK || !ip.ip.addr) {
        return false;
    }
    if (local.ss_family == AF_INET) {
        return ((const struct sockaddr_in *)&local)->sin_addr.s_addr == ip.ip.addr;
    }
    if (local.ss_family == AF_INET6) {
        const struct in6_addr *addr = &((const struct sockaddr_in6 *)&local)->sin6_addr;
        return IN6_IS_ADDR_V4MAPPED(addr) && !memcmp(addr->s6_addr + 12, &ip.ip.addr, 4);
    }
    return false;
}

static bool from_setup_ap(httpd_req_t *req)
{
    return setup_mode && request_at(req, setup_ap);
}

static bool local_dns_name(const char *hostname)
{
    if (!strcasecmp(hostname, "wii-bridge") || !strcasecmp(hostname, "wiibridge")) {
        return true;
    }
    size_t length = strlen(hostname);
    const char *const suffixes[] = {".home.arpa", ".local"};
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); ++i) {
        size_t suffix_length = strlen(suffixes[i]);
        if (length > suffix_length && !strcasecmp(hostname + length - suffix_length, suffixes[i])) {
            return true;
        }
    }
    return false;
}

static bool web_request(httpd_req_t *req, esp_netif_t *interface)
{
    char marker[4], host[64], origin[80];
    if (!request_at(req, interface) ||
        httpd_req_get_hdr_value_str(req, "X-Wii-Bridge-UI", marker, sizeof(marker)) != ESP_OK ||
        strcmp(marker, "1") ||
        httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) {
        return false;
    }
    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(interface, &ip) != ESP_OK) {
        return false;
    }
    char address[16];
    snprintf(address, sizeof(address), IPSTR, IP2STR(&ip.ip));
    char hostname[sizeof(host)];
    strcpy(hostname, host);
    char *port = strchr(hostname, ':');
    if (port) {
        if (strcmp(port, ":80")) {
            return false;
        }
        *port = '\0';
    }
    if (strcmp(hostname, address) && (interface != station || !local_dns_name(hostname))) {
        return false;
    }
    // A browser cannot set a custom header cross-origin without an accepted preflight.
    if (httpd_req_get_hdr_value_len(req, "Origin")) {
        char expected[sizeof(origin)];
        snprintf(expected, sizeof(expected), "http://%s", host);
        if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) != ESP_OK ||
            strcasecmp(origin, expected)) {
            return false;
        }
    }
    return true;
}

static bool lan_web_request(httpd_req_t *req)
{
    return !setup_mode && web_request(req, station);
}

static bool integration_request(httpd_req_t *req)
{
    return !setup_mode && request_at(req, station) && integration_key[0] &&
           authorized_key(req, integration_key);
}

static bool setup_session(httpd_req_t *req)
{
    return from_setup_ap(req) && web_request(req, setup_ap) && setup_deadline > esp_timer_get_time() &&
           authorized_key(req, setup_key);
}

static esp_err_t api_setup_info(httpd_req_t *req)
{
    return json(req, "200 OK", from_setup_ap(req) ? "{\"setup\":true}" : "{\"setup\":false}");
}

static esp_err_t api_claim(httpd_req_t *req)
{
    if (!from_setup_ap(req) || !web_request(req, setup_ap)) {
        return json(req, "403 Forbidden", "{\"error\":\"Open the setup page on the bridge Wi-Fi first\"}");
    }
    if (setup_deadline > esp_timer_get_time()) {
        return json(req, "409 Conflict", "{\"error\":\"Setup is already open. Continue in the original tab or wait for it to expire.\"}");
    }
    if (atomic_exchange(&trial_state, TRIAL_NONE) != TRIAL_NONE) {
        esp_wifi_disconnect();
    }
    atomic_store(&trial_reason, 0);
    random_hex(setup_key, 32);
    setup_deadline = esp_timer_get_time() + INT64_C(300000000);
    char body[56];
    snprintf(body, sizeof(body), "{\"key\":\"%s\"}", setup_key);
    return json(req, "201 Created", body);
}

static esp_err_t api_claim_status(httpd_req_t *req)
{
    if (!setup_session(req)) {
        return json(req, "403 Forbidden", "{\"error\":\"Setup session expired. Start setup again.\"}");
    }
    int stage = atomic_load(&trial_state);
    if (stage == TRIAL_JOINING && esp_timer_get_time() >= trial_deadline) {
        esp_wifi_disconnect();
        atomic_store(&trial_state, TRIAL_FAILED);
        stage = TRIAL_FAILED;
    }
    static const char *const stages[] = {"ready", "joining", "connected", "failed"};
    char body[224];
    esp_netif_ip_info_t ip = {0};
    if (stage == TRIAL_CONNECTED) {
        esp_netif_get_ip_info(station, &ip);
    }
    snprintf(body, sizeof(body), "{\"stage\":\"%s\",\"ip\":\"" IPSTR
             "\",\"reason\":%u}", stages[stage], IP2STR(&ip.ip), atomic_load(&trial_reason));
    return json(req, "200 OK", body);
}

static bool compatible_auth(wifi_auth_mode_t auth)
{
    return auth == WIFI_AUTH_WPA2_PSK || auth == WIFI_AUTH_WPA_WPA2_PSK ||
           auth == WIFI_AUTH_WPA2_WPA3_PSK;
}

static void collect_scan_results(wifi_ap_record_t *records, uint16_t count)
{
    xSemaphoreTake(scan_lock, portMAX_DELAY);
    for (size_t i = 0; i < count; ++i) {
        const wifi_ap_record_t *ap = &records[i];
        if (!ap->ssid[0]) {
            continue;
        }
        size_t slot = 0;
        while (slot < discovered_count &&
               strncmp(discovered[slot].ssid, (const char *)ap->ssid, sizeof(ap->ssid))) {
            ++slot;
        }
        const bool supported = compatible_auth(ap->authmode);
        if (slot == discovered_count) {
            if (discovered_count == MAX_NETWORKS) {
                continue;
            }
            ++discovered_count;
            discovered[slot].rssi = ap->rssi;
        } else if (ap->rssi > discovered[slot].rssi) {
            discovered[slot].rssi = ap->rssi;
        }
        memcpy(discovered[slot].ssid, ap->ssid, sizeof(ap->ssid));
        discovered[slot].ssid[32] = 0;
        discovered[slot].supported |= supported;
    }
    xSemaphoreGive(scan_lock);
}

static void scan_worker(void *unused)
{
    (void)unused;
    wifi_ap_record_t *records = calloc(MAX_NETWORKS, sizeof(*records));
    if (records) {
        int64_t deadline = esp_timer_get_time() + INT64_C(20000000);
        for (unsigned pass = 0; !atomic_load(&scan_stop) && esp_timer_get_time() < deadline; ++pass) {
            // Give quiet APs a full dwell. Alternate probes and listening for beacons.
            const bool passive = pass % 2 == 1;
            const wifi_scan_config_t scan = {
                .scan_type = passive ? WIFI_SCAN_TYPE_PASSIVE : WIFI_SCAN_TYPE_ACTIVE,
                .scan_time = {.active = {.min = 0, .max = 120}, .passive = 130},
            };
            esp_err_t result = esp_wifi_scan_start(&scan, true);
            if (result == ESP_OK) {
                uint16_t count = MAX_NETWORKS;
                result = esp_wifi_scan_get_ap_records(&count, records);
                if (result == ESP_OK) {
                    collect_scan_results(records, count);
                    atomic_fetch_add(&scan_rounds, 1);
                } else {
                    esp_wifi_clear_ap_list();
                }
            }
            atomic_store(&scan_error, result);
            if (!atomic_load(&scan_stop)) {
                vTaskDelay(pdMS_TO_TICKS(450));
            }
        }
    } else {
        atomic_store(&scan_error, ESP_ERR_NO_MEM);
    }
    free(records);
    atomic_store(&scan_running, false);
    vTaskDelete(NULL);
}

static esp_err_t api_scan_start(httpd_req_t *req)
{
    if (!(setup_mode ? setup_session(req) : lan_web_request(req))) {
        return json(req, "403 Forbidden", "{\"error\":\"Open the Wii Bridge web page first\"}");
    }
    if (atomic_load(&trial_state) == TRIAL_JOINING) {
        return json(req, "409 Conflict", "{\"error\":\"Wait for the Wi-Fi connection test\"}");
    }
    if (!atomic_exchange(&scan_running, true)) {
        atomic_store(&scan_stop, false);
        atomic_store(&scan_rounds, 0);
        atomic_store(&scan_error, ESP_OK);
        xSemaphoreTake(scan_lock, portMAX_DELAY);
        memset(discovered, 0, sizeof(discovered));
        discovered_count = 0;
        xSemaphoreGive(scan_lock);
        if (xTaskCreate(scan_worker, "wifi_scan", 4096, NULL, 3, NULL) != pdPASS) {
            atomic_store(&scan_running, false);
            return json(req, "503 Service Unavailable", "{\"error\":\"Could not start the Wi-Fi scan\"}");
        }
    }
    return json(req, "202 Accepted", "{\"scanning\":true}");
}

static esp_err_t api_scan_status(httpd_req_t *req)
{
    if (!(setup_mode ? setup_session(req) : lan_web_request(req))) {
        return json(req, "403 Forbidden", "{\"error\":\"Open the Wii Bridge web page first\"}");
    }
    struct discovered_network snapshot[MAX_NETWORKS];
    xSemaphoreTake(scan_lock, portMAX_DELAY);
    size_t count = discovered_count;
    memcpy(snapshot, discovered, count * sizeof(snapshot[0]));
    xSemaphoreGive(scan_lock);
    cJSON *root = cJSON_CreateObject();
    cJSON *list = root ? cJSON_AddArrayToObject(root, "networks") : NULL;
    for (size_t i = 0; list && i < count; ++i) {
        const struct discovered_network *ap = &snapshot[i];
        cJSON *entry = cJSON_CreateObject();
        if (!entry || !cJSON_AddStringToObject(entry, "ssid", ap->ssid) ||
            !cJSON_AddNumberToObject(entry, "rssi", ap->rssi) ||
            !cJSON_AddBoolToObject(entry, "supported", ap->supported) ||
            !cJSON_AddItemToArray(list, entry)) {
            cJSON_Delete(entry);
            break;
        }
    }
    char *body = NULL;
    if (list && cJSON_AddBoolToObject(root, "scanning", atomic_load(&scan_running)) &&
        cJSON_AddNumberToObject(root, "rounds", atomic_load(&scan_rounds)) &&
        cJSON_AddNumberToObject(root, "error", atomic_load(&scan_error))) {
        body = cJSON_PrintUnformatted(root);
    }
    cJSON_Delete(root);
    if (!body) {
        return json(req, "503 Service Unavailable", "{\"error\":\"Could not format scanned networks\"}");
    }
    esp_err_t result = json(req, "200 OK", body);
    cJSON_free(body);
    return result;
}

static void connect_trial(void *unused)
{
    (void)unused;
    if (atomic_load(&trial_state) != TRIAL_JOINING) {
        return;
    }
    if (atomic_load(&scan_running)) {
        esp_timer_start_once(trial_timer, 150000);
        return;
    }
    wifi_config_t wifi = {0};
    memcpy(wifi.sta.ssid, trial_credentials.ssid, sizeof(wifi.sta.ssid));
    memcpy(wifi.sta.password, trial_credentials.password, sizeof(trial_credentials.password));
    wifi.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    wifi.sta.pmf_cfg.capable = true;
    if (esp_wifi_set_config(WIFI_IF_STA, &wifi) != ESP_OK || esp_wifi_connect() != ESP_OK) {
        atomic_store(&trial_state, TRIAL_FAILED);
    }
}

static esp_err_t index_page(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(req, "Content-Security-Policy",
                       "default-src 'none'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; "
                       "connect-src 'self'; frame-ancestors 'none'; base-uri 'none'");
    return httpd_resp_sendstr(req, web_page);
}

static esp_err_t api_control(httpd_req_t *req)
{
    const enum bridge_action action = *(const enum bridge_action *)req->user_ctx;
    const bool automation = action == BRIDGE_STATUS || action == BRIDGE_WAKE || action == BRIDGE_SHUTDOWN;
    if (!lan_web_request(req) && !(automation && integration_request(req))) {
        return json(req, "403 Forbidden", "{\"error\":\"Open the Wii Bridge web page or use an enabled Home Assistant key\"}");
    }
    if (restarting) {
        return json(req, "503 Service Unavailable", "{\"error\":\"reboot pending\"}");
    }
    struct bridge_status status;
    const esp_err_t result = bridge_control(action, &status);
    if (result == ESP_ERR_NOT_FOUND) {
        return json(req, "409 Conflict", "{\"error\":\"pair the Wii first\"}");
    }
    if (result == ESP_ERR_INVALID_STATE) {
        return json(req, "409 Conflict", "{\"error\":\"bridge busy or unavailable\"}");
    }
    if (result != ESP_OK) {
        return json(req, "503 Service Unavailable", "{\"error\":\"bridge request failed\"}");
    }

    esp_netif_ip_info_t ip = {0};
    esp_netif_get_ip_info(station, &ip);
    char body[384];
    snprintf(body, sizeof(body),
             "{\"operation\":\"%s\",\"last_result\":\"%s\",\"paired\":%s,\"bluetooth_ready\":%s,"
             "\"wii_power\":\"unknown\",\"setup_mode\":%s,\"station_ip\":\"" IPSTR "\",\"firmware\":\"%s\"}",
             status.operation, status.last_result, status.paired ? "true" : "false",
             status.available ? "true" : "false", setup_mode ? "true" : "false",
             IP2STR(&ip.ip), esp_app_get_description()->version);
    return json(req, action == BRIDGE_STATUS || action == BRIDGE_UNPAIR ? "200 OK" : "202 Accepted", body);
}

static esp_err_t restart_response(httpd_req_t *req)
{
    if (restarting) {
        return json(req, "409 Conflict", "{\"error\":\"reboot already pending\"}");
    }
    if (esp_timer_start_once(reboot_timer, 1200000) != ESP_OK) {
        return json(req, "500 Internal Server Error", "{\"error\":\"reboot scheduler failed\"}");
    }
    restarting = true;
    return json(req, "202 Accepted", "{\"rebooting\":true}");
}

static esp_err_t api_reboot(httpd_req_t *req)
{
    if (!lan_web_request(req)) {
        return json(req, "403 Forbidden", "{\"error\":\"Open the Wii Bridge web page first\"}");
    }
    return restart_response(req);
}

static esp_err_t save_wifi(httpd_req_t *req, const struct wifi_credentials *config)
{
    if (nvs_set_blob(network_storage, "wifi_v1", config, sizeof(*config)) != ESP_OK ||
        nvs_set_u8(network_storage, "setup_once", 0) != ESP_OK ||
        nvs_commit(network_storage) != ESP_OK) {
        return json(req, "500 Internal Server Error", "{\"error\":\"could not save Wi-Fi settings\"}");
    }
    return restart_response(req);
}

static esp_err_t api_finish_setup(httpd_req_t *req)
{
    if (!setup_session(req)) {
        return json(req, "403 Forbidden", "{\"error\":\"Start setup from the bridge Wi-Fi page first\"}");
    }
    if (atomic_load(&trial_state) != TRIAL_CONNECTED || restarting) {
        return json(req, "409 Conflict", "{\"error\":\"The bridge must finish joining your Wi-Fi first\"}");
    }
    return save_wifi(req, &trial_credentials);
}

static esp_err_t api_integration_key(httpd_req_t *req)
{
    if (!lan_web_request(req)) {
        return json(req, "403 Forbidden", "{\"error\":\"Open the Wii Bridge web page first\"}");
    }
    if (req->method == HTTP_GET) {
        return json(req, "200 OK", integration_key[0] ? "{\"enabled\":true}" : "{\"enabled\":false}");
    }
    if (req->method == HTTP_POST) {
        if (integration_key[0]) {
            return json(req, "409 Conflict", "{\"error\":\"Delete the existing key before creating another\"}");
        }
        char key[33];
        char body[65];
        random_hex(key, 32);
        if (nvs_set_str(network_storage, "ha_key_v1", key) != ESP_OK || nvs_commit(network_storage) != ESP_OK) {
            return json(req, "500 Internal Server Error", "{\"error\":\"Could not save the Home Assistant key\"}");
        }
        memcpy(integration_key, key, sizeof(integration_key));
        snprintf(body, sizeof(body), "{\"enabled\":true,\"key\":\"%s\"}", key);
        return json(req, "201 Created", body);
    }
    esp_err_t result = nvs_erase_key(network_storage, "ha_key_v1");
    if ((result != ESP_OK && result != ESP_ERR_NVS_NOT_FOUND) || nvs_commit(network_storage) != ESP_OK) {
        return json(req, "500 Internal Server Error", "{\"error\":\"Could not delete the Home Assistant key\"}");
    }
    memset(integration_key, 0, sizeof(integration_key));
    return json(req, "200 OK", "{\"enabled\":false}");
}

static esp_err_t api_wifi(httpd_req_t *req)
{
    if (setup_mode ? !setup_session(req) : !lan_web_request(req)) {
        return json(req, "401 Unauthorized", "{\"error\":\"authorization required\"}");
    }
    if (restarting || req->content_len == 0 || req->content_len > 768) {
        return json(req, "400 Bad Request", "{\"error\":\"invalid Wi-Fi configuration request\"}");
    }

    char body[769];
    size_t total = 0;
    while (total < req->content_len) {
        int received = httpd_req_recv(req, body + total, req->content_len - total);
        if (received <= 0) {
            return ESP_FAIL;
        }
        total += received;
    }
    body[total] = '\0';
    // A JSON escaped NUL would silently truncate a C-string credential.
    cJSON *object = memchr(body, 0, total) || strstr(body, "\\u0000")
        ? NULL : cJSON_ParseWithOpts(body, NULL, true);
    const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(object, "ssid");
    const cJSON *password = cJSON_GetObjectItemCaseSensitive(object, "password");
    struct wifi_credentials config = {0};
    if (!cJSON_IsString(ssid) || !cJSON_IsString(password) || !strlen(ssid->valuestring) ||
        strlen(ssid->valuestring) >= sizeof(config.ssid) || strlen(password->valuestring) < 8 ||
        strlen(password->valuestring) >= sizeof(config.password)) {
        cJSON_Delete(object);
        return json(req, "400 Bad Request",
                    "{\"error\":\"SSID must be 1–32 bytes and WPA2 password 8–63 bytes\"}");
    }
    strcpy(config.ssid, ssid->valuestring);
    strcpy(config.password, password->valuestring);
    cJSON_Delete(object);
    if (!setup_mode) {
        return save_wifi(req, &config);
    }
    int stage = atomic_load(&trial_state);
    if (stage == TRIAL_JOINING || stage == TRIAL_CONNECTED) {
        return json(req, "409 Conflict", "{\"error\":\"The bridge is already testing Wi-Fi\"}");
    }
    atomic_store(&scan_stop, true);
    trial_credentials = config;
    trial_deadline = esp_timer_get_time() + INT64_C(40000000);
    atomic_store(&trial_reason, 0);
    atomic_store(&trial_state, TRIAL_JOINING);
    if (esp_timer_start_once(trial_timer, 1000) != ESP_OK) {
        atomic_store(&trial_state, TRIAL_FAILED);
        return json(req, "503 Service Unavailable", "{\"error\":\"could not start the Wi-Fi test. Try again.\"}");
    }
    return json(req, "202 Accepted", "{\"joining\":true}");
}

static esp_err_t api_update(httpd_req_t *req)
{
    if (!lan_web_request(req)) {
        return json(req, "403 Forbidden", "{\"error\":\"Open the Wii Bridge web page first\"}");
    }
    struct bridge_status status;
    if (restarting || setup_mode || bridge_control(BRIDGE_STATUS, &status) != ESP_OK ||
        strcmp(status.operation, "idle")) {
        return json(req, "409 Conflict", "{\"error\":\"OTA requires station mode and an idle bridge\"}");
    }

    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (!target || !req->content_len || req->content_len > target->size) {
        return json(req, "400 Bad Request", "{\"error\":\"image does not fit an OTA slot\"}");
    }
    esp_ota_handle_t writer;
    if (esp_ota_begin(target, req->content_len, &writer) != ESP_OK) {
        return json(req, "500 Internal Server Error", "{\"error\":\"could not start OTA\"}");
    }

    uint8_t buffer[2048];
    size_t remaining = req->content_len;
    while (remaining) {
        size_t block = remaining > sizeof(buffer) ? sizeof(buffer) : remaining;
        int received = httpd_req_recv(req, (char *)buffer, block);
        if (received <= 0) {
            esp_ota_abort(writer);
            return ESP_FAIL;
        }
        if (esp_ota_write(writer, buffer, received) != ESP_OK) {
            esp_ota_abort(writer);
            return json(req, "400 Bad Request", "{\"error\":\"invalid ESP32 image or write error\"}");
        }
        remaining -= received;
    }

    esp_app_desc_t description;
    if (esp_ota_end(writer) != ESP_OK ||
        esp_ota_get_partition_description(target, &description) != ESP_OK ||
        strncmp(description.project_name, "wii-bridge", sizeof(description.project_name))) {
        return json(req, "400 Bad Request", "{\"error\":\"expected a valid Wii Bridge application image\"}");
    }
    if (esp_ota_set_boot_partition(target) != ESP_OK) {
        return json(req, "500 Internal Server Error", "{\"error\":\"could not select OTA image\"}");
    }
    return restart_response(req);
}

static esp_err_t start_server(void)
{
    static const enum bridge_action status = BRIDGE_STATUS, wake = BRIDGE_WAKE;
    static const enum bridge_action shutdown = BRIDGE_SHUTDOWN, pair = BRIDGE_PAIR, unpair = BRIDGE_UNPAIR;
    const httpd_uri_t routes[] = {
        {"/", HTTP_GET, index_page, NULL},
        {"/api/setup", HTTP_GET, api_setup_info, NULL},
        {"/api/setup/session", HTTP_POST, api_claim, NULL},
        {"/api/setup/session", HTTP_GET, api_claim_status, NULL},
        {"/api/wifi/scan", HTTP_POST, api_scan_start, NULL},
        {"/api/wifi/scan", HTTP_GET, api_scan_status, NULL},
        {"/api/setup/finish", HTTP_POST, api_finish_setup, NULL},
        {"/api/integration/key", HTTP_GET, api_integration_key, NULL},
        {"/api/integration/key", HTTP_POST, api_integration_key, NULL},
        {"/api/integration/key", HTTP_DELETE, api_integration_key, NULL},
        {"/api/status", HTTP_GET, api_control, (void *)&status},
        {"/api/power/on", HTTP_POST, api_control, (void *)&wake},
        {"/api/power/off", HTTP_POST, api_control, (void *)&shutdown},
        {"/api/pair", HTTP_POST, api_control, (void *)&pair},
        {"/api/unpair", HTTP_POST, api_control, (void *)&unpair},
        {"/api/reboot", HTTP_POST, api_reboot, NULL},
        {"/api/wifi", HTTP_POST, api_wifi, NULL},
        {"/api/update", HTTP_POST, api_update, NULL},
    };
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.max_uri_handlers = sizeof(routes) / sizeof(routes[0]);
    config.lru_purge_enable = true;
    httpd_handle_t server = NULL;
    ESP_RETURN_ON_ERROR(httpd_start(&server, &config), TAG, "start HTTP server");
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        esp_err_t result = httpd_register_uri_handler(server, &routes[i]);
        if (result != ESP_OK) {
            httpd_stop(server);
            return result;
        }
    }
    return ESP_OK;
}

esp_err_t network_start(bridge_control_fn control)
{
    bridge_control = control;
    ESP_RETURN_ON_ERROR(nvs_open("bridge_net", NVS_READWRITE, &network_storage), TAG, "open network storage");
    ESP_RETURN_ON_ERROR(load_secrets(), TAG, "load setup password");
    size_t key_length = sizeof(integration_key);
    if (nvs_get_str(network_storage, "ha_key_v1", integration_key, &key_length) != ESP_OK ||
        key_length != sizeof(integration_key)) {
        memset(integration_key, 0, sizeof(integration_key));
    }
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "initialize network");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "start event loop");

    station = esp_netif_create_default_wifi_sta();
    setup_ap = esp_netif_create_default_wifi_ap();
    scan_lock = xSemaphoreCreateMutex();
    if (!station || !setup_ap || !scan_lock) {
        return ESP_ERR_NO_MEM;
    }
    ESP_RETURN_ON_ERROR(esp_netif_set_hostname(station, "wii-bridge"), TAG, "set hostname");
    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "initialize Wi-Fi");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "select Wi-Fi storage");
    const esp_timer_create_args_t retry_args = {.callback = retry_wifi, .name = "wifi_retry"};
    const esp_timer_create_args_t reboot_args = {.callback = reboot, .name = "web_reboot"};
    ESP_RETURN_ON_ERROR(esp_timer_create(&retry_args, &retry_timer), TAG, "create retry timer");
    ESP_RETURN_ON_ERROR(esp_timer_create(&reboot_args, &reboot_timer), TAG, "create reboot timer");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, network_event, NULL),
                        TAG, "register Wi-Fi events");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, network_event, NULL),
                        TAG, "register IP events");

    struct wifi_credentials config;
    size_t length = sizeof(config);
    esp_err_t result = nvs_get_blob(network_storage, "wifi_v1", &config, &length);
    const bool configured = result == ESP_OK && length == sizeof(config) &&
                            config.ssid[0] && config.ssid[32] == 0 && config.password[63] == 0;
    uint8_t force_setup = 0;
    nvs_get_u8(network_storage, "setup_once", &force_setup);
    setup_mode = !configured || force_setup;
    ap_password = configured || force_setup ? secrets.setup_password : initial_ap_password;
    uint8_t mac[6];
    ESP_RETURN_ON_ERROR(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP), TAG, "read AP address");
    snprintf(ap_name, sizeof(ap_name), "Wii-Bridge-%02X%02X", mac[4], mac[5]);

    wifi_config_t wifi = {0};
    if (setup_mode) {
        strcpy((char *)wifi.ap.ssid, ap_name);
        strcpy((char *)wifi.ap.password, ap_password);
        wifi.ap.channel = 1;
        wifi.ap.authmode = WIFI_AUTH_WPA2_PSK;
        wifi.ap.max_connection = 2;
        const esp_timer_create_args_t trial_args = {.callback = connect_trial, .name = "wifi_trial"};
        ESP_RETURN_ON_ERROR(esp_timer_create(&trial_args, &trial_timer), TAG, "create setup Wi-Fi timer");
        ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG, "select setup mode");
        ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &wifi), TAG, "configure setup AP");
    } else {
        memcpy(wifi.sta.ssid, config.ssid, sizeof(wifi.sta.ssid));
        memcpy(wifi.sta.password, config.password, sizeof(config.password));
        wifi.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        wifi.sta.pmf_cfg.capable = true;
        ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "select station mode");
        ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wifi), TAG, "configure station");
    }
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start Wi-Fi");
    ESP_RETURN_ON_ERROR(start_server(), TAG, "start web controls");
    ready = true;
    if (setup_mode) {
        ESP_LOGI(TAG, "Setup Wi-Fi %s is available at http://192.168.4.1/", ap_name);
    }
    return ESP_OK;
}

void network_show_setup(void)
{
    if (!ready) {
        puts("Network unavailable");
        return;
    }
    if (setup_mode) {
        printf("Setup SSID: %s\nSetup password: %s\nSetup page: http://192.168.4.1/\n",
               ap_name, ap_password);
    } else {
        esp_netif_ip_info_t ip = {0};
        esp_netif_get_ip_info(station, &ip);
        printf("Station IP: " IPSTR "\n", IP2STR(&ip.ip));
    }
}

void network_enter_setup(void)
{
    if (!ready || nvs_set_u8(network_storage, "setup_once", 1) != ESP_OK ||
        nvs_commit(network_storage) != ESP_OK) {
        puts("Could not enter Wi-Fi setup");
        return;
    }
    esp_restart();
}
