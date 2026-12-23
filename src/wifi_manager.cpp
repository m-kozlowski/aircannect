#include "wifi_manager.h"

#include <atomic>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_mac.h>
#include <esp_wifi.h>
#include <lwip/ip_addr.h>
#include <string.h>

#include "board.h"
#include "debug_log.h"
#include "memory_manager.h"

// ESP-IDF frees this stack with heap_caps_free. Keep the task control block
// internal and let startup retry if PSRAM is unavailable.
extern "C" void *__wrap_mdns_mem_task_malloc(size_t size) {
    return aircannect::Memory::alloc_large(size, false);
}

namespace aircannect {

namespace {

static constexpr const char *WIFI_PREF_NS = "wifi";
static constexpr const char *WIFI_PREF_HAS = "has";
static constexpr const char *WIFI_PREF_SSID = "ssid";
static constexpr const char *WIFI_PREF_PASS = "pass";
static constexpr const char *WIFI_PREF_OPEN = "open";
static constexpr const char *WIFI_PREF_COUNT = "count";
static constexpr const char *WIFI_PREF_LAST_GOOD = "last_good";
static constexpr uint16_t WIFI_COEX_SCAN_ACTIVE_MAX_MS = 120;
static constexpr uint8_t WIFI_COEX_SCAN_HOME_DWELL_MS = 30;
static constexpr uint32_t MDNS_RETRY_INTERVAL_MS = 30000;

struct StaLinkEvent {
    uint8_t event = ARDUINO_EVENT_WIFI_STA_STOP;
    uint8_t reason = 0;

    bool associated() const {
        return event == ARDUINO_EVENT_WIFI_STA_CONNECTED ||
               event == ARDUINO_EVENT_WIFI_STA_GOT_IP ||
               event == ARDUINO_EVENT_WIFI_STA_LOST_IP;
    }
};

static std::atomic<StaLinkEvent> sta_link_event{StaLinkEvent{}};
static std::atomic<bool> automatic_scan_pending{false};
static std::atomic<bool> automatic_scan_done{false};
static std::atomic<uint32_t> automatic_scan_status{1};

void format_bssid(char *out, size_t size, const uint8_t *bssid) {
    if (!out || size == 0) return;
    if (!bssid) {
        out[0] = 0;
        return;
    }
    snprintf(out, size, "%02X:%02X:%02X:%02X:%02X:%02X",
             bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5]);
}

bool mac_is_zero(const uint8_t *mac) {
    if (!mac) return true;
    for (size_t i = 0; i < 6; ++i) {
        if (mac[i] != 0) return false;
    }
    return true;
}

void efuse_mac_bytes(uint8_t *mac) {
    if (!mac) return;
    const uint64_t efuse = ESP.getEfuseMac();
    for (size_t i = 0; i < 6; ++i) {
        mac[i] = static_cast<uint8_t>((efuse >> (8 * (5 - i))) & 0xff);
    }
}

void read_softap_identity_mac(uint8_t *mac) {
    if (!mac) return;
    memset(mac, 0, 6);
    if (esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP) == ESP_OK &&
        !mac_is_zero(mac)) {
        return;
    }
    efuse_mac_bytes(mac);
}

void format_ap_ssid(const String &hostname, char *out, size_t size) {
    if (!out || size == 0) return;

    uint8_t mac[6] = {};
    read_softap_identity_mac(mac);
    const char *base = hostname.length() ? hostname.c_str()
                                         : AC_DEV_SOFTAP_SSID;
    snprintf(out, size, "%s_%02X%02X%02X", base,
             mac[3], mac[4], mac[5]);
}

void wifi_event_cb(WiFiEvent_t event, WiFiEventInfo_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
        sta_link_event.store({static_cast<uint8_t>(event),
                              info.wifi_sta_disconnected.reason},
                             std::memory_order_relaxed);
    } else if (event == ARDUINO_EVENT_WIFI_STA_START ||
               event == ARDUINO_EVENT_WIFI_STA_STOP ||
               event == ARDUINO_EVENT_WIFI_STA_CONNECTED ||
               event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
        sta_link_event.store({static_cast<uint8_t>(event), 0},
                             std::memory_order_relaxed);
    } else if (event == ARDUINO_EVENT_WIFI_STA_LOST_IP) {
        // A delayed IP loss must not revive an already disconnected link.
        StaLinkEvent previous = sta_link_event.load(std::memory_order_relaxed);
        if (previous.associated()) {
            sta_link_event.compare_exchange_strong(
                previous, {static_cast<uint8_t>(event), 0},
                std::memory_order_relaxed);
        }
    } else if (event == ARDUINO_EVENT_WIFI_SCAN_DONE &&
               automatic_scan_pending.load(std::memory_order_acquire)) {
        automatic_scan_status.store(info.wifi_scan_done.status,
                                    std::memory_order_relaxed);
        automatic_scan_done.store(true, std::memory_order_release);
    }
}

void remove_key_if_present(Preferences &prefs, const char *key) {
    if (prefs.isKey(key)) prefs.remove(key);
}

}  // namespace

bool WifiManager::begin() {
    load_config();
    stop_wifi();

    if (!Memory::psram_bss_ready()) {
        Log::logf(CAT_WIFI, LOG_WARN, "mDNS disabled, PSRAM buffers unavailable\n");
    }

#if AC_WIFI_DISABLE_POWER_SAVE >= 0
    // STA_START reapplies Arduino's saved policy, not just the IDF setting.
    if (!WiFi.setSleep(false)) {
        Log::logf(CAT_WIFI, LOG_WARN, "Disabling Power Save failed\n");
    }
#endif

    WiFi.onEvent(wifi_event_cb);
    WiFi.setAutoReconnect(false);

    if (softap_mode_ == SoftApMode::Forced) {
        start_softap(sta_configured_);
    }

    if (sta_configured_) return start_next_profile(preferred_profile_index_);

#if defined(AC_WIFI_STA_SSID) && defined(AC_WIFI_STA_PASS)
    if (!sta_configured_) {
        if (add_profile(String(AC_WIFI_STA_SSID),
                        String(AC_WIFI_STA_PASS),
                        false)) {
            return start_next_profile(preferred_profile_index_);
        }
    }
#endif

    management_reachable_ = start_softap(false);
    return management_reachable_;
}

void WifiManager::poll() {
    cleanup_manual_scan();
    poll_mdns();

    if (mode_state_ == WifiModeState::SoftAp) {
        maybe_retry_softap_sta();
        return;
    }

    if (mode_state_ != WifiModeState::StaConnecting &&
        mode_state_ != WifiModeState::StaApSelecting &&
        mode_state_ != WifiModeState::StaPmfRetry &&
        mode_state_ != WifiModeState::StaRoamScanning &&
        mode_state_ != WifiModeState::StaAssociated &&
        mode_state_ != WifiModeState::StaConnected) {
        return;
    }

    if (mode_state_ == WifiModeState::StaApSelecting) {
        handle_ap_select_scan();
        return;
    }

    if (mode_state_ == WifiModeState::StaRoamScanning) {
        handle_roam_scan();
        return;
    }

    const StaLinkEvent link = sta_link_event.load(std::memory_order_relaxed);
    if (link.associated()) {
        if (link.event != ARDUINO_EVENT_WIFI_STA_GOT_IP || !sta_has_ipv4()) {
            handle_associated_without_ip();
            return;
        }
        if (mode_state_ != WifiModeState::StaConnected ||
            !sta_ipv4_online_) {
            handle_connected();
        }
        if (mode_state_ == WifiModeState::StaConnected) {
            if (softap_mode_ == SoftApMode::Auto && softap_running_) {
                apply_softap_mode();
            }
            maybe_start_roam_scan();
        }
        return;
    }

    if (mode_state_ == WifiModeState::StaConnected ||
        mode_state_ == WifiModeState::StaAssociated) {
        // Arduino changes status before delivering our callback and its reason.
        if (link.event != ARDUINO_EVENT_WIFI_STA_DISCONNECTED) return;

        management_reachable_ = softap_running_;
        sta_ipv4_online_ = false;
        stats_.disconnects++;
        last_disconnect_reason_ = link.reason;
        stats_.last_disconnect_reason = last_disconnect_reason_;
        Log::logf(CAT_WIFI, LOG_WARN,
                  "STA disconnected reason=%u; reconnecting\n",
                  static_cast<unsigned>(last_disconnect_reason_));
        if (active_profile_index_ >= 0) {
            start_profile(static_cast<size_t>(active_profile_index_),
                          softap_running_, true);
        } else {
            start_next_profile(preferred_profile_index_, softap_running_,
                               true);
        }
        return;
    }

    if (static_cast<int32_t>(millis() - connect_deadline_ms_) >= 0) {
        handle_connect_timeout();
    }
}

