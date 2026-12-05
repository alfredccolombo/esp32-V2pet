#include <stdlib.h>
#include <stdint.h>

#include "nvs.h"
#include "touch_calibration.h"

enum { TARGET_COUNT = 3, MAX_OFFSET = 32, MAX_SPREAD = 20 };

static lv_indev_read_cb_t original_read;
static lv_point_t raw_touch;
static int16_t offset[2];
static lv_obj_t *overlay;
static lv_obj_t *target;
static lv_obj_t *instructions;
static lv_point_t targets[TARGET_COUNT];
static lv_point_t measured[TARGET_COUNT];
static unsigned step;

static void read_touch(lv_indev_t *input, lv_indev_data_t *data)
{
    original_read(input, data);
    if (data->state == LV_INDEV_STATE_PRESSED) {
        raw_touch = data->point;
        if (!overlay) {
            lv_display_t *display = lv_indev_get_display(input);
            data->point.x = LV_CLAMP(0, data->point.x + offset[0], lv_display_get_horizontal_resolution(display) - 1);
            data->point.y = LV_CLAMP(0, data->point.y + offset[1], lv_display_get_vertical_resolution(display) - 1);
        }
    }
}

static void position_target(void)
{
    lv_obj_set_pos(target, targets[step].x - 14, targets[step].y - 14);
}

static void delete_overlay(lv_event_t *event)
{
    (void)event;
    overlay = NULL;
}

static void done(lv_event_t *event)
{
    (void)event;
    lv_obj_delete_async(overlay);
}

static void sample_target(lv_event_t *event)
{
    (void)event;
    if (step >= TARGET_COUNT) {
        return;
    }
    measured[step].x = targets[step].x - raw_touch.x;
    measured[step].y = targets[step].y - raw_touch.y;
    if (++step < TARGET_COUNT) {
        position_target();
        return;
    }

    int x = (measured[0].x + measured[1].x + measured[2].x) / TARGET_COUNT;
    int y = (measured[0].y + measured[1].y + measured[2].y) / TARGET_COUNT;
    bool valid = abs(x) <= MAX_OFFSET && abs(y) <= MAX_OFFSET;
    for (unsigned i = 0; i < TARGET_COUNT; ++i) {
        valid = valid && abs(measured[i].x - x) <= MAX_SPREAD && abs(measured[i].y - y) <= MAX_SPREAD;
    }
    if (!valid) {
        lv_label_set_text_static(instructions, "Offsets vary. Tap the targets again.");
        step = 0;
        position_target();
        return;
    }

    int16_t candidate[] = {x, y};
    nvs_handle_t store;
    if (nvs_open("beetle_touch", NVS_READWRITE, &store) == ESP_OK) {
        esp_err_t result = nvs_set_blob(store, "offset", candidate, sizeof(candidate));
        if (result == ESP_OK) {
            result = nvs_commit(store);
        }
        nvs_close(store);
        if (result == ESP_OK) {
            offset[0] = x;
            offset[1] = y;
            lv_obj_delete_async(overlay);
            return;
        }
    }
    lv_label_set_text_static(instructions, "Could not save. Tap the targets again.");
    step = 0;
    position_target();
}

void touch_calibration_open(lv_obj_t *parent)
{
    if (!original_read || overlay) {
        return;
    }
    overlay = lv_obj_create(parent);
    lv_obj_remove_style_all(overlay);
    lv_obj_set_size(overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(overlay, lv_color_hex(0x400c18), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(overlay, lv_color_white(), 0);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(overlay, sample_target, LV_EVENT_SHORT_CLICKED, NULL);
    lv_obj_add_event_cb(overlay, delete_overlay, LV_EVENT_DELETE, NULL);
    lv_display_t *display = lv_obj_get_display(overlay);
    int width = lv_display_get_horizontal_resolution(display);
    int height = lv_display_get_vertical_resolution(display);
    targets[0] = (lv_point_t){62, 110};
    targets[1] = (lv_point_t){width - 62, height / 2};
    targets[2] = (lv_point_t){width / 2, height - 112};
    instructions = lv_label_create(overlay);
    lv_label_set_text_static(instructions, "Tap the center of each target");
    lv_obj_align(instructions, LV_ALIGN_TOP_MID, 0, 40);
    target = lv_obj_create(overlay);
    lv_obj_remove_style_all(target);
    lv_obj_remove_flag(target, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(target, 28, 28);
    lv_obj_set_style_radius(target, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(target, lv_color_hex(0x9cddff), 0);
    lv_obj_set_style_bg_opa(target, LV_OPA_COVER, 0);
    step = 0;
    position_target();
    lv_obj_t *cancel = lv_button_create(overlay);
    lv_obj_align(cancel, LV_ALIGN_BOTTOM_MID, 0, -32);
    lv_obj_t *label = lv_label_create(cancel);
    lv_label_set_text_static(label, "Cancel");
    lv_obj_center(label);
    lv_obj_add_event_cb(cancel, done, LV_EVENT_CLICKED, NULL);
}

void touch_calibration_init(lv_indev_t *input)
{
    if (!input) {
        return;
    }
    original_read = lv_indev_get_read_cb(input);
    if (original_read) {
        lv_indev_set_read_cb(input, read_touch);
    }
}

void touch_calibration_load(void)
{
    nvs_handle_t store;
    int16_t saved[2];
    size_t size = sizeof(saved);
    if (nvs_open("beetle_touch", NVS_READONLY, &store) == ESP_OK) {
        if (nvs_get_blob(store, "offset", saved, &size) == ESP_OK && size == sizeof(saved) &&
            abs(saved[0]) <= MAX_OFFSET && abs(saved[1]) <= MAX_OFFSET) {
            offset[0] = saved[0];
            offset[1] = saved[1];
        }
        nvs_close(store);
    }
}
