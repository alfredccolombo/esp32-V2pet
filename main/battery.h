#pragma once

#include "lvgl.h"

typedef enum {
    POWER_BUTTON_NONE,
    POWER_BUTTON_SHORT,
    POWER_BUTTON_LONG,
} power_button_event_t;

lv_obj_t *battery_create(lv_obj_t *screen);
power_button_event_t battery_take_power_button(void);
