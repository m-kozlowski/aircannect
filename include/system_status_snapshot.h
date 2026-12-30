#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string_view>

#include "app_config.h"
#include "as11_device_service.h"
#include "board.h"
#include "edf_recording_overview.h"
#include "firmware_installer.h"
#include "memory_manager.h"
#include "oximetry_status.h"
#include "storage_manager.h"
#include "time_sync_service.h"
#include "update_checker.h"
#include "wifi_manager.h"
#include "wireguard_service.h"

namespace aircannect {

class PlxPeripheral;
class UdpOximeterSource;

static constexpr size_t AC_STATUS_IP_TEXT_MAX = 46;
static constexpr size_t AC_STATUS_ISO_TIME_TEXT_MAX = 29;
static constexpr size_t AC_STATUS_WIFI_NAME_MAX = 33;

struct WifiStatusSnapshot {
    std::string_view state;
    std::string_view ssid;
    char softap_ssid[AC_STATUS_WIFI_NAME_MAX] = "";
    char ip[AC_STATUS_IP_TEXT_MAX] = "";
    char bssid[AC_WIFI_BSSID_TEXT_MAX] = "";
    SoftApMode softap_mode = SoftApMode::Auto;
    bool softap_running = false;
    bool roaming_enabled = false;
    bool roaming_suspended = false;
    int32_t rssi = 0;
    int32_t channel = 0;
    int8_t active_profile = -1;
};

struct As11StatusSnapshot {
    As11Availability availability = As11Availability::Unknown;
    std::string_view product_name;
    std::string_view serial_number;
    std::string_view software_identifier;
    std::string_view active_therapy_profile;
    std::string_view motor_run_meter;
    std::string_view rop;
    std::string_view device_datetime;
    As11TherapyState therapy_state = As11TherapyState::Unknown;
    As11TherapyTarget pending_therapy_target = As11TherapyTarget::None;
    bool warmup_supported = false;
    As11WarmupState warmup_state = As11WarmupState::Unknown;
    const char *warmup_status = "idle";
    bool clock_valid = false;
    uint32_t clock_sample_ms = 0;
    As11Transport transport = default_as11_transport();
    const char *link_state = "ready";
    bool link_connected = true;
    bool link_authenticated = true;
    int link_rssi = 0;
    char link_error[64] = {};
};

struct TimeStatusSnapshot {
    std::string_view esp_time_source;
    char esp_datetime[AC_STATUS_ISO_TIME_TEXT_MAX] = "";
    bool resmed_time_sync_enabled = false;
    bool resmed_time_write_supported = false;
    bool ntp_synced = false;
    bool esp_time_valid = false;
};

struct SystemStatusSnapshot {
    uint32_t now_ms = 0;
    uint32_t uptime_s = 0;
    const char *version = "";
    const char *built = "";
    const char *reset_reason = "";
    bool onboarding_complete = false;
    // Registry-owned tag with static lifetime, also used for WebUI bootstrap.
    const char *ui_language = "auto";
    MemoryStatus memory;
    BoardBatteryStatus battery;
    StorageStatus storage;
    bool storage_low_space = false;
    bool storage_browser_paused = false;
    EdfRecordingOverviewSnapshot edf;
    bool edf_storage_blocked = false;
    char edf_storage_error[96] = {};
    WifiStatusSnapshot wifi;
    WireguardStatus vpn;
    bool ota_active = false;
    OtaUpdateNotification update;
    As11StatusSnapshot as11;
    bool therapy_elapsed_valid = false;
    uint32_t therapy_elapsed_s = 0;
    OximetryRuntimeStatus oximetry;
    TimeStatusSnapshot time;
};

struct SystemStatusSources {
    const As11DeviceService &device;
    const WifiManager &wifi_manager;
    const AppConfigData &app_config;
    const TimeSyncService &time_sync_service;
    const FirmwareInstaller &firmware_installer;
    const UpdateChecker &update_checker;
    const OximetryHub &oximetry_hub;
    const UdpOximeterSource &oximetry_udp;
    const PlxPeripheral &plx_peripheral;
};

using SystemStatusServicePendingWork = void (*)();

SystemStatusSnapshot collect_system_status(
    const SystemStatusSources &sources,
    SystemStatusServicePendingWork service_pending_work = nullptr);

const char *system_reset_reason_name();

}  // namespace aircannect