void WifiManager::load_saved_profiles() {
    load_config();
}

void WifiManager::load_config() {
    Preferences prefs;
    if (!prefs.begin(WIFI_PREF_NS, true)) {
        sta_configured_ = false;
        return;
    }

    bool needs_save = false;
    profile_count_ = prefs.getUInt(WIFI_PREF_COUNT, 0);
    uint32_t saved_preferred_profile = prefs.getUInt(WIFI_PREF_LAST_GOOD, 0);
    if (profile_count_ > AC_WIFI_PROFILE_MAX) {
        profile_count_ = AC_WIFI_PROFILE_MAX;
        needs_save = true;
    }
    for (size_t i = 0; i < profile_count_; ++i) {
        char key[16];
        snprintf(key, sizeof(key), "ssid_%u", static_cast<unsigned>(i));
        profiles_[i].ssid = prefs.getString(key, "");
        snprintf(key, sizeof(key), "pass_%u", static_cast<unsigned>(i));
        profiles_[i].password = prefs.getString(key, "");
    }

    if (profile_count_ == 0 && prefs.getBool(WIFI_PREF_HAS, false)) {
        profiles_[0].ssid = prefs.getString(WIFI_PREF_SSID, "");
        const bool legacy_open = prefs.getBool(WIFI_PREF_OPEN, false);
        profiles_[0].password =
            legacy_open ? "" : prefs.getString(WIFI_PREF_PASS, "");
        if (profiles_[0].ssid.length()) profile_count_ = 1;
        needs_save = true;
    }
    prefs.end();

    size_t write = 0;
    const size_t loaded_count = profile_count_;
    for (size_t read = 0; read < profile_count_; ++read) {
        profiles_[read].ssid.trim();
        if (!profiles_[read].ssid.length()) {
            needs_save = true;
            continue;
        }
        if (write != read) {
            profiles_[write] = profiles_[read];
            needs_save = true;
        }
        write++;
    }
    for (size_t i = write; i < AC_WIFI_PROFILE_MAX; ++i) profiles_[i] = {};
    if (write != loaded_count) needs_save = true;
    profile_count_ = write;
    if (profile_count_ == 0) {
        preferred_profile_index_ = 0;
    } else if (saved_preferred_profile < profile_count_) {
        preferred_profile_index_ = saved_preferred_profile;
    } else {
        preferred_profile_index_ = 0;
        needs_save = true;
    }
    sta_configured_ = profile_count_ > 0;
    if (sta_configured_) {
        sta_ssid_ = profiles_[0].ssid;
        sta_pass_ = profiles_[0].password;
    } else {
        sta_configured_ = false;
        sta_ssid_ = "";
        sta_pass_ = "";
    }
    if (needs_save) save_config();
}

void WifiManager::save_config(size_t first_dirty_index) {
    Preferences prefs;
    if (!prefs.begin(WIFI_PREF_NS, false)) {
        Log::logf(CAT_WIFI, LOG_ERROR, "failed to open NVS namespace\n");
        return;
    }
    prefs.putBool(WIFI_PREF_HAS, sta_configured_);
    prefs.putUInt(WIFI_PREF_COUNT, profile_count_);
    if (profile_count_ == 0) preferred_profile_index_ = 0;
    else if (preferred_profile_index_ >= profile_count_) {
        preferred_profile_index_ = 0;
    }
    prefs.putUInt(WIFI_PREF_LAST_GOOD,
                  static_cast<uint32_t>(preferred_profile_index_));
    if (first_dirty_index > AC_WIFI_PROFILE_MAX) first_dirty_index = 0;
    for (size_t i = first_dirty_index; i < AC_WIFI_PROFILE_MAX; ++i) {
        char key[16];
        snprintf(key, sizeof(key), "ssid_%u", static_cast<unsigned>(i));
        if (i < profile_count_) prefs.putString(key, profiles_[i].ssid);
        else remove_key_if_present(prefs, key);
        snprintf(key, sizeof(key), "pass_%u", static_cast<unsigned>(i));
        if (i < profile_count_) prefs.putString(key, profiles_[i].password);
        else remove_key_if_present(prefs, key);
        snprintf(key, sizeof(key), "open_%u", static_cast<unsigned>(i));
        remove_key_if_present(prefs, key);
        snprintf(key, sizeof(key), "ena_%u", static_cast<unsigned>(i));
        remove_key_if_present(prefs, key);
    }
    if (first_dirty_index == 0) {
        prefs.putString(WIFI_PREF_SSID, profile_count_ ? profiles_[0].ssid : "");
        prefs.putString(WIFI_PREF_PASS,
                        profile_count_ ? profiles_[0].password : "");
        remove_key_if_present(prefs, WIFI_PREF_OPEN);
    }
    prefs.end();
}

bool WifiManager::start_profile(size_t index, bool keep_softap,
                                bool reset_existing_sta) {
    if (index >= profile_count_) return false;
    WifiProfile &profile = profiles_[index];
    if (!profile.ssid.length()) return false;

    if (profile_scan_snapshot_valid_) {
        const ScanCandidate *candidate = best_scan_candidate(index);
        if (candidate) {
            const ScanCandidate selected = *candidate;
            const bool started = begin_profile_association(
                index, &selected, keep_softap, false, nullptr);
            profile_scan_snapshot_valid_ = true;
            return started;
        }

        if (scan_ip_failed_skips_by_profile_[index] > 0) {
            Log::logf(
                CAT_WIFI, LOG_WARN,
                "AP selection skipped %u IPv4-failed candidate(s) for SSID=%s\n",
                static_cast<unsigned>(
                    scan_ip_failed_skips_by_profile_[index]),
                profile.ssid.c_str());
            stats_.connect_failures++;
            consecutive_profile_failures_++;
            return false;
        }

        Log::logf(CAT_WIFI, LOG_WARN,
                  "AP selection found no candidate for SSID=%s; using "
                  "unpinned connect\n",
                  profile.ssid.c_str());
        return begin_profile_association(index, nullptr, keep_softap, false,
                                         "no_scan_candidate");
    }

    prepare_sta_radio(keep_softap, reset_existing_sta);

    mode_state_ = WifiModeState::StaConnecting;
    management_reachable_ = softap_running_;
    sta_ipv4_online_ = false;
    softap_retry_deadline_ms_ = 0;
    roam_connect_pending_ = false;
    ap_select_keep_softap_ = keep_softap;
    active_profile_index_ = static_cast<int8_t>(index);
    sta_ssid_ = profile.ssid;
    sta_pass_ = profile.password;
    connect_deadline_ms_ = millis() + AC_WIFI_CONNECT_TIMEOUT_MS;
    ipv4_deadline_ms_ = 0;
    ap_select_deadline_ms_ = millis() + AC_WIFI_CONNECT_TIMEOUT_MS;
    pmf_retry_attempted_ = false;
    last_disconnect_reason_ = 0;
    sta_link_event.store({}, std::memory_order_relaxed);

    reset_scan_candidates();
    if (start_automatic_scan()) {
        mode_state_ = WifiModeState::StaApSelecting;
        Log::logf(CAT_WIFI, LOG_DEBUG,
                  "selecting APs for %u profile(s), starting with %u SSID=%s\n",
                  static_cast<unsigned>(profile_count_),
                  static_cast<unsigned>(index), profile.ssid.c_str());
        return true;
    }

    profile_scan_snapshot_valid_ = true;
    Log::logf(CAT_WIFI, LOG_WARN,
              "AP selection scan failed; using unpinned profile connects\n");
    return begin_profile_association(index, nullptr, keep_softap, false,
                                     "scan_unavailable");
}

