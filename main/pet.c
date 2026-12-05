#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#include "bsp/esp-bsp.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "lvgl.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include "miniz.h"
#include "nvs_flash.h"

#include "battery.h"
#include "beetle_frames.h"
#include "microphone.h"
#include "setup.h"
#include "touch_calibration.h"

enum {
    FRAME_BYTES = FRAME_WIDTH * FRAME_HEIGHT * 2,
    SLEEP_MS = 60000,
    DISPLAY_SCALE = 288, // Native 192 x 208 frames displayed at 216 x 234.
    LOOK_DEADZONE = 24,
    BUTTON_POLL_MS = 20,
    BOOT_DEBOUNCE_MS = 40,
};

extern const uint8_t sprite_start[] asm("_binary_beetle_rgb565_start");
extern const uint8_t sprite_end[] asm("_binary_beetle_rgb565_end");

static const animation_id_t tap_animations[] = {
    JUMP, WAVE, RUN_RIGHT, RUN_LEFT, WAITING, RUNNING, REVIEW, FAILED,
};
static lv_image_dsc_t frame_buffers[2];
static tinfl_decompressor *frame_decoder;
static unsigned current_buffer;
static unsigned displayed_frame = TOTAL_FRAMES;
static lv_obj_t *pet_image;
static lv_obj_t *battery_indicator;
static lv_obj_t *settings_button;
static lv_timer_t *animation_timer;
static uint32_t last_touch;
static unsigned frame;
static animation_id_t animation = IDLE;
static unsigned next_animation;
static bool looking;
static bool mic_enabled;
static bool listening;
static lv_obj_t *mic_button;
static lv_obj_t *mute_slash;
static lv_obj_t *mic_meter;
static lv_timer_t *mic_timer;
static void play(animation_id_t selected);

