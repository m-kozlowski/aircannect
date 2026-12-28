#pragma once

#include <stdint.h>

#include "as11_therapy_state.h"

namespace aircannect {

struct ReportWorkSnapshot {
    bool initialized = false;
    bool foreground_active = false;
    bool background_requested = false;
    bool background_active = false;
    bool background_released = false;
    bool post_therapy_settle_pending = false;
};

// Only automatic history work participates. A handoff closes admission to
// both workers until the outgoing report has reached a safe stopping point.
enum class BackgroundTurn : uint8_t { Idle, Reports, DrainingReports, Exports };

struct ActivitySnapshot {
    bool therapy_active = false;
    bool edf_finalization_pending = false;
    bool realtime_stream_active = false;
    bool foreground_report_demand = false;
    bool ota_install_active = false;
    bool manual_update_check_active = false;
    bool export_work_claimed = false;
    BackgroundTurn background_turn = BackgroundTurn::Idle;
    bool storage_low_space = false;
    bool as11_rpc_available = true;
    bool supports_as11_spools = true;
    uint32_t generation = 0;

    bool hold_export_history() const {
        return background_turn == BackgroundTurn::Reports ||
               background_turn == BackgroundTurn::DrainingReports;
    }

    bool hold_report_history() const {
        return background_turn == BackgroundTurn::Exports ||
               background_turn == BackgroundTurn::DrainingReports;
    }
};

struct NetworkSnapshot {
    bool associated = false;
    bool ipv4_ready = false;
    bool management_reachable = false;
    int8_t active_profile = -1;
    uint8_t bssid[6] = {};
    uint32_t generation = 0;
};

struct StorageSnapshot {
    bool mounted = false;
    uint64_t total_bytes = 0;
    uint64_t used_bytes = 0;
    uint16_t queue_used = 0;
    uint16_t queue_capacity = 0;
    uint32_t generation = 0;
};

struct DeviceSnapshot {
    bool ready = false;
    As11TherapyState therapy_state = As11TherapyState::Unknown;
    bool clock_valid = false;
    int64_t clock_offset_ms = 0;
    int32_t timezone_offset_minutes = 0;
    uint32_t generation = 0;
};

}  // namespace aircannect
