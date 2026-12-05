#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "driver/usb_serial_jtag.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "setup.h"
#include "touch_calibration.h"

#define SETUP_SSID "Beetle Setup"
#define SETUP_URL "http://192.168.4.1/"

enum { OPEN, CLOSE, SAVE_WIFI, SCAN };
enum { OFF, STARTING, READY, JOINING, SAVED, FAILED, UNAVAILABLE, PASSWORD_NEEDED, PROFILES_FULL };
enum { MAX_PROFILES = 8, MAX_NETWORKS = 24 };
typedef struct {
    char ssid[33];
    char password[65];
} wifi_profile_t;
typedef struct {
    wifi_profile_t wifi;
    char api_key[256];
} legacy_settings_t;
typedef struct {
    uint8_t count;
    wifi_profile_t profiles[MAX_PROFILES];
} wifi_profiles_t;
typedef struct {
    int operation;
    wifi_profile_t wifi;
    bool open;
    bool usb;
} setup_command_t;
typedef struct {
    char ssid[33];
    wifi_auth_mode_t auth;
} scanned_network_t;
static QueueHandle_t commands;
static EventGroupHandle_t wifi_events;
static atomic_int state;
static atomic_bool save_pending;
static atomic_bool scan_pending;
static atomic_bool key_saved;
static SemaphoreHandle_t scan_mutex;
static scanned_network_t scanned[MAX_NETWORKS];
static unsigned scanned_count;
static bool scan_failed;
static atomic_bool phone_joined;
static char ap_password[13];
static lv_obj_t *panel;
static lv_obj_t *pet_screen;
static lv_obj_t *status_label;
static lv_obj_t *qr_code;
static lv_obj_t *qr_instruction;
static lv_obj_t *qr_details;
static lv_timer_t *panel_timer;
static int shown_qr_step;

static const char *state_text(int value)
{
    static const char *const messages[] = {
        "Setup closed", "Starting setup...", "Ready for iPhone", "Testing Wi-Fi...",
        "Connected and saved", "Could not save. Check Wi-Fi and retry.", "Setup unavailable",
        "Enter the Wi-Fi password.", "Saved network list is full.",
    };
    return messages[value];
}

// The setup server is reachable only through its temporary access point.
static bool from_setup_network(httpd_req_t *request)
{
    struct sockaddr_storage address;
    socklen_t size = sizeof(address);
    if (getsockname(httpd_req_to_sockfd(request), (struct sockaddr *)&address, &size) != 0) {
        return false;
    }
    if (address.ss_family == AF_INET) {
        return ((struct sockaddr_in *)&address)->sin_addr.s_addr == inet_addr("192.168.4.1");
    }
#if LWIP_IPV6
    if (address.ss_family == AF_INET6) {
        const uint8_t *ip = ((struct sockaddr_in6 *)&address)->sin6_addr.s6_addr;
        static const uint8_t mapped_ap[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 255, 255, 192, 168, 4, 1};
        return memcmp(ip, mapped_ap, sizeof(mapped_ap)) == 0;
    }
#endif
    return false;
}

extern const char setup_html[] asm("_binary_setup_html_start");

static esp_err_t send_json(httpd_req_t *request, cJSON *json)
{
    char *encoded = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!encoded) {
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Could not encode reply");
    }
    httpd_resp_set_type(request, "application/json; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    esp_err_t result = httpd_resp_sendstr(request, encoded);
    cJSON_free(encoded);
    return result;
}

static esp_err_t send_ok(httpd_req_t *request)
{
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, "{\"ok\":true}");
}

static esp_err_t home(httpd_req_t *request)
{
    if (!from_setup_network(request)) {
        return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Join Beetle Setup first");
    }
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, setup_html);
}

static bool load_legacy(nvs_handle_t store, legacy_settings_t *settings)
{
    size_t size = sizeof(*settings);
    if (nvs_get_blob(store, "settings", settings, &size) != ESP_OK || size != sizeof(*settings)) {
        return false;
    }
    settings->wifi.ssid[sizeof(settings->wifi.ssid) - 1] = '\0';
    settings->wifi.password[sizeof(settings->wifi.password) - 1] = '\0';
    settings->api_key[sizeof(settings->api_key) - 1] = '\0';
    return true;
}

