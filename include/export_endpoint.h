#pragma once

#include <stddef.h>
#include <stdint.h>
#include <array>

#include "runtime_clock.h"
#include "storage_scan_port.h"

namespace aircannect {

struct ExportConnectionTest;

enum class ExportEndpoint : uint8_t { Smb, SleepHq, Nfs, Aerivue, BreathingRoom };
// Runtime capacity only; endpoint slots are never persisted.
constexpr size_t AC_EXPORT_ENDPOINT_CAPACITY = 8;

struct ExportEndpointOrder {
    std::array<ExportEndpoint, AC_EXPORT_ENDPOINT_CAPACITY> ids = {};
    size_t count = 0;

    const ExportEndpoint *begin() const { return ids.data(); }
    const ExportEndpoint *end() const { return ids.data() + count; }
};

enum class ExportOperation : uint8_t { Check, Sync, Reconcile };
enum class ExportReason : uint8_t {
    Manual, Startup, IdleBackfill, PostTherapy, Maintenance, Oximetry, ConnectionTest,
};
enum class ExportState : uint8_t { Disabled, Idle, Pending, Working, Error, Paused };

inline const char *export_state_name(ExportState state) {
    switch (state) {
        case ExportState::Disabled: return "disabled";
        case ExportState::Idle: return "idle";
        case ExportState::Paused:
        case ExportState::Pending: return "pending";
        case ExportState::Working: return "working";
        case ExportState::Error: return "error";
    }
    return "unknown";
}

enum class ExportPriority : uint8_t { Maintenance, Normal };
enum class ExportScope : uint8_t { Unscoped, OptionalDay, SourceDay };

struct ExportWorkPolicy {
    ExportPriority priority = ExportPriority::Normal;
    bool preemptible = false;
    bool exclusive = true;
};

struct ExportOperationRule {
    ExportOperation operation;
    ExportReason reason;
    ExportScope scope = ExportScope::Unscoped;
    ExportWorkPolicy work = {};
};

struct ExportBackendDefinition {
    ExportEndpoint id;
    const char *name;  // Static console and status identifier.
    const ExportOperationRule *rules;
    size_t rule_count;
    bool sync_confirms_readiness = false;
    uint32_t maintenance_interval_seconds = 0;

    const ExportOperationRule *rule(ExportOperation operation,
                                    ExportReason reason) const {
        for (size_t i = 0; i < rule_count; ++i) {
            if (rules[i].operation == operation && rules[i].reason == reason) {
                return &rules[i];
            }
        }
        return nullptr;
    }

    bool requires_check() const {
        return rule(ExportOperation::Check, ExportReason::Startup) != nullptr;
    }
};

struct ExportRequest {
    ExportEndpoint endpoint = ExportEndpoint::Smb;
    ExportOperation operation = ExportOperation::Sync;
    ExportReason reason = ExportReason::Manual;
    char day[9] = {};
    char oximetry_source[33] = {};
    std::shared_ptr<const StorageScanChildren> session_days = {};
    std::shared_ptr<ExportConnectionTest> test = {};

    bool shares_turn() const {
        return reason == ExportReason::IdleBackfill || reason == ExportReason::Oximetry;
    }

    bool saved_check() const {
        return operation == ExportOperation::Check &&
               (reason == ExportReason::Startup || reason == ExportReason::Manual);
    }

    bool supported(const ExportBackendDefinition &definition) const {
        if (endpoint != definition.id ||
            (reason == ExportReason::ConnectionTest) != bool(test)) return false;

        const auto *rule = definition.rule(operation, reason);
        if (!rule) return false;
        if (rule->scope == ExportScope::SourceDay) return oximetry_source[0] && day[0];
        return !oximetry_source[0] && (!day[0] || rule->scope == ExportScope::OptionalDay);
    }
};

// Scheduling facts only. Protocol progress and errors stay in engine status.
struct ExportEndpointStatus {
    const ExportBackendDefinition *definition = nullptr;
    ExportState state = ExportState::Disabled;
    bool configured = false;
    bool network_available = false;
    bool pending = false;
    bool shares_turn = false;
    bool can_check_pending = false;
    bool durable_state_pending = false;
    uint32_t retry_due_ms = 0;
    uint32_t oximetry_generation = 0; // Zero while supplemental imports are off.
    bool prefer_oximetry_bin = false;
    uint32_t oximetry_deadline = 0;
    uint32_t config_generation = 0;
    uint32_t ready_generation = 0;

    ExportWorkPolicy work;
    bool maintenance_pending = false;
    uint64_t last_maintenance_epoch = 0;

    bool check_succeeded() const {
        return config_generation != 0 && ready_generation == config_generation;
    }

    bool backfill_ready() const {
        return definition && (!definition->requires_check() || check_succeeded());
    }

    ExportScope oximetry_scope() const {
        if (!configured || !definition) return ExportScope::Unscoped;

        const auto *rule = definition->rule(ExportOperation::Sync, ExportReason::Oximetry);
        if (!rule || (rule->scope == ExportScope::OptionalDay && !oximetry_generation))
            return ExportScope::Unscoped;
        return rule->scope;
    }

    bool can_preempt(ExportWorkPolicy incoming) const {
        return !durable_state_pending && work.preemptible &&
               incoming.priority > work.priority;
    }

    bool admits_while_busy(const ExportRequest &request) const {
        if (!shares_turn || !definition) return false;
        if (definition->id == request.endpoint) return can_check_pending && request.saved_check();
        return request.shares_turn() || request.saved_check();
    }

    bool executing() const {
        return durable_state_pending || state == ExportState::Working;
    }

    bool awaiting() const { return pending || state == ExportState::Pending; }
    bool history_ready(uint32_t now_ms) const {
        return shares_turn && configured && network_available &&
               (executing() || awaiting() || millis_deadline_reached(now_ms, retry_due_ms));
    }

    bool active() const { return executing() || (awaiting() && network_available); }
    bool busy() const { return executing() || pending; }
    bool ready() const { return state == ExportState::Idle && !pending; }
};

}  // namespace aircannect
