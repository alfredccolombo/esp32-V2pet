#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "setup.h"

#define SETUP_SSID "Beetle Setup"
#define SETUP_URL "http://192.168.4.1/"

enum { OPEN, CLOSE, SAVE };
enum { OFF, STARTING, READY, JOINING, SAVED, FAILED, UNAVAILABLE };
typedef struct {
    char ssid[33];
    char password[65];
    char api_key[256];
} settings_t;
typedef struct {
    int operation;
    settings_t settings;
} setup_command_t;

static QueueHandle_t commands;
static EventGroupHandle_t wifi_events;
static atomic_int state;
static atomic_bool save_pending;
static char ap_password[13];
static lv_obj_t *panel;
static lv_obj_t *status_label;
static lv_timer_t *panel_timer;

static const char *state_text(int value)
{
    static const char *const messages[] = {
        "Setup closed", "Starting setup...", "Ready for iPhone", "Testing Wi-Fi...",
        "Connected and saved", "Could not save. Check Wi-Fi and retry.", "Setup unavailable",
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

static esp_err_t home(httpd_req_t *request)
{
    if (!from_setup_network(request)) {
        return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Join the setup network first");
    }
    static const char page[] =
        "<!doctype html><html lang=en><meta name=viewport content='width=device-width,initial-scale=1'>"
        "<title>Beetle Wi-Fi setup</title><style>"
        "body{background:#400c18;color:#fff;font:17px system-ui;margin:32px auto;padding:0 20px;max-width:420px}"
        "label{display:block;margin:16px 0}input,button{box-sizing:border-box;width:100%;padding:12px;margin-top:5px;"
        "border-radius:10px;border:0;font:inherit}button{background:#9cddff;color:#132838;font-weight:700}"
        "</style><h1>Beetle setup</h1><form id=f>"
        "<label>Wi-Fi network name<input name=ssid required maxlength=32 autocapitalize=none></label>"
        "<label>Wi-Fi password<input name=password type=password maxlength=63></label>"
        "<label>OpenAI API key (optional)<input name=api_key type=password maxlength=255 autocomplete=off></label>"
        "<p>Use a 2.4 GHz network. A blank API key field keeps the saved key.</p>"
        "<button>Connect and save</button></form><p id=s role=status></p>"
        "<script>const f=document.querySelector('#f'),s=document.querySelector('#s');"
        "async function poll(){try{s.textContent=await(await fetch('/status',{cache:'no-store'})).text()}catch{}}"
        "setInterval(poll,1000);poll();f.onsubmit=async e=>{e.preventDefault();try{"
        "const r=await fetch('/save',{method:'POST',headers:{'Content-Type':'application/json'},"
        "body:JSON.stringify(Object.fromEntries(new FormData(f)))});s.textContent=await r.text();"
        "if(r.ok){f.password.value='';f.api_key.value=''}}catch{s.textContent='Connection lost. Rejoin Beetle Setup.'}}"
        "</script></html>";
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, page);
}

static esp_err_t report_status(httpd_req_t *request)
{
    if (!from_setup_network(request)) {
        return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Join the setup network first");
    }
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, state_text(atomic_load(&state)));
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

static esp_err_t save(httpd_req_t *request)
{
    char content_type[32];
    if (!from_setup_network(request) ||
        httpd_req_get_hdr_value_str(request, "Content-Type", content_type, sizeof(content_type)) != ESP_OK ||
        strcmp(content_type, "application/json") != 0) {
        return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Use the Beetle setup form");
    }
    if (request->content_len < 2 || request->content_len > 1024) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid setup form");
    }
    char body[1025];
    size_t used = 0;
    while (used < request->content_len) {
        int received = httpd_req_recv(request, body + used, request->content_len - used);
        if (received <= 0) {
            return ESP_FAIL;
        }
        used += received;
    }
    body[used] = '\0';
    cJSON *json = cJSON_ParseWithLengthOpts(body, used + 1, NULL, true);
    setup_command_t command = {.operation = SAVE};
    settings_t *settings = &command.settings;
    bool valid = copy_field(json, "ssid", settings->ssid, sizeof(settings->ssid)) &&
                 copy_field(json, "password", settings->password, 64) &&
                 copy_field(json, "api_key", settings->api_key, sizeof(settings->api_key)) &&
                 settings->ssid[0] && (!settings->password[0] || strlen(settings->password) >= 8);
    cJSON_Delete(json);
    if (!valid) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Check network name and password length");
    }
    if (atomic_exchange(&save_pending, true)) {
        httpd_resp_set_status(request, "503 Service Unavailable");
        return httpd_resp_sendstr(request, "Already testing Wi-Fi");
    }
    if (xQueueSend(commands, &command, 0) != pdPASS) {
        atomic_store(&save_pending, false);
        httpd_resp_set_status(request, "503 Service Unavailable");
        return httpd_resp_sendstr(request, "Setup busy");
    }
    return httpd_resp_sendstr(request, "Testing Wi-Fi...");
}

