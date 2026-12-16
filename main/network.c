// SPDX-License-Identifier: MIT
#include "network.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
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
    char token[33];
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
static esp_timer_handle_t setup_button_timer;
static portMUX_TYPE setup_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t setup_deadline;
static bool setup_confirmed;
static char setup_key[33];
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
        return length == sizeof(secrets) && secrets.token[32] == '\0' &&
               secrets.setup_password[16] == '\0' && strlen(secrets.token) == 32 &&
               strlen(secrets.setup_password) == 16 ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }
    if (result != ESP_ERR_NVS_NOT_FOUND) {
        return result;
    }
    random_hex(secrets.token, 32);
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
    char supplied[sizeof(bearer_prefix) + sizeof(secrets.token)];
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

static bool authorized(httpd_req_t *req)
{
    return authorized_key(req, secrets.token);
}

static void sample_setup_button(void *arg)
{
    (void)arg;
    static int previous = 1;
    static int stable = 1;
    int level = gpio_get_level(GPIO_NUM_0);
    if (level == previous && level != stable) {
        stable = level;
        if (!level) {
            int64_t now = esp_timer_get_time();
            portENTER_CRITICAL(&setup_lock);
            if (setup_deadline > now && !setup_confirmed) {
                setup_confirmed = true;
                setup_deadline = now + INT64_C(300000000);
            }
            portEXIT_CRITICAL(&setup_lock);
        }
    }
    previous = level;
}

static bool setup_session(httpd_req_t *req, bool require_confirmation)
{
    if (!setup_mode || !authorized_key(req, setup_key)) {
        return false;
    }
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&setup_lock);
    bool available = setup_deadline > now && (!require_confirmation || setup_confirmed);
    portEXIT_CRITICAL(&setup_lock);
    return available;
}

static esp_err_t api_setup_info(httpd_req_t *req)
{
    return json(req, "200 OK", setup_mode ? "{\"setup\":true}" : "{\"setup\":false}");
}

static esp_err_t api_claim(httpd_req_t *req)
{
    if (!setup_mode) {
        return json(req, "404 Not Found", "{\"error\":\"setup mode is inactive\"}");
    }
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&setup_lock);
    bool occupied = setup_deadline > now;
    if (!occupied) {
        setup_confirmed = false;
        setup_deadline = 0;
    }
    portEXIT_CRITICAL(&setup_lock);
    if (occupied) {
        return json(req, "409 Conflict", "{\"error\":\"A setup session is already active. Continue in the original tab or wait for it to expire.\"}");
    }
    if (atomic_exchange(&trial_state, TRIAL_NONE) != TRIAL_NONE) {
        esp_wifi_disconnect();
    }
    atomic_store(&trial_reason, 0);
    random_hex(setup_key, 32);
    portENTER_CRITICAL(&setup_lock);
    setup_deadline = esp_timer_get_time() + INT64_C(45000000);
    portEXIT_CRITICAL(&setup_lock);
    char body[56];
    snprintf(body, sizeof(body), "{\"key\":\"%s\"}", setup_key);
    return json(req, "201 Created", body);
}