bool WifiManager::start_next_profile(size_t start_index, bool keep_softap,
                                     bool reset_existing_sta) {
    if (profile_count_ == 0) return false;
    for (size_t offset = 0; offset < profile_count_; ++offset) {
        if (consecutive_profile_failures_ >= profile_count_) break;
        const size_t index = (start_index + offset) % profile_count_;
        if (start_profile(index, keep_softap, reset_existing_sta)) return true;
    }
    return false;
}

bool WifiManager::start_softap(bool with_sta) {
    if (softap_running_) {
        const wifi_mode_t mode = WiFi.getMode();
        if (with_sta && mode != WIFI_MODE_APSTA) {
            WiFi.mode(WIFI_AP_STA);
            apply_country_code();
            apply_sta_phy_config();
        } else if (!with_sta && mode == WIFI_MODE_APSTA) {
            stop_sta();
            WiFi.mode(WIFI_AP);
            apply_country_code();
            sta_ipv4_online_ = false;
        }
        management_reachable_ = true;
        if (!with_sta) {
            mode_state_ = WifiModeState::SoftAp;
            active_profile_index_ = -1;
        }
        return true;
    }

    WiFi.mode(with_sta ? WIFI_AP_STA : WIFI_AP);
    apply_country_code();
    if (with_sta) apply_sta_phy_config();
    char ssid_text[33] = {};
    format_ap_ssid(hostname_, ssid_text, sizeof(ssid_text));
    const String ssid(ssid_text);
    bool ok = WiFi.softAP(ssid.c_str(), AC_DEV_SOFTAP_PASS);
    if (!ok) {
        mode_state_ = WifiModeState::Failed;
        Log::logf(CAT_WIFI, LOG_ERROR, "SoftAP start failed\n");
        return false;
    }
    softap_running_ = true;
    softap_auto_close_deferred_ = false;
    management_reachable_ = true;
    if (!with_sta) {
        mode_state_ = WifiModeState::SoftAp;
        active_profile_index_ = -1;
    }
    Log::logf(CAT_WIFI, LOG_WARN,
              "SoftAP %s SSID=%s IP=%s\n",
              softap_mode_name(softap_mode_),
              ssid.c_str(), WiFi.softAPIP().toString().c_str());
    return true;
}

// Disabling the last interface destroys both Arduino netifs. ESPmDNS
// still needs them to leave the multicast group during MDNS.end().
void WifiManager::stop_sta() {
    const wifi_mode_t mode = WiFi.getMode();
    if (!(mode & WIFI_MODE_STA)) return;
    if (mode == WIFI_MODE_STA) stop_mdns();
    WiFi.disconnect(true);
}

void WifiManager::stop_softap(const char *reason) {
    if (!softap_running_) return;
    const uint8_t clients = WiFi.softAPgetStationNum();
    if (WiFi.getMode() == WIFI_MODE_AP) stop_mdns();
    WiFi.softAPdisconnect(true);
    softap_running_ = false;
    softap_auto_close_deferred_ = false;
    Log::logf(CAT_WIFI, LOG_INFO,
              "SoftAP stopped reason=%s clients=%u\n",
              reason ? reason : "unknown",
              static_cast<unsigned>(clients));
}

void WifiManager::stop_wifi() {
    cancel_automatic_scan();
    profile_scan_snapshot_valid_ = false;

    if (manual_scan_active_) {
        esp_wifi_scan_stop();
        WiFi.scanDelete();
        manual_scan_active_ = false;
        manual_scan_completed_ms_ = 0;
    }

    stop_mdns();
    stop_sta();
    stop_softap("wifi_stop");
    WiFi.mode(WIFI_OFF);

    management_reachable_ = false;
    sta_ipv4_online_ = false;
    softap_running_ = false;
    softap_auto_close_deferred_ = false;
    pmf_retry_attempted_ = false;
    roam_connect_pending_ = false;
    ap_select_keep_softap_ = false;
    active_profile_index_ = -1;
    softap_retry_deadline_ms_ = 0;
    ipv4_deadline_ms_ = 0;
    ap_select_deadline_ms_ = 0;
    last_disconnect_reason_ = 0;
    sta_link_event.store({}, std::memory_order_relaxed);
    mode_state_ = WifiModeState::Off;
}

void WifiManager::prepare_sta_radio(bool keep_softap,
                                    bool reset_existing_sta) {
    const bool with_softap =
        softap_mode_ == SoftApMode::Forced || keep_softap ||
        softap_running_;

    if (reset_existing_sta) {
        if (with_softap) {
            stop_sta();
            if (!softap_running_) start_softap(true);
        } else {
            stop_wifi();
        }
    } else if (with_softap && !softap_running_) {
        start_softap(true);
    } else if (!with_softap && softap_running_) {
        stop_softap("sta_connect_without_ap");
    }

    WiFi.mode(with_softap ? WIFI_AP_STA : WIFI_STA);
    apply_country_code();
    apply_sta_phy_config();
    WiFi.setHostname(hostname_.c_str());
}

bool WifiManager::configure_sta(const String &ssid, const String &password) {
    if (!ssid.length()) return false;
    for (size_t i = 0; i < AC_WIFI_PROFILE_MAX; ++i) profiles_[i] = {};
    profiles_[0].ssid = ssid;
    profiles_[0].password = password;
    profile_count_ = 1;
    preferred_profile_index_ = 0;
    sta_configured_ = true;
    save_config();
    Log::logf(CAT_WIFI, LOG_INFO,
              "configured single STA profile SSID=%s auth=%s\n",
              ssid.c_str(), password.length() ? "password" : "open");
    return connect_profiles(0, softap_running_);
}

void WifiManager::set_hostname(const String &hostname) {
    if (!hostname.length()) return;
    if (hostname != hostname_) stop_mdns();
    hostname_ = hostname;
    WiFi.setHostname(hostname_.c_str());
}

void WifiManager::stop_mdns() {
    if (mdns_started_) MDNS.end();
    mdns_started_ = false;
    mdns_attempted_ = false;
}

void WifiManager::poll_mdns() {
    // The responder follows STA and AP events while the radio stays on.
    if (mdns_started_ || !Memory::psram_bss_ready()) return;

    const bool ready = sta_ipv4_online_ ||
                       (softap_running_ && WiFi.softAPIP() != IPAddress());
    if (!ready) return;

    const uint32_t now = millis();
    if (mdns_attempted_ && now - mdns_last_attempt_ms_ < MDNS_RETRY_INTERVAL_MS) return;
    mdns_attempted_ = true;
    mdns_last_attempt_ms_ = now;

    if (!MDNS.begin(hostname_)) {
        // begin() can fail after allocating the responder.
        MDNS.end();

        Log::logf(CAT_WIFI, LOG_WARN,
                  "mDNS start failed for '%s', retry in %u s\n",
                  hostname_.c_str(),
                  static_cast<unsigned>(MDNS_RETRY_INTERVAL_MS / 1000));

        return;
    }

    mdns_started_ = true;
    Log::logf(CAT_WIFI, LOG_INFO, "mDNS: %s.local\n", hostname_.c_str());
}

void WifiManager::set_softap_mode(SoftApMode mode) {
    softap_mode_ = mode;
}

void WifiManager::softap_ssid(char *out, size_t size) const {
    format_ap_ssid(hostname_, out, size);
}