static void load_profiles(nvs_handle_t store, wifi_profiles_t *profiles)
{
    memset(profiles, 0, sizeof(*profiles));
    size_t size = sizeof(*profiles);
    if (nvs_get_blob(store, "wifi_profiles", profiles, &size) == ESP_OK &&
        size == sizeof(*profiles) && profiles->count <= MAX_PROFILES) {
        for (unsigned i = 0; i < profiles->count; ++i) {
            profiles->profiles[i].ssid[32] = '\0';
            profiles->profiles[i].password[64] = '\0';
        }
        return;
    }

    memset(profiles, 0, sizeof(*profiles));
    legacy_settings_t legacy;
    if (load_legacy(store, &legacy) && legacy.wifi.ssid[0]) {
        profiles->count = 1;
        profiles->profiles[0] = legacy.wifi;
    }
}

static bool has_key(nvs_handle_t store)
{
    size_t size = 0;
    if (nvs_get_str(store, "api_key", NULL, &size) == ESP_OK) {
        return size > 1;
    }
    legacy_settings_t legacy;
    return load_legacy(store, &legacy) && legacy.api_key[0];
}

static cJSON *status_json(bool usb)
{
    cJSON *json = cJSON_CreateObject();
    cJSON *names = cJSON_AddArrayToObject(json, "saved_networks");
    if (!names) {
        cJSON_Delete(json);
        return NULL;
    }
    nvs_handle_t store;
    if (nvs_open("beetle_setup", NVS_READONLY, &store) == ESP_OK) {
        wifi_profiles_t profiles;
        load_profiles(store, &profiles);
        nvs_close(store);
        for (unsigned i = 0; i < profiles.count; ++i) {
            cJSON_AddItemToArray(names, cJSON_CreateString(profiles.profiles[i].ssid));
        }
    }
    int current = atomic_load(&state);
    bool joining = atomic_load(&save_pending);
    cJSON_AddStringToObject(json, "message", joining ? "Testing Wi-Fi..." :
                            usb && current == OFF ? "USB connected" : state_text(current));
    cJSON_AddBoolToObject(json, "joining", joining);
    cJSON_AddBoolToObject(json, "key_saved", atomic_load(&key_saved));
    return json;
}

static esp_err_t report_status(httpd_req_t *request)
{
    if (!from_setup_network(request)) {
        return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Join Beetle Setup first");
    }
    return send_json(request, status_json(false));
}

static cJSON *read_form(httpd_req_t *request)
{
    char content_type[32], setup_header[4];
    if (!from_setup_network(request) ||
        httpd_req_get_hdr_value_str(request, "Content-Type", content_type, sizeof(content_type)) != ESP_OK ||
        strcmp(content_type, "application/json") != 0 ||
        httpd_req_get_hdr_value_str(request, "X-Beetle-Setup", setup_header, sizeof(setup_header)) != ESP_OK ||
        strcmp(setup_header, "1") != 0 || request->content_len < 2 || request->content_len > 1024) {
        return NULL;
    }
    char body[1025];
    size_t used = 0;
    while (used < request->content_len) {
        int received = httpd_req_recv(request, body + used, request->content_len - used);
        if (received <= 0) {
            return NULL;
        }
        used += received;
    }
    body[used] = '\0';
    return cJSON_ParseWithLengthOpts(body, used + 1, NULL, true);
}

static bool copy_field(cJSON *json, const char *name, char *dest, size_t size)
{
    cJSON *field = cJSON_GetObjectItemCaseSensitive(json, name);
    if (!cJSON_IsString(field) || strlen(field->valuestring) >= size) {
        return false;
    }
    strcpy(dest, field->valuestring);
    return true;
}

static const char *queue_wifi(cJSON *json, bool usb)
{
    setup_command_t command = {.operation = SAVE_WIFI, .usb = usb};
    wifi_profile_t *wifi = &command.wifi;
    cJSON *open = cJSON_GetObjectItemCaseSensitive(json, "open");
    command.open = cJSON_IsTrue(open);
    bool valid = cJSON_IsBool(open) &&
        copy_field(json, "ssid", wifi->ssid, sizeof(wifi->ssid)) &&
        copy_field(json, "password", wifi->password, 64) &&
        wifi->ssid[0] && (command.open ? !wifi->password[0] :
                          (!wifi->password[0] || strlen(wifi->password) >= 8));
    if (!valid) {
        return "Check network name and password";
    }
    if (atomic_exchange(&save_pending, true)) {
        return "Already testing Wi-Fi";
    }
    if (xQueueSend(commands, &command, 0) != pdPASS) {
        atomic_store(&save_pending, false);
        return "Setup busy";
    }
    return NULL;
}

