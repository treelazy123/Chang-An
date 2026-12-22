#pragma once
#include <stdbool.h>

bool apollo_power_init(void);
bool apollo_power_read(float *vbus_v, float *shunt_mv, float *current_ma, float *power_mw);
