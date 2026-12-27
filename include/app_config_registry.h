#pragma once

#include <stddef.h>
#include <stdint.h>

#if __has_include(<Arduino.h>)
#include <Arduino.h>
#include "app_config.h"
#define AIRCANNECT_CONFIG_REGISTRY_HAS_ARDUINO 1
#else
#define AIRCANNECT_CONFIG_REGISTRY_HAS_ARDUINO 0
#endif

namespace aircannect {

static constexpr const char *AC_CONFIG_SECRET_SENTINEL = "********";
static constexpr const char *AC_CONFIG_ONBOARDING_KEY = "onboard";
static constexpr size_t AC_CONFIG_LOG_FIELD_COUNT = 15;

enum class AppConfigGroup : uint8_t {
    Device,
    As11,
    Network,
    Access,
    Ota,
    Logging,
    Time,
    Oximetry,
    Alerts,
    Smb,
    SleepHq,
    Nfs,
    Aerivue,
    BreathingRoom,
    Keybindings,
    Display,
    Vpn,
    Schedule,
    Count,
};

static constexpr size_t AC_CONFIG_GROUP_COUNT =
    static_cast<size_t>(AppConfigGroup::Count);

enum class AppConfigFieldType : uint8_t {
    Bool,
    UInt16,
    UInt32,
    String,
    Secret,
    Enum,
    LogLevel,
    Keybindings,
    Schedule,
};

enum AppConfigFieldFlags : uint16_t {
    AC_CONFIG_FIELD_NONE = 0,
    AC_CONFIG_FIELD_SECRET = 1u << 0,
    AC_CONFIG_FIELD_PROVISIONABLE = 1u << 1,
    AC_CONFIG_FIELD_INTERNAL = 1u << 2,
};

enum AppConfigDirty : uint32_t {
    AC_CONFIG_DIRTY_HOSTNAME = 1UL << 0,
    AC_CONFIG_DIRTY_TCP = 1UL << 1,
    AC_CONFIG_DIRTY_SOFTAP = 1UL << 2,
    AC_CONFIG_DIRTY_WIFI_COUNTRY = 1UL << 3,
    AC_CONFIG_DIRTY_TIMEZONE = 1UL << 4,
    AC_CONFIG_DIRTY_RESMED_TIME = 1UL << 5,
    AC_CONFIG_DIRTY_HTTP_AUTH = 1UL << 6,
    AC_CONFIG_DIRTY_AUTH_WHITELIST = 1UL << 7,
    AC_CONFIG_DIRTY_TELNET = 1UL << 8,
    AC_CONFIG_DIRTY_OXIMETRY = 1UL << 10,
    AC_CONFIG_DIRTY_EDF_CAPTURE = 1UL << 11,
    AC_CONFIG_DIRTY_LOG_LEVELS = 1UL << 12,
    AC_CONFIG_DIRTY_SYSLOG = 1UL << 13,
    AC_CONFIG_DIRTY_SMB_SYNC = 1UL << 14,
    AC_CONFIG_DIRTY_SLEEPHQ_SYNC = 1UL << 15,
    AC_CONFIG_DIRTY_FILE_LOG = 1UL << 16,
    AC_CONFIG_DIRTY_UPDATE_URL = 1UL << 17,
    AC_CONFIG_DIRTY_AS11_TRANSPORT = 1UL << 18,
    AC_CONFIG_DIRTY_AS11_OTA_KEY = 1UL << 19,
    AC_CONFIG_DIRTY_ONBOARDING = 1UL << 20,
    AC_CONFIG_DIRTY_KEYBINDINGS = 1UL << 21,
    AC_CONFIG_DIRTY_DISPLAY = 1UL << 22,
    AC_CONFIG_DIRTY_ALERTS = 1UL << 23,
    AC_CONFIG_DIRTY_PSU_90W = 1UL << 24,
    AC_CONFIG_DIRTY_VPN = 1UL << 25,
    AC_CONFIG_DIRTY_UI_LANGUAGE = 1UL << 26,
    AC_CONFIG_DIRTY_SCHEDULE = 1UL << 27,
    AC_CONFIG_DIRTY_NFS_SYNC = 1UL << 28,
    AC_CONFIG_DIRTY_AERIVUE_SYNC = 1UL << 29,
    AC_CONFIG_DIRTY_BREATHINGROOM_SYNC = 1UL << 30,
};

static constexpr uint32_t AC_CONFIG_DIRTY_ALL =
    AC_CONFIG_DIRTY_HOSTNAME | AC_CONFIG_DIRTY_TCP |
    AC_CONFIG_DIRTY_SOFTAP | AC_CONFIG_DIRTY_WIFI_COUNTRY |
    AC_CONFIG_DIRTY_TIMEZONE | AC_CONFIG_DIRTY_RESMED_TIME |
    AC_CONFIG_DIRTY_HTTP_AUTH | AC_CONFIG_DIRTY_AUTH_WHITELIST |
    AC_CONFIG_DIRTY_TELNET |
    AC_CONFIG_DIRTY_OXIMETRY | AC_CONFIG_DIRTY_EDF_CAPTURE |
    AC_CONFIG_DIRTY_LOG_LEVELS | AC_CONFIG_DIRTY_SYSLOG |
    AC_CONFIG_DIRTY_SMB_SYNC | AC_CONFIG_DIRTY_SLEEPHQ_SYNC |
    AC_CONFIG_DIRTY_NFS_SYNC | AC_CONFIG_DIRTY_AERIVUE_SYNC |
    AC_CONFIG_DIRTY_BREATHINGROOM_SYNC |
    AC_CONFIG_DIRTY_FILE_LOG | AC_CONFIG_DIRTY_UPDATE_URL |
    AC_CONFIG_DIRTY_AS11_TRANSPORT | AC_CONFIG_DIRTY_AS11_OTA_KEY |
    AC_CONFIG_DIRTY_ONBOARDING | AC_CONFIG_DIRTY_KEYBINDINGS |
    AC_CONFIG_DIRTY_DISPLAY | AC_CONFIG_DIRTY_ALERTS |
    AC_CONFIG_DIRTY_PSU_90W | AC_CONFIG_DIRTY_VPN |
    AC_CONFIG_DIRTY_UI_LANGUAGE | AC_CONFIG_DIRTY_SCHEDULE;

enum class AppConfigFieldId : uint8_t {
    OnboardingComplete,
    Hostname,
    UiLanguage,
    As11Transport,
    As11BleAddress,
    As11BleClientId,
    As11BleMasterKey,
    As11OtaKey,
    As11FgDigest,
    Psu90wEnabled,
    TcpEnabled,
    TcpPort,
    SoftApMode,
    WifiCountry,
    Timezone,
    ResMedTimeSync,
    OximetryEnabled,
    OximetryUdpPort,
    OximetryAdvertiseMode,
    AlertLeakEnabled,
    AlertLeakThreshold,
    AlertLeakDelay,
    AlertAudibleEnabled,
    AlertAudibleVolume,
    EdfCaptureEnabled,
    SmbEnabled,
    SmbEndpoint,
    SmbUser,
    SmbPassword,
    NfsEnabled,
    NfsHost,
    NfsExport,
    NfsDir,
    NfsUid,
    NfsGid,
    SleepHqEnabled,
    SleepHqClientId,
    SleepHqClientSecret,
    SleepHqTeamId,
    SleepHqDeviceId,
    SleepHqMaskId,
    SleepHqOximetrySource,
    SleepHqOximetryFormat,
    AerivueEnabled,
    AerivueKey,
    AerivueOximetrySource,
    AerivueOximetryFormat,
    BreathingRoomEnabled,
    BreathingRoomToken,
    BreathingRoomOximetrySource,
    BreathingRoomOximetryFormat,
    HttpUser,
    HttpPassword,
    AuthWhitelist,
    TelnetEnabled,
    TelnetPort,
    UpdateUrl,
    SyslogEnabled,
    SyslogHost,
    SyslogPort,
    FileLogEnabled,
    LogLevel,
    Keybindings,
    DisplayOrientation,
    DisplayAutoRotate,
    DisplayTimeout,
    WireguardMode,
    WireguardHomeSsids,
    WireguardAddress,
    WireguardPrivateKey,
    WireguardPeerPublicKey,
    WireguardPresharedKey,
    WireguardEndpoint,
    WireguardKeepalive,
    WireguardAllowedIps,
    WireguardDns,
    Schedule,
};

struct AppConfigEnumValue {
    const char *value;
    const char *label;
    bool available = true;
};

struct AppConfigFieldDescriptor {
    const char *key;
    AppConfigFieldId id;
    AppConfigGroup group;
    uint16_t order;
    AppConfigFieldType type;
    uint16_t flags;
    uint32_t dirty;
    const char *label;
    const char *help;
    const AppConfigEnumValue *enum_values;
    size_t enum_value_count;
    int16_t index;
    size_t offset;
    bool available = true;
};

// Complete metadata, independent of the board's available features.
const AppConfigFieldDescriptor *app_config_all_fields(size_t &count);

// Runtime configuration exposes only fields and values supported by this build.
const AppConfigFieldDescriptor *app_config_fields(size_t &count);
const AppConfigFieldDescriptor *app_config_find_field(const char *key);
bool app_config_loads_field(const AppConfigFieldDescriptor &field, uint32_t stored_schema);
const char *app_config_supported_ui_language(const char *tag);
const char *app_config_group_id(AppConfigGroup group);
const char *app_config_group_label(AppConfigGroup group);
const char *app_config_field_type_name(AppConfigFieldType type);
const AppConfigEnumValue *app_config_field_allowed_values(
    const AppConfigFieldDescriptor &field,
    size_t &count);
bool app_config_field_is_secret(const AppConfigFieldDescriptor &field);
bool app_config_field_is_user_visible(
    const AppConfigFieldDescriptor &field);
bool app_config_secret_sentinel_should_preserve(const char *current_value,
                                                const char *incoming_value,
                                                bool keep_secret_sentinel);

#if AIRCANNECT_CONFIG_REGISTRY_HAS_ARDUINO
bool app_config_field_get_console_value(const AppConfigData &cfg,
                                        const AppConfigFieldDescriptor &field,
                                        String &out);
bool app_config_field_get_raw_value(const AppConfigData &cfg,
                                    const AppConfigFieldDescriptor &field,
                                    String &out);
#endif

}  // namespace aircannect