static const char *save_api_key(cJSON *json)
{
    char key[256];
    bool valid = copy_field(json, "api_key", key, sizeof(key)) &&
        strncmp(key, "sk-", 3) == 0 && strlen(key) >= 20;
    for (const char *p = key; valid && *p; ++p) {
        valid = !isspace((unsigned char)*p);
    }
    if (!valid) {
        return "Enter a valid OpenAI API key";
    }
    nvs_handle_t store;
    esp_err_t result = nvs_open("beetle_setup", NVS_READWRITE, &store);
    if (result == ESP_OK) {
        result = nvs_set_str(store, "api_key", key);
        if (result == ESP_OK) {
            result = nvs_commit(store);
        }
        nvs_close(store);
    }
    if (result != ESP_OK) {
        return "Could not save API key";
    }
    atomic_store(&key_saved, true);
    return NULL;
}

static const char *queue_scan(bool usb)
{
    if (atomic_exchange(&scan_pending, true)) {
        return NULL;
    }
    setup_command_t command = {.operation = SCAN, .usb = usb};
    if (xQueueSend(commands, &command, 0) != pdPASS) {
        atomic_store(&scan_pending, false);
        return "Setup busy";
    }
    return NULL;
}

static esp_err_t submit_form(httpd_req_t *request)
{
    cJSON *json = read_form(request);
    if (!json) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Use the Beetle setup form");
    }
    const char *error;
    if (strcmp(request->uri, "/wifi") == 0) {
        error = queue_wifi(json, false);
    } else if (strcmp(request->uri, "/api-key") == 0) {
        error = save_api_key(json);
    } else {
        error = queue_scan(false);
    }
    cJSON_Delete(json);
    return error ? httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, error) : send_ok(request);
}

static cJSON *networks_json(void)
{
    cJSON *json = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(json, "networks");
    if (!list) {
        cJSON_Delete(json);
        return NULL;
    }
    xSemaphoreTake(scan_mutex, portMAX_DELAY);
    cJSON_AddBoolToObject(json, "scanning", atomic_load(&scan_pending));
    cJSON_AddBoolToObject(json, "failed", scan_failed);
    for (unsigned i = 0; i < scanned_count; ++i) {
        cJSON *network = cJSON_CreateObject();
        if (network) {
            cJSON_AddStringToObject(network, "ssid", scanned[i].ssid);
            cJSON_AddBoolToObject(network, "open", scanned[i].auth == WIFI_AUTH_OPEN);
            cJSON_AddBoolToObject(network, "enterprise", scanned[i].auth == WIFI_AUTH_WPA2_ENTERPRISE ||
                               scanned[i].auth == WIFI_AUTH_WPA3_ENTERPRISE ||
                               scanned[i].auth == WIFI_AUTH_WPA3_ENT_192);
            cJSON_AddItemToArray(list, network);
        }
    }
    xSemaphoreGive(scan_mutex);
    return json;
}

static esp_err_t report_networks(httpd_req_t *request)
{
    if (!from_setup_network(request)) {
        return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Join Beetle Setup first");
    }
    return send_json(request, networks_json());
}