static void got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    (void)data;
    xEventGroupSetBits(wifi_events, BIT0);
}

static esp_err_t begin_join(const settings_t *settings)
{
    wifi_config_t station = {0};
    memcpy(station.sta.ssid, settings->ssid, strlen(settings->ssid));
    memcpy(station.sta.password, settings->password, strlen(settings->password));
    station.sta.threshold.authmode = settings->password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    esp_wifi_disconnect();
    xEventGroupClearBits(wifi_events, BIT0);
    esp_err_t result = esp_wifi_set_config(WIFI_IF_STA, &station);
    return result == ESP_OK ? esp_wifi_connect() : result;
}

static httpd_handle_t start_setup(void)
{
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
            {.uri = "/save", .method = HTTP_POST, .handler = save},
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
    if ((result = nvs_flash_init()) != ESP_OK ||
        (result = esp_netif_init()) != ESP_OK ||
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
    settings_t saved = {0};
    size_t saved_size = sizeof(saved);
    if (nvs_get_blob(store, "settings", &saved, &saved_size) != ESP_OK || saved_size != sizeof(saved)) {
        memset(&saved, 0, sizeof(saved));
    }
    saved.ssid[sizeof(saved.ssid) - 1] = '\0';
    saved.password[sizeof(saved.password) - 1] = '\0';
    saved.api_key[sizeof(saved.api_key) - 1] = '\0';
    snprintf(ap_password, sizeof(ap_password), "%08lx%04lx",
             (unsigned long)esp_random(), (unsigned long)(esp_random() & 0xffff));
    atomic_store(&state, OFF);
    if (saved.ssid[0]) {
        begin_join(&saved);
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
            if (saved.ssid[0] && xTaskGetTickCount() - last_retry >= pdMS_TO_TICKS(10000)) {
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
        } else if (command.operation == CLOSE && server) {
            httpd_stop(server);
            server = NULL;
            esp_wifi_set_mode(WIFI_MODE_STA);
            atomic_store(&state, OFF);
        } else if (command.operation == SAVE) {
            if (!server) {
                atomic_store(&save_pending, false);
                continue;
            }
            atomic_store(&state, JOINING);
            settings_t *candidate = &command.settings;
            if (!candidate->api_key[0]) {
                memcpy(candidate->api_key, saved.api_key, sizeof(candidate->api_key));
            }
            wifi_ap_record_t associated;
            bool connected = begin_join(candidate) == ESP_OK &&
                (xEventGroupWaitBits(wifi_events, BIT0, pdTRUE, pdTRUE, pdMS_TO_TICKS(20000)) & BIT0) &&
                esp_wifi_sta_get_ap_info(&associated) == ESP_OK &&
                strcmp((const char *)associated.ssid, candidate->ssid) == 0;
            if (connected && nvs_set_blob(store, "settings", candidate, sizeof(*candidate)) == ESP_OK &&
                nvs_commit(store) == ESP_OK) {
                saved = *candidate;
                atomic_store(&state, SAVED);
                ESP_LOGI("setup", "Station connected and settings saved");
            } else {
                esp_wifi_disconnect();
                if (saved.ssid[0]) {
                    begin_join(&saved);
                }
                atomic_store(&state, FAILED);
            }
            memset(&command.settings, 0, sizeof(command.settings));
            atomic_store(&save_pending, false);
        }
    }
}

static void close_panel(lv_event_t *event)
{
    (void)event;
    setup_command_t command = {.operation = CLOSE};
    if (xQueueSend(commands, &command, 0) != pdPASS) {
        return;
    }
    lv_timer_delete(panel_timer);
    lv_obj_delete(panel);
    panel = NULL;
}

static void refresh_panel(lv_timer_t *timer)
{
    (void)timer;
    int current = atomic_load(&state);
    lv_label_set_text_static(status_label, state_text(current));
}

static void add_qr(lv_obj_t *parent, int x, const char *caption, const char *value)
{
    lv_obj_t *code = lv_qrcode_create(parent);
    lv_qrcode_set_size(code, 116);
    lv_obj_set_style_border_width(code, 5, 0);
    lv_obj_set_style_border_color(code, lv_color_white(), 0);
    lv_qrcode_update(code, value, strlen(value));
    lv_obj_set_pos(code, x, 120);
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text_static(label, caption);
    lv_obj_set_pos(label, x, 252);
}

static void open_panel(lv_event_t *event)
{
    int current = atomic_load(&state);
    if (panel != NULL || current == UNAVAILABLE || current == STARTING) {
        return;
    }
    setup_command_t command = {.operation = OPEN};
    if (xQueueSend(commands, &command, 0) != pdPASS) {
        return;
    }
    panel = lv_obj_create(lv_obj_get_parent(lv_event_get_target_obj(event)));
    lv_obj_remove_style_all(panel);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(panel, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x400c18), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(panel, lv_color_white(), 0);
    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text_static(title, "iPhone setup");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 38);
    status_label = lv_label_create(panel);
    lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 66);
    refresh_panel(NULL);

    char wifi_qr[80];
    snprintf(wifi_qr, sizeof(wifi_qr), "WIFI:T:WPA;S:%s;P:%s;;", SETUP_SSID, ap_password);
    add_qr(panel, 42, "1. Join Wi-Fi", wifi_qr);
    add_qr(panel, 204, "2. Open setup", SETUP_URL);

    lv_obj_t *details = lv_label_create(panel);
    lv_label_set_text_fmt(details, "%s  /  %s\n%s", SETUP_SSID, ap_password, SETUP_URL);
    lv_obj_set_style_text_align(details, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(details, LV_ALIGN_TOP_MID, 0, 288);
    lv_obj_t *done = lv_button_create(panel);
    lv_obj_align(done, LV_ALIGN_BOTTOM_MID, 0, -30);
    lv_obj_t *label = lv_label_create(done);
    lv_label_set_text_static(label, "Done");
    lv_obj_center(label);
    lv_obj_add_event_cb(done, close_panel, LV_EVENT_CLICKED, NULL);
    panel_timer = lv_timer_create(refresh_panel, 300, NULL);
}

bool setup_is_open(void)
{
    return panel != NULL;
}

void setup_init(lv_obj_t *trigger)
{
    commands = xQueueCreate(3, sizeof(setup_command_t));
    wifi_events = xEventGroupCreate();
    atomic_store(&state, STARTING);
    if (commands && wifi_events && xTaskCreate(setup_worker, "setup", 6144, NULL, 4, NULL) == pdPASS) {
        lv_obj_add_flag(trigger, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(trigger, open_panel, LV_EVENT_CLICKED, NULL);
    }
}
