#pragma once

#include "lvgl.h"

void touch_calibration_init(lv_indev_t *input);
void touch_calibration_open(lv_obj_t *parent);
void touch_calibration_load(void);