static void handle_usb_line(const char *line)
{
    static const char prefix[] = "BEETLE ";
    if (strncmp(line, prefix, sizeof(prefix) - 1) != 0) {
        return;
    }
    cJSON *command = cJSON_Parse(line + sizeof(prefix) - 1);
    cJSON *id = cJSON_GetObjectItemCaseSensitive(command, "id");
    cJSON *operation = cJSON_GetObjectItemCaseSensitive(command, "op");
    if (!cJSON_IsNumber(id) || !cJSON_IsString(operation)) {
        cJSON_Delete(command);
        return;
    }

    const char *op = operation->valuestring;
    cJSON *result = NULL;
    const char *error = NULL;
    if (atomic_load(&state) == STARTING || atomic_load(&state) == UNAVAILABLE) {
        error = "Beetle setup is unavailable. Wait for the device to start.";
    } else if (strcmp(op, "/status") == 0) {
        result = status_json(true);
    } else if (strcmp(op, "/networks") == 0) {
        result = networks_json();
    } else if (strcmp(op, "/wifi") == 0) {
        error = queue_wifi(command, true);
    } else if (strcmp(op, "/api-key") == 0) {
        error = save_api_key(command);
    } else if (strcmp(op, "/scan") == 0) {
        error = queue_scan(true);
    } else {
        error = "Unsupported USB setup command";
    }

    cJSON *reply = cJSON_CreateObject();
    if (reply) {
        cJSON_AddNumberToObject(reply, "id", id->valueint);
        if (error) {
            cJSON_AddStringToObject(reply, "error", error);
        } else {
            if (!result) {
                result = cJSON_CreateObject();
            }
            cJSON_AddItemToObject(reply, "result", result);
            result = NULL;
        }
        char *encoded = cJSON_PrintUnformatted(reply);
        if (encoded) {
            // Frame is separate from normal diagnostic lines. It never includes submitted secrets.
            char *frame = malloc(strlen(encoded) + 10);
            if (frame) {
                int size = sprintf(frame, "\nBEETLE %s\n", encoded);
                usb_serial_jtag_write_bytes(frame, size, pdMS_TO_TICKS(500));
                free(frame);
            }
            cJSON_free(encoded);
        }
        cJSON_Delete(reply);
    }
    cJSON_Delete(result);
    cJSON_Delete(command);
}

static void usb_setup_worker(void *arg)
{
    (void)arg;
    char line[1025];
    uint8_t input[64];
    unsigned used = 0;
    bool discard = false;
    for (;;) {
        int count = usb_serial_jtag_read_bytes(input, sizeof(input), pdMS_TO_TICKS(150));
        for (int i = 0; i < count; ++i) {
            uint8_t byte = input[i];
            if (byte == '\n' || byte == '\r') {
                if (!discard && used) {
                    line[used] = '\0';
                    handle_usb_line(line);
                }
                memset(line, 0, used);
                used = 0;
                discard = false;
            } else if (used == sizeof(line) - 1 || byte < 32) {
                discard = true;
            } else if (!discard) {
                line[used++] = (char)byte;
            }
        }
    }
}

static void start_usb_setup(void)
{
    const usb_serial_jtag_driver_config_t config = {.rx_buffer_size = 2048, .tx_buffer_size = 8192};
    if ((!usb_serial_jtag_is_driver_installed() && usb_serial_jtag_driver_install(&config) != ESP_OK) ||
        xTaskCreate(usb_setup_worker, "usb_setup", 6144, NULL, 3, NULL) != pdPASS) {
        ESP_LOGW("setup", "USB settings interface unavailable");
    } else {
        ESP_LOGI("setup", "USB settings interface ready");
    }
}
static void scan_networks(void)
{
    wifi_scan_config_t options = {
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active = {.min = 45, .max = 95},
    };
    wifi_ap_record_t *records = calloc(MAX_NETWORKS, sizeof(*records));
    uint16_t count = MAX_NETWORKS;
    bool ok = records && esp_wifi_scan_start(&options, true) == ESP_OK;
    if (ok && esp_wifi_scan_get_ap_records(&count, records) != ESP_OK) {
        esp_wifi_clear_ap_list();
        ok = false;
    }
    xSemaphoreTake(scan_mutex, portMAX_DELAY);
    scanned_count = 0;
    scan_failed = !ok;
    for (unsigned i = 0; ok && i < count; ++i) {
        const char *ssid = (const char *)records[i].ssid;
        bool duplicate = !ssid[0];
        for (unsigned j = 0; j < scanned_count; ++j) {
            duplicate |= strcmp(ssid, scanned[j].ssid) == 0;
        }
        if (!duplicate) {
            memcpy(scanned[scanned_count].ssid, records[i].ssid, sizeof(scanned[scanned_count].ssid));
            scanned[scanned_count++].auth = records[i].authmode;
        }
    }
    atomic_store(&scan_pending, false);
    xSemaphoreGive(scan_mutex);
    free(records);
}
static void got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    (void)data;
    xEventGroupSetBits(wifi_events, BIT0);
}

