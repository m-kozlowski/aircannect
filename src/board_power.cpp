#include "board_power.h"

#include <Arduino.h>
#include <driver/gpio.h>
#include <esp_sleep.h>

#if AC_BATTERY_ADC_GPIO >= 0
#include <algorithm>
#include <array>
#include <iterator>
#include <esp_adc/adc_oneshot.h>
#include <esp_adc/adc_cali_scheme.h>

#include "debug_log.h"
#endif

namespace aircannect {

#if AC_BATTERY_ADC_GPIO >= 0
namespace {

constexpr uint32_t BATTERY_INTERVAL_MS = 60000;
constexpr uint16_t curve_mv[] = {AC_BATTERY_CURVE_MV};
static_assert(std::size(curve_mv) == 11 && AC_BATTERY_ADC_GAIN > 0);
static_assert([] {
    for (size_t i = 1; i < std::size(curve_mv); ++i) {
        if (curve_mv[i] <= curve_mv[i - 1]) return false;
    }
    return true;
}(), "Battery curve must increase with charge");

adc_oneshot_unit_handle_t adc;
adc_channel_t channel;
adc_cali_handle_t calibration;
BoardBatteryStatus battery;

esp_err_t init_battery() {
#if AC_BATTERY_CHARGE_GPIO >= 0
    pinMode(AC_BATTERY_CHARGE_GPIO,
            AC_BATTERY_CHARGE_ACTIVE_LOW ? INPUT_PULLUP : INPUT_PULLDOWN);
#endif

    adc_oneshot_unit_init_cfg_t unit{};
    esp_err_t error = adc_oneshot_io_to_channel(
        AC_BATTERY_ADC_GPIO, &unit.unit_id, &channel);

    if (error != ESP_OK) return error;
    // ADC2 is shared with Wi-Fi on the ESP32-S3.
    if (unit.unit_id != ADC_UNIT_1) return ESP_ERR_NOT_SUPPORTED;

    error = adc_oneshot_new_unit(&unit, &adc);
    if (error != ESP_OK) return error;

    adc_oneshot_chan_cfg_t config{};
    config.atten = AC_BATTERY_ADC_ATTEN;
    config.bitwidth = ADC_BITWIDTH_DEFAULT;
    error = adc_oneshot_config_channel(adc, channel, &config);

    if (error == ESP_OK) {
        adc_cali_curve_fitting_config_t cal{};
        cal.unit_id = unit.unit_id;
        cal.chan = channel;
        cal.atten = config.atten;
        cal.bitwidth = config.bitwidth;
        error = adc_cali_create_scheme_curve_fitting(&cal, &calibration);
    }

    if (error != ESP_OK) adc_oneshot_del_unit(adc);
    return error;
}

int8_t battery_percent(uint16_t mv) {
    if (mv <= curve_mv[0]) return 0;

    for (size_t i = 1; i < std::size(curve_mv); ++i) {
        if (mv > curve_mv[i]) continue;

        const int span = curve_mv[i] - curve_mv[i - 1];
        const int offset = mv - curve_mv[i - 1];
        return (i - 1) * 10 + (offset * 10 + span / 2) / span;
    }
    return 100;
}

}  // namespace

void board_power_poll(uint32_t now_ms) {
    static const bool ready = [] {
        const esp_err_t error = init_battery();
        if (error != ESP_OK) {
            Log::logf(CAT_GENERAL, LOG_WARN,
                      "[POWER] Battery ADC unavailable: %s\n", esp_err_to_name(error));
        }
        return error == ESP_OK;
    }();

    static uint32_t next_ms;
    static uint32_t last_ms = 0u - BATTERY_INTERVAL_MS;
    static bool charging;
    static std::array<int, 9> samples;
    static size_t count;

    if (!ready || static_cast<int32_t>(now_ms - next_ms) < 0) return;

    if (!count) {
#if AC_BATTERY_CHARGE_GPIO >= 0
        const bool active = digitalRead(AC_BATTERY_CHARGE_GPIO) ==
                            (AC_BATTERY_CHARGE_ACTIVE_LOW ? LOW : HIGH);
        if (active == charging && now_ms - last_ms < BATTERY_INTERVAL_MS) {
            next_ms = now_ms + 1000;
            return;
        }
        charging = active;
#endif
        last_ms = now_ms;
    }

    // Spread the median filter across loop iterations without blocking CAN.
    int mv = 0;
    esp_err_t error = adc_oneshot_read(adc, channel, &samples[count]);
    if (error == ESP_OK) {
        if (++count < samples.size()) {
            next_ms = now_ms + 20;
            return;
        }

        const auto middle = samples.begin() + samples.size() / 2;
        std::nth_element(samples.begin(), middle, samples.end());
        error = adc_cali_raw_to_voltage(calibration, *middle, &mv);
    }

    count = 0;
    next_ms = AC_BATTERY_CHARGE_GPIO >= 0
        ? now_ms + 1000 : last_ms + BATTERY_INTERVAL_MS;

    if (error != ESP_OK || mv <= 0) {
        battery = {};
        return;
    }

    const uint16_t voltage = static_cast<uint16_t>(mv * AC_BATTERY_ADC_GAIN + 0.5f);
    battery.millivolts = voltage;
    battery.percent = charging ? -1 : battery_percent(voltage);
    battery.charging = charging;
}

BoardBatteryStatus board_battery_status() {
    return battery;
}
#endif

void board_power_begin() {
#if AC_POWER_HOLD_GPIO >= 0
    if (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_UNDEFINED) {
        gpio_deep_sleep_hold_dis();
        gpio_hold_dis(static_cast<gpio_num_t>(AC_POWER_HOLD_GPIO));
    }

    pinMode(AC_POWER_HOLD_GPIO, OUTPUT);
    digitalWrite(AC_POWER_HOLD_GPIO,
                 AC_POWER_HOLD_ACTIVE_HIGH ? HIGH : LOW);
#endif
}

bool board_power_off_supported() {
    return AC_POWER_HOLD_GPIO >= 0 || AC_POWER_WAKE_GPIO >= 0;
}

bool board_power_off() {
#if AC_POWER_WAKE_GPIO >= 0
    pinMode(AC_POWER_WAKE_GPIO,
            AC_POWER_WAKE_ACTIVE_LOW ? INPUT_PULLUP : INPUT_PULLDOWN);

    const int wake_level = AC_POWER_WAKE_ACTIVE_LOW ? LOW : HIGH;
    while (digitalRead(AC_POWER_WAKE_GPIO) == wake_level) {
        delay(10);
    }

    if (esp_sleep_enable_ext0_wakeup(
            static_cast<gpio_num_t>(AC_POWER_WAKE_GPIO),
            wake_level) != ESP_OK) {
        return false;
    }
#endif

#if AC_POWER_HOLD_GPIO >= 0
    digitalWrite(AC_POWER_HOLD_GPIO,
                 AC_POWER_HOLD_ACTIVE_HIGH ? LOW : HIGH);

#if AC_POWER_WAKE_GPIO >= 0
    if (gpio_hold_en(static_cast<gpio_num_t>(AC_POWER_HOLD_GPIO)) == ESP_OK) {
        gpio_deep_sleep_hold_en();
    }
#endif
#endif

#if AC_POWER_WAKE_GPIO >= 0
    Serial.flush();
    esp_deep_sleep_start();
#endif

#if AC_POWER_HOLD_GPIO >= 0
    return true;
#else
    return false;
#endif
}

}  // namespace aircannect