void WifiManager::apply_softap_mode() {
    if (softap_mode_ == SoftApMode::Forced) {
        const bool with_sta =
            sta_configured_ || sta_associated() ||
            mode_state_ == WifiModeState::StaConnecting ||
            mode_state_ == WifiModeState::StaApSelecting ||
            mode_state_ == WifiModeState::StaPmfRetry ||
            mode_state_ == WifiModeState::StaRoamScanning;
        if (!softap_running_) {
            start_softap(with_sta);
        } else if (with_sta && WiFi.getMode() != WIFI_MODE_APSTA) {
            WiFi.mode(WIFI_AP_STA);
            apply_sta_phy_config();
        }
        management_reachable_ = true;
        return;
    }

    if (!softap_running_ || !sta_ipv4_online_) return;
    const uint8_t clients = WiFi.softAPgetStationNum();
    if (clients > 0) {
        if (WiFi.getMode() != WIFI_MODE_APSTA) {
            WiFi.mode(WIFI_AP_STA);
            apply_sta_phy_config();
        }
        management_reachable_ = true;
        if (!softap_auto_close_deferred_) {
            Log::logf(CAT_WIFI, LOG_INFO,
                      "SoftAP auto stop deferred: clients=%u\n",
                      static_cast<unsigned>(clients));
        }
        softap_auto_close_deferred_ = true;
        return;
    }
    stop_softap("sta_connected_no_clients");
    management_reachable_ = true;
}

void WifiManager::set_country_code(const String &country) {
    country_code_ = country;
    country_code_.trim();
    country_code_.toUpperCase();
}

void WifiManager::set_roaming_suspended(bool suspended) {
    roaming_suspended_ = suspended;
    if (!suspended) return;
    low_rssi_count_ = 0;
    if (mode_state_ == WifiModeState::StaRoamScanning) {
        cancel_automatic_scan();
        // poll() resumes link/IP handling after the scan has been cancelled.
        mode_state_ = WifiModeState::StaConnected;
    }
}

bool WifiManager::configure_open_sta(const String &ssid) {
    if (!ssid.length()) return false;
    for (size_t i = 0; i < AC_WIFI_PROFILE_MAX; ++i) profiles_[i] = {};
    profiles_[0].ssid = ssid;
    profiles_[0].password = "";
    profile_count_ = 1;
    preferred_profile_index_ = 0;
    sta_configured_ = true;
    save_config();
    Log::logf(CAT_WIFI, LOG_INFO,
              "configured single open STA profile SSID=%s\n",
              ssid.c_str());
    return connect_profiles(0, softap_running_);
}

bool WifiManager::add_profile(const String &ssid, const String &password,
                              bool open_network) {
    String clean_ssid = ssid;
    clean_ssid.trim();
    if (!clean_ssid.length()) return false;

    for (size_t i = 0; i < profile_count_; ++i) {
        if (!profiles_[i].ssid.equals(clean_ssid)) continue;
        profiles_[i].password = open_network ? "" : password;
        sta_configured_ = true;
        save_config(i);
        Log::logf(CAT_WIFI, LOG_INFO,
                  "updated STA profile %u SSID=%s auth=%s\n",
                  static_cast<unsigned>(i), clean_ssid.c_str(),
                  open_network ? "open" : "password");
        return connect_profiles(i, softap_running_);
    }

    if (profile_count_ >= AC_WIFI_PROFILE_MAX) {
        Log::logf(CAT_WIFI, LOG_WARN,
                  "cannot add STA profile SSID=%s: profile list full\n",
                  clean_ssid.c_str());
        return false;
    }
    const size_t index = profile_count_;
    profiles_[index].ssid = clean_ssid;
    profiles_[index].password = open_network ? "" : password;
    profile_count_++;
    sta_configured_ = true;
    save_config(index);
    Log::logf(CAT_WIFI, LOG_INFO,
              "added STA profile %u SSID=%s auth=%s\n",
              static_cast<unsigned>(index), clean_ssid.c_str(),
              open_network ? "open" : "password");
    return connect_profiles(index, softap_running_);
}

bool WifiManager::replace_profiles(const WifiProfile *profiles,
                                   size_t count,
                                   bool reconnect_now) {
    if (count > AC_WIFI_PROFILE_MAX) {
        Log::logf(CAT_WIFI, LOG_WARN,
                  "profile replace rejected: count=%u max=%u\n",
                  static_cast<unsigned>(count),
                  static_cast<unsigned>(AC_WIFI_PROFILE_MAX));
        return false;
    }
    if (count > 0 && !profiles) return false;

    WifiProfile cleaned[AC_WIFI_PROFILE_MAX];
    size_t write = 0;
    for (size_t i = 0; i < count; ++i) {
        String ssid = profiles[i].ssid;
        ssid.trim();
        if (!ssid.length()) continue;

        cleaned[write].ssid = ssid;
        cleaned[write].password = profiles[i].password;
        write++;
    }

    for (size_t i = 0; i < AC_WIFI_PROFILE_MAX; ++i) profiles_[i] = {};
    for (size_t i = 0; i < write; ++i) profiles_[i] = cleaned[i];
    profile_count_ = write;
    preferred_profile_index_ = 0;
    sta_configured_ = profile_count_ > 0;
    active_profile_index_ = -1;
    if (sta_configured_) {
        sta_ssid_ = profiles_[0].ssid;
        sta_pass_ = profiles_[0].password;
    } else {
        sta_ssid_ = "";
        sta_pass_ = "";
    }
    save_config();
    Log::logf(CAT_WIFI, LOG_INFO,
              "replaced STA profiles count=%u reconnect=%s\n",
              static_cast<unsigned>(profile_count_),
              reconnect_now ? "yes" : "no");
    return reconnect_now ? connect_profiles(0, softap_running_) : true;
}

bool WifiManager::remove_profile(size_t index) {
    if (index >= profile_count_) return false;
    const String removed_ssid = profiles_[index].ssid;
    for (size_t i = index + 1; i < profile_count_; ++i) {
        profiles_[i - 1] = profiles_[i];
    }
    profile_count_--;
    profiles_[profile_count_] = {};
    sta_configured_ = profile_count_ > 0;
    if (profile_count_ == 0) {
        preferred_profile_index_ = 0;
    } else if (preferred_profile_index_ == index) {
        preferred_profile_index_ = index < profile_count_ ? index : 0;
    } else if (preferred_profile_index_ > index) {
        preferred_profile_index_--;
    }
    save_config(index);
    Log::logf(CAT_WIFI, LOG_INFO,
              "removed STA profile %u SSID=%s remaining=%u\n",
              static_cast<unsigned>(index), removed_ssid.c_str(),
              static_cast<unsigned>(profile_count_));
    return connect_profiles(index < profile_count_ ? index : 0,
                            softap_running_);
}

void WifiManager::clear_sta_config() {
    sta_configured_ = false;
    sta_ssid_ = "";
    sta_pass_ = "";
    profile_count_ = 0;
    preferred_profile_index_ = 0;
    active_profile_index_ = -1;
    for (size_t i = 0; i < AC_WIFI_PROFILE_MAX; ++i) profiles_[i] = {};
    save_config();
    Log::logf(CAT_WIFI, LOG_INFO, "cleared STA profiles\n");
    connect_profiles(0, softap_running_);
}

bool WifiManager::reconnect() {
    stop_wifi();
    consecutive_profile_failures_ = 0;
    if (softap_mode_ == SoftApMode::Forced) {
        start_softap(sta_configured_);
    }
    if (sta_configured_) return start_next_profile(preferred_profile_index_);

    management_reachable_ = start_softap(false);
    return management_reachable_;
}

bool WifiManager::connect_profiles(size_t start_index, bool preserve_softap) {
    cancel_automatic_scan();
    profile_scan_snapshot_valid_ = false;
    reset_scan_candidates();
    consecutive_profile_failures_ = 0;
    const bool keep_softap = preserve_softap && softap_running_;
    if (sta_configured_) return start_next_profile(start_index, keep_softap);

    if (!keep_softap) stop_wifi();
    management_reachable_ = start_softap(false);
    return management_reachable_;
}

IPAddress WifiManager::ip() const {
    if (mode_state_ == WifiModeState::SoftAp ||
        (softap_running_ && WiFi.status() != WL_CONNECTED)) {
        return WiFi.softAPIP();
    }
    return WiFi.localIP();
}

IPAddress WifiManager::gateway() const {
    if (mode_state_ == WifiModeState::SoftAp ||
        (softap_running_ && WiFi.status() != WL_CONNECTED)) {
        return WiFi.softAPIP();
    }
    return WiFi.gatewayIP();
}