static void station_disconnected(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    const wifi_event_sta_disconnected_t *event = data;
    if (event->reason == WIFI_REASON_NO_AP_FOUND ||
        event->reason == WIFI_REASON_AUTH_FAIL ||
        event->reason == WIFI_REASON_HANDSHAKE_TIMEOUT) {
        xEventGroupSetBits(wifi_events, BIT1);
    }
}

static void setup_client_changed(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)data;
    atomic_store(&phone_joined, id == WIFI_EVENT_AP_STACONNECTED);
}

static esp_err_t begin_join(const wifi_profile_t *settings)
{
    wifi_config_t station = {0};
    memcpy(station.sta.ssid, settings->ssid, strlen(settings->ssid));
    memcpy(station.sta.password, settings->password, strlen(settings->password));
    station.sta.threshold.authmode = settings->password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    esp_wifi_disconnect();
    xEventGroupClearBits(wifi_events, BIT0 | BIT1);
    esp_err_t result = esp_wifi_set_config(WIFI_IF_STA, &station);
    return result == ESP_OK ? esp_wifi_connect() : result;
}

static httpd_handle_t start_setup(void)
{
    atomic_store(&phone_joined, false);
    wifi_config_t ap = {.ap = {.ssid = SETUP_SSID, .channel = 1, .max_connection = 1, .authmode = WIFI_AUTH_WPA2_PSK}};
    memcpy(ap.ap.password, ap_password, sizeof(ap_password));
    if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK ||
        esp_wifi_set_config(WIFI_IF_AP, &ap) != ESP_OK) {
        esp_wifi_set_mode(WIFI_MODE_STA);
        return NULL;
    }
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 6144;
    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) == ESP_OK) {
        const httpd_uri_t routes[] = {
            {.uri = "/", .method = HTTP_GET, .handler = home},
            {.uri = "/status", .method = HTTP_GET, .handler = report_status},
            {.uri = "/wifi", .method = HTTP_POST, .handler = submit_form},
            {.uri = "/api-key", .method = HTTP_POST, .handler = submit_form},
            {.uri = "/scan", .method = HTTP_POST, .handler = submit_form},
            {.uri = "/networks", .method = HTTP_GET, .handler = report_networks},
        };
        for (unsigned i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
            if (httpd_register_uri_handler(server, &routes[i]) != ESP_OK) {
                httpd_stop(server);
                esp_wifi_set_mode(WIFI_MODE_STA);
                return NULL;
            }
        }
        return server;
    }
    esp_wifi_set_mode(WIFI_MODE_STA);
    return NULL;
}

static esp_err_t init_wifi(void)
{
    esp_err_t result;
    if ((result = esp_netif_init()) != ESP_OK ||
        (result = esp_event_loop_create_default()) != ESP_OK) {
        return result;
    }
    if (!esp_netif_create_default_wifi_sta() || !esp_netif_create_default_wifi_ap()) {
        return ESP_ERR_NO_MEM;
    }
    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    if ((result = esp_wifi_init(&config)) != ESP_OK ||
        (result = esp_wifi_set_storage(WIFI_STORAGE_RAM)) != ESP_OK ||
        (result = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, got_ip, NULL)) != ESP_OK ||
        (result = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, station_disconnected, NULL)) != ESP_OK ||
        (result = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, setup_client_changed, NULL)) != ESP_OK ||
        (result = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, setup_client_changed, NULL)) != ESP_OK ||
        (result = esp_wifi_set_mode(WIFI_MODE_STA)) != ESP_OK) {
        return result;
    }
    return esp_wifi_start();
}