static void refresh_microphone(lv_timer_t *timer)
{
    (void)timer;
    int level = microphone_level();
    bool capture_active = mic_enabled && level >= 0;
    if (capture_active) {
        lv_obj_add_flag(mute_slash, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(mic_meter, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(mute_slash, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(mic_meter, LV_OBJ_FLAG_HIDDEN);
    }
    if (listening != capture_active) {
        listening = capture_active;
        if (!looking) {
            play(IDLE);
        }
    }
    lv_obj_set_style_bg_color(mic_button, lv_color_hex(level == -3 ? 0xffcd8a : 0x9cddff), 0);
    lv_bar_set_value(mic_meter, level > 0 ? level : 0, LV_ANIM_OFF);
}

static void toggle_microphone(lv_event_t *event)
{
    (void)event;
    last_touch = lv_tick_get();
    mic_enabled = !mic_enabled || microphone_level() == -3;
    ESP_LOGI("beetle", "Microphone %s requested", mic_enabled ? "on" : "off");
    microphone_set_enabled(mic_enabled);
    refresh_microphone(mic_timer);
}

static void draw_frame(unsigned index)
{
    if (index == displayed_frame) {
        return;
    }
    unsigned next = current_buffer ^ 1U;
    lv_image_dsc_t *image = &frame_buffers[next];
    uint32_t offset = frame_offsets[index];
    size_t length = frame_offsets[index + 1] - offset;
    size_t decoded = FRAME_BYTES;
    uint8_t *pixels = (uint8_t *)image->data;
    tinfl_init(frame_decoder);
    tinfl_status status = tinfl_decompress(frame_decoder, sprite_start + offset, &length,
                                           pixels, pixels, &decoded,
                                           TINFL_FLAG_PARSE_ZLIB_HEADER |
                                           TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    if (status != TINFL_STATUS_DONE || decoded != FRAME_BYTES) {
        ESP_LOGE("beetle", "Sprite frame %u failed to decode", index);
        return;
    }
    lv_image_cache_drop(image);
    lv_image_set_src(pet_image, image);
    current_buffer = next;
    displayed_frame = index;
}

static void show_frame(void)
{
    static const unsigned head_turn[] = {
        0, LOOK_START + 10, LOOK_START + 11, 0, LOOK_START + 5, LOOK_START + 6,
    };
    bool listening_idle = listening && animation == IDLE;
    draw_frame(listening_idle ? head_turn[frame] : animations[animation].start + frame);
    lv_timer_set_period(animation_timer, listening_idle ? 230 : animations[animation].duration[frame]);
    lv_timer_reset(animation_timer);
}

static void play(animation_id_t selected)
{
    animation = selected;
    frame = 0;
    lv_timer_resume(animation_timer);
    show_frame();
}

static bool screen_asleep(void)
{
    return lv_obj_has_flag(pet_image, LV_OBJ_FLAG_HIDDEN);
}

static void sleep_screen(void)
{
    if (screen_asleep()) {
        return;
    }
    setup_dismiss();
    looking = false;
    lv_obj_add_flag(pet_image, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(battery_indicator, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(settings_button, LV_OBJ_FLAG_HIDDEN);
    lv_timer_pause(animation_timer);
    lv_obj_set_style_bg_color(lv_obj_get_parent(pet_image), lv_color_black(), 0);
    if (mic_button) {
        mic_enabled = false;
        listening = false;
        microphone_set_enabled(false);
        lv_obj_add_flag(mic_button, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(mic_meter, LV_OBJ_FLAG_HIDDEN);
        lv_timer_pause(mic_timer);
    }
    ESP_LOGI("beetle", "Screen asleep");
}

static void wake_screen(void)
{
    last_touch = lv_tick_get();
    lv_obj_set_style_bg_color(lv_obj_get_parent(pet_image), lv_color_hex(PET_BACKGROUND_RGB), 0);
    lv_obj_remove_flag(pet_image, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(battery_indicator, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(settings_button, LV_OBJ_FLAG_HIDDEN);
    if (mic_button) {
        lv_obj_remove_flag(mic_button, LV_OBJ_FLAG_HIDDEN);
        lv_timer_resume(mic_timer);
        refresh_microphone(mic_timer);
    }
    play(IDLE);
    ESP_LOGI("beetle", "Screen awake");
}

static bool boot_button_released(void)
{
    static bool raw_down;
    static bool stable_down = true;
    static bool armed;
    static uint32_t changed_at;

    bool down = gpio_get_level(GPIO_NUM_0) == 0;
    uint32_t now = lv_tick_get();
    if (down != raw_down) {
        raw_down = down;
        changed_at = now;
    }
    if (down == stable_down || now - changed_at < BOOT_DEBOUNCE_MS) {
        return false;
    }
    stable_down = down;
    if (down) {
        return false;
    }
    bool released = armed;
    armed = true;
    return released;
}

static void poll_side_button(lv_timer_t *timer)
{
    (void)timer;
    bool boot_released = boot_button_released();
    power_button_event_t event = battery_take_power_button();
    if (event == POWER_BUTTON_LONG) {
        ESP_LOGI("beetle", "PWR hold");
        sleep_screen();
    } else if (event == POWER_BUTTON_SHORT || boot_released) {
        ESP_LOGI("beetle", "%s wake requested", event == POWER_BUTTON_SHORT ? "PWR" : "BOOT");
        last_touch = lv_tick_get();
        if (screen_asleep()) {
            wake_screen();
        }
    }
}
static void animate(lv_timer_t *timer)
{
    (void)timer;
    if (setup_is_open()) {
        last_touch = lv_tick_get();
        return;
    }
    if (lv_tick_elaps(last_touch) >= SLEEP_MS) {
        sleep_screen();
        return;
    }
    if (++frame == animations[animation].count) {
        play(IDLE);
        return;
    }
    show_frame();
}

static void look_at_touch(void)
{
    lv_point_t point;
    lv_indev_get_point(lv_indev_active(), &point);
    lv_display_t *display = lv_display_get_default();
    int dx = point.x - lv_display_get_horizontal_resolution(display) / 2;
    int dy = point.y - lv_display_get_vertical_resolution(display) / 2;
    unsigned index = animations[IDLE].start;
    if (dx * dx + dy * dy >= LOOK_DEADZONE * LOOK_DEADZONE) {
        const float turn = 6.28318530718f;
        long direction = lroundf(atan2f(dx, -dy) * LOOK_COUNT / turn);
        index = LOOK_START + (direction + LOOK_COUNT) % LOOK_COUNT;
    }
    draw_frame(index);
}

static void touch(lv_event_t *event)
{
    lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_SHORT_CLICKED) {
        last_touch = lv_tick_get();
        if (screen_asleep() || setup_is_open()) {
            return;
        }
        play(tap_animations[next_animation]);
        next_animation = (next_animation + 1) % (sizeof(tap_animations) / sizeof(tap_animations[0]));
    } else if (code == LV_EVENT_LONG_PRESSED && !lv_obj_has_flag(pet_image, LV_OBJ_FLAG_HIDDEN)) {
        looking = true;
        lv_timer_pause(animation_timer);
        look_at_touch();
    } else if (looking && code == LV_EVENT_PRESSING) {
        look_at_touch();
    } else if (looking && (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST)) {
        looking = false;
        last_touch = lv_tick_get();
        play(IDLE);
    }
}
static lv_obj_t *icon_stroke(lv_obj_t *parent, const lv_point_precise_t *points,
                             unsigned count, unsigned width, lv_color_t color)
{
    lv_obj_t *stroke = lv_line_create(parent);
    lv_line_set_points(stroke, points, count);
    lv_obj_set_style_line_width(stroke, width, 0);
    lv_obj_set_style_line_color(stroke, color, 0);
    lv_obj_set_style_line_rounded(stroke, true, 0);
    lv_obj_remove_flag(stroke, LV_OBJ_FLAG_CLICKABLE);
    return stroke;
}

static void draw_microphone_icon(lv_obj_t *button)
{
    static const lv_point_precise_t capsule[] = {{13, 4}, {13, 14}};
    static const lv_point_precise_t cradle[] = {
        {4, 12}, {4, 16}, {6, 20}, {10, 22}, {16, 22}, {20, 20}, {22, 16}, {22, 12},
    };
    static const lv_point_precise_t stand[] = {{13, 22}, {13, 29}};
    static const lv_point_precise_t base[] = {{8, 29}, {18, 29}};
    static const lv_point_precise_t slash[] = {{0, 1}, {26, 29}};
    const lv_color_t ink = lv_color_hex(0x132838);
    lv_obj_t *icon = lv_obj_create(button);
    lv_obj_remove_style_all(icon);
    lv_obj_remove_flag(icon, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(icon, 27, 30);
    lv_obj_center(icon);

    icon_stroke(icon, capsule, 2, 8, ink);
    icon_stroke(icon, cradle, sizeof(cradle) / sizeof(cradle[0]), 3, ink);
    icon_stroke(icon, stand, 2, 3, ink);
    icon_stroke(icon, base, 2, 3, ink);
    mute_slash = icon_stroke(icon, slash, 2, 4, lv_color_hex(0x842237));
}

void app_main(void)
{
    const char *tag = "beetle";
    if ((uintptr_t)sprite_end - (uintptr_t)sprite_start != frame_offsets[TOTAL_FRAMES]) {
        ESP_LOGE(tag, "Unexpected embedded sprite size");
        return;
    }

    frame_decoder = heap_caps_malloc(sizeof(*frame_decoder), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (frame_decoder == NULL) {
        ESP_LOGE(tag, "Could not allocate sprite decoder");
        return;
    }
    for (unsigned i = 0; i < sizeof(frame_buffers) / sizeof(frame_buffers[0]); ++i) {
        uint8_t *pixels = heap_caps_malloc(FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (pixels == NULL) {
            ESP_LOGE(tag, "Could not allocate sprite buffer");
            return;
        }
        frame_buffers[i] = (lv_image_dsc_t){
            .header = {
                .magic = LV_IMAGE_HEADER_MAGIC,
                .cf = LV_COLOR_FORMAT_RGB565,
                .w = FRAME_WIDTH,
                .h = FRAME_HEIGHT,
                .stride = FRAME_WIDTH * 2,
            },
            .data_size = FRAME_BYTES,
            .data = pixels,
        };
    }

    if (nvs_flash_init() == ESP_OK) {
        touch_calibration_load();
    }
    if (!bsp_display_start()) {
        ESP_LOGE(tag, "Display startup failed");
        return;
    }
    ESP_ERROR_CHECK(bsp_display_brightness_set(35));
    if (!bsp_display_lock(1000)) {
        ESP_LOGE(tag, "Could not lock display");
        return;
    }

    lv_obj_t *screen = lv_screen_active();
    touch_calibration_init(bsp_display_get_input_dev());
    lv_obj_set_style_bg_color(screen, lv_color_hex(PET_BACKGROUND_RGB), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(screen, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(screen, touch, LV_EVENT_SHORT_CLICKED, NULL);
    lv_obj_add_event_cb(screen, touch, LV_EVENT_LONG_PRESSED, NULL);
    lv_obj_add_event_cb(screen, touch, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(screen, touch, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(screen, touch, LV_EVENT_PRESS_LOST, NULL);

    pet_image = lv_image_create(screen);
    lv_obj_remove_flag(pet_image, LV_OBJ_FLAG_CLICKABLE);
    lv_image_set_scale(pet_image, DISPLAY_SCALE);
    last_touch = lv_tick_get();
    animation_timer = lv_timer_create(animate, animations[IDLE].duration[0], NULL);
    show_frame();
    lv_obj_center(pet_image);
    battery_indicator = battery_create(screen);
    settings_button = lv_button_create(screen);
    lv_obj_set_size(settings_button, 126, 52);
    lv_obj_set_ext_click_area(settings_button, 12);
    lv_obj_set_style_bg_color(settings_button, lv_color_hex(0x9cddff), 0);
    lv_obj_set_style_text_color(settings_button, lv_color_hex(0x132838), 0);
    lv_obj_align(settings_button, LV_ALIGN_TOP_RIGHT, -20, 14);
    lv_obj_t *settings_label = lv_label_create(settings_button);
    lv_label_set_text_static(settings_label, "Settings");
    lv_obj_center(settings_label);
    setup_init(settings_button);

    if (microphone_init()) {
        mic_button = lv_button_create(screen);
        lv_obj_remove_style_all(mic_button);
        lv_obj_set_size(mic_button, 64, 64);
        lv_obj_set_ext_click_area(mic_button, 14);
        lv_obj_set_style_radius(mic_button, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(mic_button, lv_color_hex(0x9cddff), 0);
        lv_obj_set_style_bg_color(mic_button, lv_color_hex(0x72bde8), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(mic_button, LV_OPA_COVER, 0);
        lv_obj_align(mic_button, LV_ALIGN_BOTTOM_MID, 0, -30);
        draw_microphone_icon(mic_button);
        lv_obj_add_event_cb(mic_button, toggle_microphone, LV_EVENT_CLICKED, NULL);

        mic_meter = lv_bar_create(screen);
        lv_obj_set_size(mic_meter, 48, 3);
        lv_obj_align(mic_meter, LV_ALIGN_BOTTOM_MID, 0, -19);
        mic_timer = lv_timer_create(refresh_microphone, 125, NULL);
        refresh_microphone(mic_timer);
    }
    const gpio_config_t boot_input = {
        .pin_bit_mask = 1ULL << GPIO_NUM_0,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&boot_input));
    lv_timer_create(poll_side_button, BUTTON_POLL_MS, NULL);

    bsp_display_unlock();
    ESP_LOGI(tag, "Pet UI ready");
}