IPAddress WifiManager::softap_ip() const {
    return WiFi.softAPIP();
}

int32_t WifiManager::rssi() const {
    if (mode_state_ != WifiModeState::StaConnected &&
        mode_state_ != WifiModeState::StaAssociated &&
        mode_state_ != WifiModeState::StaRoamScanning) {
        return 0;
    }
    return WiFi.RSSI();
}

int32_t WifiManager::channel() const {
    if (mode_state_ != WifiModeState::StaConnected &&
        mode_state_ != WifiModeState::StaAssociated &&
        mode_state_ != WifiModeState::StaRoamScanning) {
        return 0;
    }
    return WiFi.channel();
}

void WifiManager::bssid(char *out, size_t size) const {
    if (!out || size == 0) return;
    out[0] = 0;
    if (mode_state_ != WifiModeState::StaConnected &&
        mode_state_ != WifiModeState::StaAssociated &&
        mode_state_ != WifiModeState::StaRoamScanning) {
        return;
    }
    format_bssid(out, size, WiFi.BSSID());
}

bool WifiManager::copy_bssid(uint8_t out[6]) const {
    if (!out) return false;

    memset(out, 0, 6);
    if (mode_state_ != WifiModeState::StaConnected &&
        mode_state_ != WifiModeState::StaAssociated &&
        mode_state_ != WifiModeState::StaRoamScanning) {
        return false;
    }

    uint8_t *current = WiFi.BSSID();
    if (!current) return false;

    memcpy(out, current, 6);
    return true;
}

uint32_t WifiManager::connect_timeout_remaining_ms() const {
    const int32_t remaining =
        static_cast<int32_t>(connect_deadline_ms_ - millis());
    return remaining > 0 ? static_cast<uint32_t>(remaining) : 0;
}

uint32_t WifiManager::ipv4_timeout_remaining_ms() const {
    const int32_t remaining =
        static_cast<int32_t>(ipv4_deadline_ms_ - millis());
    return remaining > 0 ? static_cast<uint32_t>(remaining) : 0;
}

const char *WifiManager::state_name() const {
    return mode_name();
}

void WifiManager::apply_country_code() {
    if (country_code_.length() < 2) return;
    esp_err_t err = esp_wifi_set_country_code(country_code_.c_str(), true);
    if (err == ESP_OK) {
        Log::logf(CAT_WIFI, LOG_INFO, "country code=%s\n",
                  country_code_.c_str());
    } else {
        Log::logf(CAT_WIFI, LOG_WARN,
                  "country code %s rejected err=%d\n",
                  country_code_.c_str(), static_cast<int>(err));
    }
}

void WifiManager::apply_sta_phy_config() {
#if AC_WIFI_FORCE_STA_HT20
    {
        const esp_err_t err =
            esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
        if (err != ESP_OK) {
            Log::logf(CAT_WIFI, LOG_WARN,
                      "STA HT20 bandwidth config failed err=%d\n",
                      static_cast<int>(err));
        }
    }
#endif

#if AC_WIFI_MAX_TX_POWER_QDBM >= 0
    {
        const esp_err_t err =
            esp_wifi_set_max_tx_power(static_cast<int8_t>(
                AC_WIFI_MAX_TX_POWER_QDBM));
        if (err != ESP_OK) {
            Log::logf(CAT_WIFI, LOG_WARN,
                      "STA max TX power config failed qdbm=%d err=%d\n",
                      static_cast<int>(AC_WIFI_MAX_TX_POWER_QDBM),
                      static_cast<int>(err));
        }
    }
#endif
}

bool WifiManager::sta_has_ipv4() const {
    const IPAddress ip = WiFi.localIP();
    return ip != IPAddress(0, 0, 0, 0);
}

bool WifiManager::sta_associated() const {
    return sta_link_event.load(std::memory_order_relaxed).associated();
}

bool WifiManager::candidate_ip_failed(uint8_t profile_index,
                                      const uint8_t *bssid,
                                      uint32_t now_ms) const {
    if (!bssid) return false;
    for (const IpFailedCandidate &failed : ip_failed_) {
        if (!failed.valid) continue;
        if (failed.profile_index != profile_index) continue;
        if (memcmp(failed.bssid, bssid, 6) != 0) continue;
        if (static_cast<int32_t>(failed.until_ms - now_ms) > 0) {
            return true;
        }
    }
    return false;
}

void WifiManager::remember_successful_profile(size_t profile_index) {
    if (profile_index >= profile_count_) return;
    if (preferred_profile_index_ == profile_index) return;

    preferred_profile_index_ = profile_index;
    Preferences prefs;
    if (!prefs.begin(WIFI_PREF_NS, false)) {
        Log::logf(CAT_WIFI, LOG_WARN,
                  "failed to persist last successful STA profile\n");
        return;
    }
    prefs.putUInt(WIFI_PREF_LAST_GOOD,
                  static_cast<uint32_t>(preferred_profile_index_));
    prefs.end();
    Log::logf(CAT_WIFI, LOG_INFO,
              "last successful STA profile=%u SSID=%s\n",
              static_cast<unsigned>(preferred_profile_index_),
              profiles_[preferred_profile_index_].ssid.c_str());
}

void WifiManager::remember_good_candidate(uint8_t profile_index,
                                          const uint8_t *bssid) {
    if (!bssid) return;
    for (IpFailedCandidate &failed : ip_failed_) {
        if (!failed.valid) continue;
        if (failed.profile_index != profile_index) continue;
        if (memcmp(failed.bssid, bssid, 6) != 0) continue;
        failed.valid = false;
    }
}

void WifiManager::mark_ip_failed_for_current() {
    if (active_profile_index_ < 0) return;
    uint8_t *bssid = WiFi.BSSID();
    if (!bssid) return;
    const uint32_t now_ms = millis();
    const uint32_t until_ms = now_ms + AC_WIFI_IPV4_FAIL_COOLDOWN_MS;
    IpFailedCandidate *slot = nullptr;
    for (IpFailedCandidate &failed : ip_failed_) {
        if (failed.valid &&
            failed.profile_index == static_cast<uint8_t>(active_profile_index_) &&
            memcmp(failed.bssid, bssid, 6) == 0) {
            slot = &failed;
            break;
        }
        if (!failed.valid && !slot) slot = &failed;
    }
    if (!slot) slot = &ip_failed_[0];
    slot->valid = true;
    slot->profile_index = static_cast<uint8_t>(active_profile_index_);
    memcpy(slot->bssid, bssid, 6);
    slot->until_ms = until_ms;
    stats_.ipv4_failed_candidates++;

    char bssid_text[AC_WIFI_BSSID_TEXT_MAX];
    format_bssid(bssid_text, sizeof(bssid_text), bssid);
    Log::logf(CAT_WIFI, LOG_WARN,
              "STA IPv4 timeout SSID=%s BSSID=%s; skipping candidate for %us\n",
              sta_ssid_.c_str(), bssid_text,
              static_cast<unsigned>(AC_WIFI_IPV4_FAIL_COOLDOWN_MS / 1000));
}

void WifiManager::handle_associated_without_ip() {
    const bool lost_ipv4 = sta_ipv4_online_;
    management_reachable_ = softap_running_;
    sta_ipv4_online_ = false;
    if (mode_state_ != WifiModeState::StaAssociated) {
        mode_state_ = WifiModeState::StaAssociated;
        ipv4_deadline_ms_ = millis() + AC_WIFI_IPV4_TIMEOUT_MS;
        char bssid_text[AC_WIFI_BSSID_TEXT_MAX];
        format_bssid(bssid_text, sizeof(bssid_text), WiFi.BSSID());
        Log::logf(CAT_WIFI, lost_ipv4 ? LOG_WARN : LOG_DEBUG,
                  "STA %s SSID=%s BSSID=%s ch=%d rssi=%ld\n",
                  lost_ipv4 ? "lost IPv4" : "associated; waiting for IPv4",
                  sta_ssid_.c_str(), bssid_text, WiFi.channel(),
                  static_cast<long>(WiFi.RSSI()));
        return;
    }

    if (static_cast<int32_t>(millis() - ipv4_deadline_ms_) < 0) return;

    stats_.ipv4_timeouts++;
    mark_ip_failed_for_current();
    stop_sta();
    roam_connect_pending_ = false;
    consecutive_profile_failures_++;
    management_reachable_ = softap_running_;
    if (profile_count_ > 1 &&
        consecutive_profile_failures_ < profile_count_ &&
        active_profile_index_ >= 0 &&
        start_next_profile(static_cast<size_t>(active_profile_index_ + 1),
                           softap_running_)) {
        return;
    }
    enter_softap_fallback();
}

