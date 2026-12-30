#pragma once

#include <stdint.h>

#ifndef AC_POWER_HOLD_GPIO
#define AC_POWER_HOLD_GPIO -1
#endif

#ifndef AC_POWER_HOLD_ACTIVE_HIGH
#define AC_POWER_HOLD_ACTIVE_HIGH 1
#endif

#ifndef AC_POWER_WAKE_GPIO
#define AC_POWER_WAKE_GPIO -1
#endif

#ifndef AC_POWER_WAKE_ACTIVE_LOW
#define AC_POWER_WAKE_ACTIVE_LOW 1
#endif

#ifndef AC_BATTERY_ADC_GPIO
#define AC_BATTERY_ADC_GPIO -1
#endif

#ifndef AC_BATTERY_CHARGE_GPIO
#define AC_BATTERY_CHARGE_GPIO -1
#endif

// Single-cell Li-ion voltage estimates at 0%, 10%, ..., 100%.
#ifndef AC_BATTERY_CURVE_MV
#define AC_BATTERY_CURVE_MV 3300, 3690, 3730, 3770, 3800, 3840, 3870, 3950, 4020, 4110, 4200
#endif

namespace aircannect {

struct BoardBatteryStatus {
    uint16_t millivolts = 0;  // Zero means no reading. 0% is a valid reading.
    int8_t percent = -1;  // A charger can drive the terminal to full voltage early.
    bool charging = false;  // Active charger indication, independent of USB.
};

void board_power_begin();
bool board_power_off_supported();
bool board_power_off();

#if AC_BATTERY_ADC_GPIO >= 0
void board_power_poll(uint32_t now_ms);
BoardBatteryStatus board_battery_status();
#else
inline void board_power_poll(uint32_t) {}
inline BoardBatteryStatus board_battery_status() { return {}; }
#endif

}  // namespace aircannect
