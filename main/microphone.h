#pragma once

#include <stdbool.h>

bool microphone_init(void);
void microphone_set_enabled(bool enabled);
int microphone_level(void);