void WifiManager::handle_connected() {
    mode_state_ = WifiModeState::StaConnected;
    management_reachable_ = true;
    sta_ipv4_online_ = true;
    ipv4_deadline_ms_ = 0;
    softap_retry_deadline_ms_ = 0;
    consecutive_profile_failures_ = 0;
    last_disconnect_reason_ = 0;
    low_rssi_count_ = 0;
    last_roam_check_ms_ = millis();
    profile_scan_snapshot_valid_ = false;
    if (roam_connect_pending_) {
        stats_.roam_switches++;
        roam_connect_pending_ = false;
    }
    if (active_profile_index_ >= 0) {
        remember_successful_profile(static_cast<size_t>(active_profile_index_));
        remember_good_candidate(static_cast<uint8_t>(active_profile_index_),
                                WiFi.BSSID());
    }
    stats_.connect_successes++;
    char bssid_text[AC_WIFI_BSSID_TEXT_MAX];
    format_bssid(bssid_text, sizeof(bssid_text), WiFi.BSSID());
    Log::logf(CAT_WIFI, LOG_INFO,
              "STA connected, IP=%s BSSID=%s ch=%d rssi=%ld\n",
              WiFi.localIP().toString().c_str(), bssid_text, WiFi.channel(),
              static_cast<long>(WiFi.RSSI()));
    apply_softap_mode();
}

bool WifiManager::begin_profile_association(
    size_t profile_index, const ScanCandidate *candidate, bool keep_softap,
    bool roaming, const char *reason) {
    if (profile_index >= profile_count_) return false;
    if (candidate && candidate->profile_index != profile_index) return false;

    WifiProfile &profile = profiles_[profile_index];
    if (!profile.ssid.length()) return false;

    // The scan already prepared STA. Roaming replaces an old association;
    // a previous profile timeout may instead have disabled STA entirely.
    const wifi_mode_t mode = WiFi.getMode();
    if (roaming || (mode != WIFI_MODE_STA && mode != WIFI_MODE_APSTA)) {
        prepare_sta_radio(keep_softap, roaming);
    }

    mode_state_ = WifiModeState::StaConnecting;
    management_reachable_ = softap_running_;
    sta_ipv4_online_ = false;
    softap_retry_deadline_ms_ = 0;
    roam_connect_pending_ = roaming;
    ap_select_keep_softap_ = false;
    active_profile_index_ = static_cast<int8_t>(profile_index);
    sta_ssid_ = profile.ssid;
    sta_pass_ = profile.password;
    connect_deadline_ms_ = millis() + AC_WIFI_CONNECT_TIMEOUT_MS;
    ipv4_deadline_ms_ = 0;
    pmf_retry_attempted_ = false;
    last_disconnect_reason_ = 0;
    sta_link_event.store({}, std::memory_order_relaxed);
    stats_.connect_attempts++;

    if (!candidate) {
        Log::logf(CAT_WIFI, LOG_INFO,
                  "connecting to profile %u SSID=%s BSSID=auto reason=%s\n",
                  static_cast<unsigned>(profile_index), profile.ssid.c_str(),
                  reason ? reason : "direct");
        if (!profile.password.length()) {
            WiFi.begin(profile.ssid.c_str());
        } else {
            WiFi.begin(profile.ssid.c_str(), profile.password.c_str());
        }
        return true;
    }

    char bssid_text[AC_WIFI_BSSID_TEXT_MAX];
    format_bssid(bssid_text, sizeof(bssid_text), candidate->bssid);
    Log::logf(CAT_WIFI, LOG_INFO,
              "%s SSID=%s profile=%u BSSID=%s ch=%u rssi=%d\n",
              roaming ? "roaming within" : "connecting to",
              profile.ssid.c_str(),
              static_cast<unsigned>(profile_index), bssid_text,
              static_cast<unsigned>(candidate->channel),
              static_cast<int>(candidate->rssi));
    const char *password = profile.password.length()
                               ? profile.password.c_str()
                               : nullptr;
    WiFi.begin(profile.ssid.c_str(), password, candidate->channel,
               candidate->bssid);
    return true;
}

void WifiManager::enter_softap_fallback() {
    profile_scan_snapshot_valid_ = false;
    if (!start_softap(false)) return;
    if (!sta_configured_ || profile_count_ == 0) {
        softap_retry_deadline_ms_ = 0;
        return;
    }
    softap_retry_deadline_ms_ = millis() + AC_WIFI_SOFTAP_RETRY_MS;
    Log::logf(CAT_WIFI, LOG_INFO,
              "STA retry scheduled from SoftAP in %us\n",
              static_cast<unsigned>(AC_WIFI_SOFTAP_RETRY_MS / 1000));
}

void WifiManager::maybe_retry_softap_sta() {
    if (!softap_running_ || !sta_configured_ || profile_count_ == 0) return;
    if (softap_retry_deadline_ms_ == 0) {
        softap_retry_deadline_ms_ = millis() + AC_WIFI_SOFTAP_RETRY_MS;
        return;
    }
    if (static_cast<int32_t>(millis() - softap_retry_deadline_ms_) < 0) {
        return;
    }

    consecutive_profile_failures_ = 0;
    Log::logf(CAT_WIFI, LOG_INFO,
              "retrying STA profiles from SoftAP\n");
    if (!start_next_profile(preferred_profile_index_, true)) {
        softap_retry_deadline_ms_ = millis() + AC_WIFI_SOFTAP_RETRY_MS;
    }
}

bool WifiManager::start_automatic_scan() {
    cancel_automatic_scan();

    if (manual_scan_active_) {
        esp_wifi_scan_stop();
        WiFi.scanDelete();
        manual_scan_active_ = false;
        manual_scan_completed_ms_ = 0;
    } else {
        WiFi.scanDelete();
    }

    wifi_scan_config_t config = {};
    config.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    config.scan_time.active.max = WIFI_COEX_SCAN_ACTIVE_MAX_MS;
    config.home_chan_dwell_time = WIFI_COEX_SCAN_HOME_DWELL_MS;
    config.coex_background_scan = true;

    automatic_scan_done.store(false, std::memory_order_relaxed);
    automatic_scan_status.store(1, std::memory_order_relaxed);
    automatic_scan_pending.store(true, std::memory_order_release);

    const esp_err_t err = esp_wifi_scan_start(&config, false);
    if (err != ESP_OK) {
        automatic_scan_pending.store(false, std::memory_order_release);
        Log::logf(CAT_WIFI, LOG_DEBUG,
                  "coexistence scan start failed err=%d\n",
                  static_cast<int>(err));
        return false;
    }

    automatic_scan_active_ = true;
    ap_select_deadline_ms_ = millis() + AC_WIFI_CONNECT_TIMEOUT_MS;
    return true;
}

bool WifiManager::automatic_scan_finished(bool &success) {
    success = false;
    if (!automatic_scan_active_) return false;
    if (!automatic_scan_done.exchange(false, std::memory_order_acq_rel)) {
        return false;
    }

    success = automatic_scan_status.load(std::memory_order_relaxed) == 0;
    automatic_scan_pending.store(false, std::memory_order_release);
    automatic_scan_active_ = false;
    return true;
}

void WifiManager::cancel_automatic_scan() {
    if (!automatic_scan_active_) return;

    automatic_scan_pending.store(false, std::memory_order_release);
    automatic_scan_done.store(false, std::memory_order_release);
    automatic_scan_status.store(1, std::memory_order_relaxed);
    esp_wifi_scan_stop();
    esp_wifi_clear_ap_list();
    automatic_scan_active_ = false;
}