static esp_err_t api_claim_status(httpd_req_t *req)
{
    if (!setup_session(req, false)) {
        return json(req, "403 Forbidden", "{\"error\":\"Setup session expired. Start setup again.\"}");
    }
    if (!setup_session(req, true)) {
        return json(req, "200 OK", "{\"confirmed\":false}");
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
    snprintf(body, sizeof(body), "{\"confirmed\":true,\"stage\":\"%s\",\"ip\":\"" IPSTR
             "\",\"reason\":%u,\"token\":\"%s\"}", stages[stage], IP2STR(&ip.ip),
             atomic_load(&trial_reason), stage == TRIAL_CONNECTED ? secrets.token : "");
    return json(req, "200 OK", body);
}

static esp_err_t api_scan(httpd_req_t *req)
{
    if (!setup_session(req, true)) {
        return json(req, "403 Forbidden", "{\"error\":\"Confirm setup with the BOOT button first\"}");
    }
    if (atomic_load(&trial_state) == TRIAL_JOINING) {
        return json(req, "409 Conflict", "{\"error\":\"Wait for the Wi-Fi connection test\"}");
    }
    const wifi_scan_config_t scan = {.scan_time.active = {.min = 25, .max = 85}};
    if (esp_wifi_scan_start(&scan, true) != ESP_OK) {
        return json(req, "503 Service Unavailable", "{\"error\":\"Wi-Fi scan failed. You can enter the network name manually.\"}");
    }

    enum { MAX_ACCESS_POINTS = 32 };
    wifi_ap_record_t *records = calloc(MAX_ACCESS_POINTS, sizeof(*records));
    uint16_t count = MAX_ACCESS_POINTS;
    if (!records || esp_wifi_scan_get_ap_records(&count, records) != ESP_OK) {
        free(records);
        esp_wifi_clear_ap_list();
        return json(req, "503 Service Unavailable", "{\"error\":\"Could not read scanned networks\"}");
    }
    cJSON *list = cJSON_CreateArray();
    for (size_t i = 0; list && i < count; ++i) {
        const wifi_ap_record_t *ap = &records[i];
        if (!ap->ssid[0]) {
            continue;
        }
        bool duplicate = false;
        for (size_t j = 0; j < i; ++j) {
            if (!memcmp(records[j].ssid, ap->ssid, sizeof(ap->ssid)) &&
                records[j].authmode == ap->authmode) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }
        cJSON *entry = cJSON_CreateObject();
        if (!entry || !cJSON_AddStringToObject(entry, "ssid", (const char *)ap->ssid) ||
            !cJSON_AddNumberToObject(entry, "rssi", ap->rssi) ||
            !cJSON_AddBoolToObject(entry, "supported", ap->authmode == WIFI_AUTH_WPA2_PSK ||
                ap->authmode == WIFI_AUTH_WPA_WPA2_PSK || ap->authmode == WIFI_AUTH_WPA2_WPA3_PSK) ||
            !cJSON_AddItemToArray(list, entry)) {
            cJSON_Delete(entry);
            break;
        }
    }
    free(records);
    char *body = list ? cJSON_PrintUnformatted(list) : NULL;
    cJSON_Delete(list);
    if (!body) {
        return json(req, "503 Service Unavailable", "{\"error\":\"Could not format scanned networks\"}");
    }
    esp_err_t result = json(req, "200 OK", body);
    cJSON_free(body);
    return result;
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
    if (!authorized(req)) {
        return json(req, "401 Unauthorized", "{\"error\":\"authorization required\"}");
    }
    if (restarting) {
        return json(req, "503 Service Unavailable", "{\"error\":\"reboot pending\"}");
    }
    const enum bridge_action action = *(const enum bridge_action *)req->user_ctx;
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
    esp_err_t result = esp_timer_start_once(reboot_timer, 1200000);
    if (result != ESP_OK) {
        return json(req, "500 Internal Server Error", "{\"error\":\"reboot scheduler failed\"}");
    }
    restarting = true;
    return json(req, "202 Accepted", "{\"rebooting\":true}");
}

static esp_err_t api_reboot(httpd_req_t *req)
{
    if (!authorized(req)) {
        return json(req, "401 Unauthorized", "{\"error\":\"authorization required\"}");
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
    if (!setup_session(req, true)) {
        return json(req, "403 Forbidden", "{\"error\":\"Confirm setup with the BOOT button first\"}");
    }
    if (atomic_load(&trial_state) != TRIAL_CONNECTED || restarting) {
        return json(req, "409 Conflict", "{\"error\":\"The bridge must finish joining your Wi-Fi first\"}");
    }
    return save_wifi(req, &trial_credentials);
}

static esp_err_t api_wifi(httpd_req_t *req)
{
    if (setup_mode ? !setup_session(req, true) : !authorized(req)) {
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
    wifi_config_t wifi = {0};
    memcpy(wifi.sta.ssid, config.ssid, sizeof(wifi.sta.ssid));
    memcpy(wifi.sta.password, config.password, sizeof(config.password));
    wifi.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    wifi.sta.pmf_cfg.capable = true;
    if (esp_wifi_set_config(WIFI_IF_STA, &wifi) != ESP_OK) {
        return json(req, "500 Internal Server Error", "{\"error\":\"could not start the Wi-Fi test\"}");
    }
    trial_credentials = config;
    trial_deadline = esp_timer_get_time() + INT64_C(30000000);
    atomic_store(&trial_reason, 0);
    atomic_store(&trial_state, TRIAL_JOINING);
    if (esp_wifi_connect() != ESP_OK) {
        atomic_store(&trial_state, TRIAL_FAILED);
        return json(req, "503 Service Unavailable", "{\"error\":\"could not join Wi-Fi. Try again.\"}");
    }
    return json(req, "202 Accepted", "{\"joining\":true}");
}

static esp_err_t api_update(httpd_req_t *req)
{
    if (!authorized(req)) {
        return json(req, "401 Unauthorized", "{\"error\":\"authorization required\"}");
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
        {"/api/setup/scan", HTTP_POST, api_scan, NULL},
        {"/api/setup/finish", HTTP_POST, api_finish_setup, NULL},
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
    ESP_RETURN_ON_ERROR(load_secrets(), TAG, "load secrets");
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "initialize network");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "start event loop");

    station = esp_netif_create_default_wifi_sta();
    esp_netif_t *soft_ap = esp_netif_create_default_wifi_ap();
    if (!station || !soft_ap) {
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
        const gpio_config_t button = {
            .pin_bit_mask = 1ULL << GPIO_NUM_0, .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
        };
        ESP_RETURN_ON_ERROR(gpio_config(&button), TAG, "configure BOOT button");
        const esp_timer_create_args_t setup_args = {.callback = sample_setup_button, .name = "setup_button"};
        ESP_RETURN_ON_ERROR(esp_timer_create(&setup_args, &setup_button_timer), TAG, "create BOOT timer");
        ESP_RETURN_ON_ERROR(esp_timer_start_periodic(setup_button_timer, 20000), TAG, "watch BOOT button");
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
    printf("API token: %s\n", secrets.token);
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
