#include <stdatomic.h>

#include "battery.h"
#include "bsp/esp-bsp.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

enum {
    PMIC_ADDRESS = 0x34,
    PMIC_STATUS = 0x00,
    PMIC_BATTERY_PERCENT = 0xa4,
    PMIC_KEY_ENABLE = 0x41,
    PMIC_KEY_STATUS = 0x49,
    KEY_SHORT = 1 << 3,
    KEY_LONG = 1 << 2,
    KEY_MASK = KEY_SHORT | KEY_LONG,
    STATUS_BATTERY_PRESENT = 1 << 3,
    STATUS_USB_PRESENT = 1 << 5,
    BATTERY_UNKNOWN = -1,
    BATTERY_USB_ONLY = -2,
    FILL_WIDTH = 32,
};

static atomic_int battery_reading = BATTERY_UNKNOWN;
static atomic_uint key_events;
static lv_obj_t *fill;
static lv_obj_t *percentage;

static esp_err_t read_register(i2c_master_dev_handle_t device, uint8_t reg, uint8_t *value)
{
    return i2c_master_transmit_receive(device, &reg, 1, value, 1, 25);
}

static esp_err_t write_register(i2c_master_dev_handle_t device, uint8_t reg, uint8_t value)
{
    const uint8_t bytes[] = {reg, value};
    return i2c_master_transmit(device, bytes, sizeof(bytes), 25);
}

static bool poll_power_button(i2c_master_dev_handle_t device, bool armed)
{
    uint8_t status;
    if (read_register(device, PMIC_KEY_STATUS, &status) != ESP_OK) {
        return false;
    }
    unsigned keys = status & KEY_MASK;
    // Acknowledge only the key bits. Other PMIC events belong to their own handlers.
    if (keys && write_register(device, PMIC_KEY_STATUS, keys) != ESP_OK) {
        return false;
    }
    if (armed) {
        atomic_fetch_or(&key_events, keys);
        return true;
    }
    uint8_t enabled;
    return read_register(device, PMIC_KEY_ENABLE, &enabled) == ESP_OK &&
           ((enabled & KEY_MASK) == KEY_MASK ||
            write_register(device, PMIC_KEY_ENABLE, enabled | KEY_MASK) == ESP_OK);
}

power_button_event_t battery_take_power_button(void)
{
    unsigned keys = atomic_exchange(&key_events, 0);
    if (keys & KEY_LONG) {
        return POWER_BUTTON_LONG;
    }
    return keys & KEY_SHORT ? POWER_BUTTON_SHORT : POWER_BUTTON_NONE;
}

static void sample_battery(void *arg)
{
    (void)arg;
    const i2c_device_config_t config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = PMIC_ADDRESS,
        .scl_speed_hz = 100000,
    };
    i2c_master_dev_handle_t device;
    if (i2c_master_bus_add_device(bsp_i2c_get_handle(), &config, &device) != ESP_OK) {
        ESP_LOGW("battery", "Could not add AXP2101");
        vTaskDelete(NULL);
        return;
    }

    int previous = BATTERY_UNKNOWN;
    bool key_armed = false;
    TickType_t checked_battery = xTaskGetTickCount() - pdMS_TO_TICKS(5000);
    for (;;) {
        key_armed = poll_power_button(device, key_armed);
        TickType_t now = xTaskGetTickCount();
        if (now - checked_battery < pdMS_TO_TICKS(5000)) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        checked_battery = now;
        int reading = BATTERY_UNKNOWN;
        uint8_t status;
        uint8_t charge;
        if (read_register(device, PMIC_STATUS, &status) == ESP_OK) {
            if (status & STATUS_BATTERY_PRESENT) {
                if (read_register(device, PMIC_BATTERY_PERCENT, &charge) == ESP_OK && charge <= 100) {
                    reading = charge;
                }
            } else if (status & STATUS_USB_PRESENT) {
                reading = BATTERY_USB_ONLY;
            }
        }
        if (reading != previous) {
            atomic_store(&battery_reading, reading);
            if (reading >= 0) {
                ESP_LOGI("battery", "Battery %d%%", reading);
            } else {
                ESP_LOGI("battery", "%s", reading == BATTERY_USB_ONLY ? "USB power, no battery" : "Battery unavailable");
            }
            previous = reading;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

static lv_obj_t *shape(lv_obj_t *parent, int x, int y, int width, int height)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, width, height);
    return obj;
}

static void refresh_battery(lv_timer_t *timer)
{
    (void)timer;
    static int shown = BATTERY_UNKNOWN - 2;
    int reading = atomic_load(&battery_reading);
    if (shown == reading) {
        return;
    }
    shown = reading;
    lv_obj_set_width(fill, reading > 0 ? (reading * FILL_WIDTH + 99) / 100 : 0);
    if (reading >= 0) {
        lv_label_set_text_fmt(percentage, "%d%%", reading);
    } else {
        lv_label_set_text_static(percentage, reading == BATTERY_USB_ONLY ? "USB" : "--%");
    }
}

lv_obj_t *battery_create(lv_obj_t *screen)
{
    lv_color_t blue = lv_color_hex(0x9cddff);
    lv_obj_t *indicator = shape(screen, 22, 24, 100, 24);

    lv_obj_t *outline = shape(indicator, 0, 3, 40, 18);
    lv_obj_set_style_radius(outline, 5, 0);
    lv_obj_set_style_border_width(outline, 2, 0);
    lv_obj_set_style_border_color(outline, blue, 0);

    lv_obj_t *terminal = shape(indicator, 41, 8, 3, 8);
    lv_obj_set_style_radius(terminal, 2, 0);
    lv_obj_set_style_bg_color(terminal, blue, 0);
    lv_obj_set_style_bg_opa(terminal, LV_OPA_COVER, 0);

    fill = shape(indicator, 4, 7, 0, 10);
    lv_obj_set_style_radius(fill, 2, 0);
    lv_obj_set_style_bg_color(fill, blue, 0);
    lv_obj_set_style_bg_opa(fill, LV_OPA_COVER, 0);

    percentage = lv_label_create(indicator);
    lv_obj_set_style_text_color(percentage, blue, 0);
    lv_obj_align(percentage, LV_ALIGN_LEFT_MID, 50, 0);
    refresh_battery(NULL);
    lv_timer_create(refresh_battery, 500, NULL);
    if (xTaskCreate(sample_battery, "battery", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGW("battery", "Could not start battery sampling");
    }
    return indicator;
}