void WifiManager::handle_ap_select_scan() {
    bool scan_succeeded = false;
    if (!automatic_scan_finished(scan_succeeded)) {
        if (static_cast<int32_t>(millis() - ap_select_deadline_ms_) < 0) {
            return;
        }

        cancel_automatic_scan();
        reset_scan_candidates();
        profile_scan_snapshot_valid_ = true;
        Log::logf(CAT_WIFI, LOG_WARN,
                  "AP selection scan timed out; using unpinned profile "
                  "connects\n");
        if (active_profile_index_ >= 0) {
            start_profile(static_cast<size_t>(active_profile_index_),
                          ap_select_keep_softap_);
        }
        return;
    }

    const int8_t active_profile = active_profile_index_;
    const bool keep_softap = ap_select_keep_softap_;
    if (active_profile < 0) {
        esp_wifi_clear_ap_list();
        mode_state_ = softap_running_ ? WifiModeState::SoftAp
                                      : WifiModeState::Off;
        return;
    }

    if (!scan_succeeded) {
        reset_scan_candidates();
        esp_wifi_clear_ap_list();
        Log::logf(CAT_WIFI, LOG_WARN,
                  "AP selection scan failed; using unpinned profile "
                  "connects\n");
    } else {
        collect_scan_candidates();
    }

    profile_scan_snapshot_valid_ = true;
    if (start_profile(static_cast<size_t>(active_profile), keep_softap)) return;

    if (start_next_profile(static_cast<size_t>(active_profile + 1),
                           keep_softap)) {
        return;
    }
    enter_softap_fallback();
}

void WifiManager::maybe_start_roam_scan() {
    if (!roaming_enabled() || roaming_suspended_) return;
    if (active_profile_index_ < 0) return;
    if (millis() - last_roam_check_ms_ < AC_WIFI_ROAM_CHECK_INTERVAL_MS) {
        return;
    }

    last_roam_check_ms_ = millis();
    const int32_t current_rssi = WiFi.RSSI();
    if (current_rssi >= AC_WIFI_ROAM_RSSI_THRESHOLD_DBM) {
        low_rssi_count_ = 0;
        return;
    }

    low_rssi_count_++;
    Log::logf(CAT_WIFI, LOG_DEBUG,
              "low RSSI %ld dBm (%u/%u)\n",
              static_cast<long>(current_rssi),
              static_cast<unsigned>(low_rssi_count_),
              static_cast<unsigned>(AC_WIFI_ROAM_CONSECUTIVE_LOW));
    if (low_rssi_count_ < AC_WIFI_ROAM_CONSECUTIVE_LOW) return;

    if (!start_automatic_scan()) {
        low_rssi_count_ = 0;
        return;
    }

    stats_.roam_scans++;
    mode_state_ = WifiModeState::StaRoamScanning;
    Log::logf(CAT_WIFI, LOG_DEBUG,
              "roaming: async scan for better AP\n");
}

int8_t WifiManager::find_profile_by_ssid(const String &ssid) const {
    for (size_t i = 0; i < profile_count_; ++i) {
        if (profiles_[i].ssid == ssid) return static_cast<int8_t>(i);
    }
    return -1;
}

void WifiManager::reset_scan_candidates() {
    scan_candidate_count_ = 0;
    scan_ip_failed_skips_ = 0;
    memset(scan_ip_failed_skips_by_profile_, 0,
           sizeof(scan_ip_failed_skips_by_profile_));
}

void WifiManager::collect_scan_candidates(int8_t profile_filter) {
    reset_scan_candidates();

    uint16_t scan_count = 0;
    if (esp_wifi_scan_get_ap_num(&scan_count) != ESP_OK) {
        esp_wifi_clear_ap_list();
        return;
    }

    const uint32_t now_ms = millis();
    for (uint16_t i = 0; i < scan_count; ++i) {
        wifi_ap_record_t record = {};
        if (esp_wifi_scan_get_ap_record(&record) != ESP_OK) break;

        const String ssid(reinterpret_cast<const char *>(record.ssid));
        const int8_t profile_index = find_profile_by_ssid(ssid);
        if (profile_index < 0) continue;
        if (profile_filter >= 0 && profile_index != profile_filter) continue;
        if (candidate_ip_failed(static_cast<uint8_t>(profile_index),
                                record.bssid, now_ms)) {
            scan_ip_failed_skips_++;
            scan_ip_failed_skips_by_profile_[profile_index]++;
            continue;
        }
        if (scan_candidate_count_ >= AC_WIFI_SCAN_CANDIDATES_MAX) continue;

        ScanCandidate &candidate = scan_candidates_[scan_candidate_count_++];
        candidate.profile_index = static_cast<uint8_t>(profile_index);
        memcpy(candidate.bssid, record.bssid, sizeof(candidate.bssid));
        candidate.channel = record.primary;
        candidate.rssi = record.rssi;
    }
    esp_wifi_clear_ap_list();

    for (size_t i = 0; i < scan_candidate_count_; ++i) {
        for (size_t j = i + 1; j < scan_candidate_count_; ++j) {
            if (scan_candidates_[j].rssi > scan_candidates_[i].rssi) {
                ScanCandidate tmp = scan_candidates_[i];
                scan_candidates_[i] = scan_candidates_[j];
                scan_candidates_[j] = tmp;
            }
        }
    }

    stats_.last_roam_candidates = scan_candidate_count_;
    stats_.last_ip_failed_skips = scan_ip_failed_skips_;
}

const WifiManager::ScanCandidate *WifiManager::best_scan_candidate(
    size_t profile_index) const {
    for (size_t i = 0; i < scan_candidate_count_; ++i) {
        if (scan_candidates_[i].profile_index == profile_index) {
            return &scan_candidates_[i];
        }
    }
    return nullptr;
}

bool WifiManager::start_scan_candidate(size_t candidate_index) {
    if (candidate_index >= scan_candidate_count_) return false;

    const ScanCandidate candidate = scan_candidates_[candidate_index];
    return begin_profile_association(candidate.profile_index, &candidate,
                                     softap_running_, true, nullptr);
}

void WifiManager::handle_roam_scan() {
    bool scan_succeeded = false;
    if (!automatic_scan_finished(scan_succeeded)) {
        if (static_cast<int32_t>(millis() - ap_select_deadline_ms_) < 0) {
            return;
        }
        cancel_automatic_scan();
    }

    // Scan failure recovery
    if (!scan_succeeded) {
        low_rssi_count_ = 0;

        mode_state_ = WifiModeState::StaConnected;
        return;
    }

    // Current association snapshot
    uint8_t current_bssid[6] = {};
    bool have_current_bssid = false;
    int32_t live_current_rssi = 0;
    const int8_t active_profile = active_profile_index_;

    if (sta_associated()) {
        uint8_t *bssid = WiFi.BSSID();

        if (bssid) {
            memcpy(current_bssid, bssid, sizeof(current_bssid));
            have_current_bssid = true;
        }

        live_current_rssi = WiFi.RSSI();
    }

    // Candidate selection
    collect_scan_candidates(active_profile);

    bool should_switch = false;

    if (scan_candidate_count_ > 0 && have_current_bssid &&
        sta_associated()) {
        const ScanCandidate &best = scan_candidates_[0];
        bool current_seen = false;
        int32_t current_scan_rssi = live_current_rssi;

        for (size_t i = 0; i < scan_candidate_count_; ++i) {
            if (memcmp(scan_candidates_[i].bssid, current_bssid,
                       sizeof(current_bssid)) != 0) {
                continue;
            }

            current_scan_rssi = scan_candidates_[i].rssi;
            current_seen = true;
            break;
        }

        if (!current_seen) {
            char current_text[AC_WIFI_BSSID_TEXT_MAX];
            format_bssid(current_text, sizeof(current_text), current_bssid);

            Log::logf(CAT_WIFI, LOG_DEBUG,
                      "roam skipped: current BSSID=%s absent from scan "
                      "candidates=%u live_rssi=%ld\n",
                      current_text,
                      static_cast<unsigned>(scan_candidate_count_),
                      static_cast<long>(live_current_rssi));
        } else if (memcmp(best.bssid, current_bssid,
                          sizeof(current_bssid)) != 0) {
            const int32_t candidate_rssi = best.rssi;

            if (candidate_rssi >
                current_scan_rssi + AC_WIFI_ROAM_HYSTERESIS_DB) {
                should_switch = true;

                char current_text[AC_WIFI_BSSID_TEXT_MAX];
                char bssid_text[AC_WIFI_BSSID_TEXT_MAX];

                format_bssid(current_text, sizeof(current_text),
                             current_bssid);
                format_bssid(bssid_text, sizeof(bssid_text), best.bssid);

                Log::logf(CAT_WIFI, LOG_INFO,
                          "roam candidate BSSID=%s %ld dBm beats "
                          "current BSSID=%s scan=%ld dBm live=%ld dBm "
                          "by >=%ld\n",
                          bssid_text,
                          static_cast<long>(candidate_rssi),
                          current_text,
                          static_cast<long>(current_scan_rssi),
                          static_cast<long>(live_current_rssi),
                          static_cast<long>(AC_WIFI_ROAM_HYSTERESIS_DB));
            }
        }
    }

    // Resume Wi-Fi state machine
    low_rssi_count_ = 0;

    if (should_switch && start_scan_candidate(0)) return;

    // Let poll() handle link loss with its event reason, or wait for IPv4.
    mode_state_ = WifiModeState::StaConnected;
}