static void setup_worker(void *arg)
{
    (void)arg;
    nvs_handle_t store;
    esp_err_t result = init_wifi();
    if (result != ESP_OK || (result = nvs_open("beetle_setup", NVS_READWRITE, &store)) != ESP_OK) {
        ESP_LOGE("setup", "Setup initialization failed: %s", esp_err_to_name(result));
        atomic_store(&state, UNAVAILABLE);
        vTaskDelete(NULL);
        return;
    }
    wifi_profiles_t saved;
    load_profiles(store, &saved);
    atomic_store(&key_saved, has_key(store));
    snprintf(ap_password, sizeof(ap_password), "%08lx%04lx",
             (unsigned long)esp_random(), (unsigned long)(esp_random() & 0xffff));
    atomic_store(&state, OFF);
    if (saved.count) {
        begin_join(&saved.profiles[0]);
    }
    httpd_handle_t server = NULL;
    setup_command_t command;
    TickType_t opened = 0;
    TickType_t last_retry = xTaskGetTickCount();
    for (;;) {
        if (server && xTaskGetTickCount() - opened >= pdMS_TO_TICKS(300000)) {
            httpd_stop(server);
            server = NULL;
            esp_wifi_set_mode(WIFI_MODE_STA);
            atomic_store(&state, OFF);
        }
        if (xQueueReceive(commands, &command, pdMS_TO_TICKS(1000)) != pdPASS) {
            if (!server && saved.count && xTaskGetTickCount() - last_retry >= pdMS_TO_TICKS(10000)) {
                wifi_ap_record_t associated;
                if (esp_wifi_sta_get_ap_info(&associated) != ESP_OK) {
                    esp_wifi_connect();
                }
                last_retry = xTaskGetTickCount();
            }
            continue;
        }
        if (command.operation == OPEN && !server) {
            server = start_setup();
            opened = xTaskGetTickCount();
            atomic_store(&state, server ? READY : UNAVAILABLE);
            if (server) {
                ESP_LOGI("setup", "Setup Wi-Fi started; largest DMA block: %u bytes",
                         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            }
        } else if (command.operation == CLOSE && server) {
            httpd_stop(server);
            server = NULL;
            esp_wifi_set_mode(WIFI_MODE_STA);
            atomic_store(&state, OFF);
        } else if (command.operation == SCAN) {
            if (server || command.usb) {
                scan_networks();
            } else {
                atomic_store(&scan_pending, false);
            }
        } else if (command.operation == SAVE_WIFI) {
            if (!server && !command.usb) {
                atomic_store(&save_pending, false);
                continue;
            }
            atomic_store(&state, JOINING);
            wifi_profile_t *candidate = &command.wifi;
            unsigned index = 0;
            while (index < saved.count && strcmp(saved.profiles[index].ssid, candidate->ssid) != 0) {
                ++index;
            }
            if (index == MAX_PROFILES ||
                (!command.open && !candidate->password[0] && index == saved.count)) {
                atomic_store(&state, index == MAX_PROFILES ? PROFILES_FULL : PASSWORD_NEEDED);
                atomic_store(&save_pending, false);
                continue;
            }
            if (!command.open && !candidate->password[0]) {
                memcpy(candidate->password, saved.profiles[index].password, sizeof(candidate->password));
            }

            wifi_ap_record_t associated;
            bool connected = begin_join(candidate) == ESP_OK &&
                (xEventGroupWaitBits(wifi_events, BIT0 | BIT1, pdTRUE, pdFALSE, pdMS_TO_TICKS(15000)) & BIT0) &&
                esp_wifi_sta_get_ap_info(&associated) == ESP_OK &&
                strcmp((const char *)associated.ssid, candidate->ssid) == 0;
            wifi_profiles_t updated = saved;
            if (index == updated.count) {
                ++updated.count;
            }
            memmove(updated.profiles + 1, updated.profiles, index * sizeof(*candidate));
            updated.profiles[0] = *candidate;
            if (connected && nvs_set_blob(store, "wifi_profiles", &updated, sizeof(updated)) == ESP_OK &&
                nvs_commit(store) == ESP_OK) {
                saved = updated;
                atomic_store(&state, SAVED);
                ESP_LOGI("setup", "Station connected and Wi-Fi saved");
            } else {
                esp_wifi_disconnect();
                if (saved.count) {
                    begin_join(&saved.profiles[0]);
                }
                atomic_store(&state, FAILED);
            }
            memset(&command.wifi, 0, sizeof(command.wifi));
            atomic_store(&save_pending, false);
        }
    }
}

void setup_dismiss(void)
{
    if (!panel) {
        return;
    }
    setup_command_t command = {.operation = CLOSE};
    if (xQueueSend(commands, &command, 0) != pdPASS) {
        ESP_LOGW("setup", "Close request could not be queued");
    }
    lv_timer_delete(panel_timer);
    lv_screen_load(pet_screen);
    lv_obj_delete_async(panel);
    panel = NULL;
}

static void close_panel(lv_event_t *event)
{
    (void)event;
    setup_dismiss();
}

static void refresh_panel(lv_timer_t *timer)
{
    (void)timer;
    int current = atomic_load(&state);
    lv_label_set_text_static(status_label, state_text(current));
    int step = atomic_load(&phone_joined) ? 2 : 1;
    if (shown_qr_step == step) {
        return;
    }
    char value[80];
    if (step == 2) {
        snprintf(value, sizeof(value), "%s", SETUP_URL);
        lv_label_set_text_static(qr_instruction, "2. Open setup in Safari");
        lv_label_set_text_static(qr_details, SETUP_URL);
    } else {
        snprintf(value, sizeof(value), "WIFI:T:WPA;S:%s;P:%s;;", SETUP_SSID, ap_password);
        lv_label_set_text_static(qr_instruction, "1. Join Beetle Setup");
        lv_label_set_text_fmt(qr_details, "%s  /  %s", SETUP_SSID, ap_password);
    }
    lv_qrcode_update(qr_code, value, strlen(value));
    shown_qr_step = step;
}

static void open_calibration(lv_event_t *event)
{
    (void)event;
    touch_calibration_open(panel);
}

static void open_panel(lv_event_t *event)
{
    (void)event;
    int current = atomic_load(&state);
    if (panel != NULL || current == UNAVAILABLE || current == STARTING) {
        return;
    }
    setup_command_t command = {.operation = OPEN};
    if (xQueueSend(commands, &command, 0) != pdPASS) {
        return;
    }
    pet_screen = lv_screen_active();
    panel = lv_obj_create(NULL);
    lv_obj_remove_style_all(panel);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x400c18), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(panel, lv_color_white(), 0);
    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text_static(title, "iPhone setup");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 38);
    status_label = lv_label_create(panel);
    lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 66);
    qr_code = lv_qrcode_create(panel);
    lv_qrcode_set_size(qr_code, 166);
    lv_qrcode_set_quiet_zone(qr_code, true);
    lv_obj_set_style_border_width(qr_code, 8, 0);
    lv_obj_set_style_border_color(qr_code, lv_color_white(), 0);
    lv_obj_align(qr_code, LV_ALIGN_TOP_MID, 0, 106);
    qr_instruction = lv_label_create(panel);
    lv_obj_align(qr_instruction, LV_ALIGN_TOP_MID, 0, 292);
    qr_details = lv_label_create(panel);
    lv_obj_align(qr_details, LV_ALIGN_TOP_MID, 0, 320);
    shown_qr_step = 0;
    refresh_panel(NULL);

    lv_obj_t *calibrate = lv_button_create(panel);
    lv_obj_align(calibrate, LV_ALIGN_BOTTOM_LEFT, 30, -30);
    lv_obj_t *calibrate_label = lv_label_create(calibrate);
    lv_label_set_text_static(calibrate_label, "Calibrate touch");
    lv_obj_center(calibrate_label);
    lv_obj_add_event_cb(calibrate, open_calibration, LV_EVENT_CLICKED, NULL);
    lv_obj_t *done = lv_button_create(panel);
    lv_obj_align(done, LV_ALIGN_BOTTOM_RIGHT, -30, -30);
    lv_obj_t *label = lv_label_create(done);
    lv_label_set_text_static(label, "Done");
    lv_obj_center(label);
    lv_obj_add_event_cb(done, close_panel, LV_EVENT_CLICKED, NULL);
    panel_timer = lv_timer_create(refresh_panel, 300, NULL);
    lv_screen_load(panel);
}

bool setup_is_open(void)
{
    return panel != NULL;
}

void setup_init(lv_obj_t *trigger)
{
    commands = xQueueCreate(3, sizeof(setup_command_t));
    wifi_events = xEventGroupCreate();
    scan_mutex = xSemaphoreCreateMutex();
    atomic_store(&state, STARTING);
    if (commands && wifi_events && scan_mutex && xTaskCreate(setup_worker, "setup", 6144, NULL, 4, NULL) == pdPASS) {
        start_usb_setup();
        lv_obj_add_flag(trigger, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(trigger, open_panel, LV_EVENT_CLICKED, NULL);
    }
}