void WifiManager::cleanup_manual_scan() {
    if (!manual_scan_active_) return;

    const int16_t result = WiFi.scanComplete();
    if (result == WIFI_SCAN_RUNNING) return;

    if (manual_scan_completed_ms_ == 0) {
        manual_scan_completed_ms_ = millis();
        if (result < 0) {
            Log::logf(CAT_WIFI, LOG_WARN,
                      "manual scan failed rc=%d\n",
                      static_cast<int>(result));
        } else {
            Log::logf(CAT_WIFI, LOG_INFO,
                      "manual scan complete count=%d\n",
                      static_cast<int>(result));
        }
        return;
    }

    if (millis() - manual_scan_completed_ms_ <
        AC_WIFI_MANUAL_SCAN_RESULT_TTL_MS) {
        return;
    }

    WiFi.scanDelete();
    manual_scan_active_ = false;
    manual_scan_completed_ms_ = 0;
}

void WifiManager::handle_connect_timeout() {
    const StaLinkEvent link = sta_link_event.load(std::memory_order_relaxed);
    last_disconnect_reason_ = link.reason;
    stats_.last_disconnect_reason = last_disconnect_reason_;
    if (!pmf_retry_attempted_ && last_disconnect_reason_ == 208) {
        retry_with_pmf_disabled();
        return;
    }

    stats_.connect_failures++;
    roam_connect_pending_ = false;
    consecutive_profile_failures_++;
    Log::logf(CAT_WIFI, LOG_WARN,
              "STA failed for SSID=%s reason=%u\n",
              sta_ssid_.c_str(), static_cast<unsigned>(last_disconnect_reason_));
    stop_sta();
    management_reachable_ = softap_running_;
    sta_ipv4_online_ = false;
    if (profile_count_ > 1 &&
        consecutive_profile_failures_ < profile_count_ &&
        active_profile_index_ >= 0 &&
        start_next_profile(static_cast<size_t>(active_profile_index_ + 1),
                           softap_running_)) {
        return;
    }
    enter_softap_fallback();
}

void WifiManager::retry_with_pmf_disabled() {
    wifi_config_t config = {};
    if (esp_wifi_get_config(WIFI_IF_STA, &config) == ESP_OK) {
        config.sta.pmf_cfg.capable = false;
        config.sta.pmf_cfg.required = false;
        esp_wifi_set_config(WIFI_IF_STA, &config);
    }
    pmf_retry_attempted_ = true;
    stats_.pmf_retries++;
    mode_state_ = WifiModeState::StaPmfRetry;
    connect_deadline_ms_ = millis() + AC_WIFI_PMF_RETRY_TIMEOUT_MS;
    last_disconnect_reason_ = 0;
    sta_link_event.store({}, std::memory_order_relaxed);
    Log::logf(CAT_WIFI, LOG_INFO,
              "reason 208; retrying with PMF disabled\n");
    esp_wifi_disconnect();
    esp_wifi_connect();
}

WifiScanStatus WifiManager::manual_scan_status() {
    if (mode_state_ == WifiModeState::StaRoamScanning) {
        return WifiScanStatus::RoamInProgress;
    }

    if (automatic_scan_active_) return WifiScanStatus::Running;

    if (manual_scan_active_) {
        const int16_t count = WiFi.scanComplete();
        if (count == WIFI_SCAN_RUNNING) {
            return WifiScanStatus::Running;
        }
        if (count < 0) {
            return WifiScanStatus::Failed;
        }
        return WifiScanStatus::Ready;
    }

    if (WiFi.scanComplete() == WIFI_SCAN_RUNNING) {
        return WifiScanStatus::Running;
    }

    return WifiScanStatus::Idle;
}

WifiScanStartResult WifiManager::start_manual_scan() {
    if (mode_state_ == WifiModeState::StaRoamScanning) {
        Log::logf(CAT_WIFI, LOG_DEBUG,
                  "manual scan deferred: roaming scan active\n");
        return WifiScanStartResult::RoamInProgress;
    }

    if (automatic_scan_active_) {
        Log::logf(CAT_WIFI, LOG_DEBUG,
                  "manual scan request ignored: automatic scan active\n");
        return WifiScanStartResult::Running;
    }

    if (WiFi.scanComplete() == WIFI_SCAN_RUNNING) {
        Log::logf(CAT_WIFI, LOG_DEBUG,
                  "manual scan request ignored: scan already running\n");
        return WifiScanStartResult::Running;
    }

    WiFi.scanDelete();
    int16_t rc = WiFi.scanNetworks(true);
    if (rc == WIFI_SCAN_FAILED) {
        Log::logf(CAT_WIFI, LOG_WARN, "manual scan start failed\n");
        return WifiScanStartResult::Failed;
    }

    manual_scan_active_ = true;
    manual_scan_completed_ms_ = 0;
    Log::logf(CAT_WIFI, LOG_INFO, "manual scan started\n");
    return WifiScanStartResult::Started;
}

size_t WifiManager::copy_manual_scan_results(WifiScanNetwork *out,
                                             size_t max) {
    if (!out || !max || !manual_scan_active_) return 0;
    const int16_t count = WiFi.scanComplete();
    if (count < 0 || count == WIFI_SCAN_RUNNING) return 0;

    size_t copied = 0;
    for (int i = 0; i < count && copied < max; ++i) {
        WifiScanNetwork &network = out[copied++];
        network.ssid = WiFi.SSID(i);
        network.rssi = WiFi.RSSI(i);
        network.open = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
    }
    return copied;
}

void WifiManager::clear_manual_scan_results() {
    if (!manual_scan_active_) return;
    WiFi.scanDelete();
    manual_scan_active_ = false;
    manual_scan_completed_ms_ = 0;
}

const char *WifiManager::mode_name() const {
    switch (mode_state_) {
        case WifiModeState::Off: return "off";
        case WifiModeState::StaConnected:
            return softap_running_ ? "sta_ap" : "sta";
        case WifiModeState::StaAssociated:
            return softap_running_ ? "associated_ap" : "associated";
        case WifiModeState::StaConnecting:
            return softap_running_ ? "connecting_ap" : "connecting";
        case WifiModeState::StaApSelecting: return "selecting_ap";
        case WifiModeState::StaPmfRetry: return "pmf_retry";
        case WifiModeState::SoftAp: return "softap";
        case WifiModeState::StaRoamScanning: return "roaming";
        case WifiModeState::Failed: return "failed";
        default: return "?";
    }
}

}  // namespace aircannect
