#include "export_backends.h"

#include <type_traits>

#include "cloud_sync_engine.h"
#include "board_report.h"
#include "sleephq_sync_engine.h"
#include "storage_sync_engine.h"

namespace aircannect {

namespace {

constexpr ExportOperationRule TEST_CONNECTION{ExportOperation::Check, ExportReason::ConnectionTest};
constexpr ExportOperationRule STARTUP_CHECK{ExportOperation::Check, ExportReason::Startup};
constexpr ExportOperationRule MANUAL_CHECK{ExportOperation::Check, ExportReason::Manual};
constexpr ExportOperationRule MANUAL_IMPORT{
    ExportOperation::Sync, ExportReason::Manual, ExportScope::OptionalDay};
constexpr ExportOperationRule IDLE_BACKFILL{ExportOperation::Sync, ExportReason::IdleBackfill};
constexpr ExportOperationRule POST_THERAPY{ExportOperation::Sync, ExportReason::PostTherapy};

constexpr ExportOperationRule FILE_RULES[] = {
    TEST_CONNECTION,
    {ExportOperation::Sync, ExportReason::Oximetry, ExportScope::SourceDay},
    STARTUP_CHECK,
    MANUAL_CHECK,
    {ExportOperation::Sync, ExportReason::Manual},
    IDLE_BACKFILL, POST_THERAPY,
    {ExportOperation::Reconcile, ExportReason::Manual},
    {ExportOperation::Reconcile, ExportReason::Maintenance, ExportScope::Unscoped,
     {ExportPriority::Maintenance, true, true}},
};

constexpr ExportOperationRule IMPORT_RULES[] = {
    TEST_CONNECTION, STARTUP_CHECK, MANUAL_CHECK,
    MANUAL_IMPORT, IDLE_BACKFILL, POST_THERAPY,
    {ExportOperation::Sync, ExportReason::Oximetry, ExportScope::OptionalDay},
};

bool request_engine(StorageSyncEngine &engine, const ExportRequest &request) {
    switch (request.operation) {
        case ExportOperation::Check:
            return request.reason == ExportReason::Startup
                ? engine.request_startup_check()
                : engine.request_manual_check();
        case ExportOperation::Reconcile:
            return request.reason == ExportReason::Maintenance
                ? engine.request_scheduled_reconcile()
                : engine.request_manual_reconcile();
        case ExportOperation::Sync:
            if (request.reason == ExportReason::PostTherapy) {
                return engine.request_post_therapy_sync(request.session_days);
            }
            if (request.reason == ExportReason::Oximetry) {
                return engine.request_idle_backfill(request.oximetry_source, request.day);
            }
            if (request.reason == ExportReason::IdleBackfill) {
                return engine.request_idle_backfill();
            }
            return engine.request_manual_sync();
    }
    return false;
}

bool request_engine(SleepHqSyncEngine &engine, const ExportRequest &request) {
    if (request.reason == ExportReason::Oximetry)
        return engine.request_oximetry(request.day[0] ? request.day : nullptr);
    if (request.operation == ExportOperation::Check) {
        return engine.request_check(request.reason == ExportReason::Startup
                                        ? "startup_check" : "manual");
    }
    if (request.reason == ExportReason::PostTherapy) {
        return engine.request_post_therapy_sync(request.session_days);
    }
    if (request.day[0]) return engine.request_sync_day(request.day, "manual_day");

    return engine.request_sync(request.reason);
}

bool request_engine(CloudSyncEngine &engine, const ExportRequest &request) {
    return request.operation == ExportOperation::Check
        ? engine.request_check() : engine.request_sync(request);
}

void cancel_engine(StorageSyncEngine &engine, ExportReason reason) {
    if (reason == ExportReason::PostTherapy) engine.cancel_post_therapy_sync();
    if (reason == ExportReason::Maintenance) engine.cancel_scheduled_reconcile();
}

void cancel_engine(SleepHqSyncEngine &engine, ExportReason reason) {
    if (reason == ExportReason::PostTherapy) engine.cancel_post_therapy_sync();
}

void cancel_engine(CloudSyncEngine &engine, ExportReason reason) {
    if (reason == ExportReason::PostTherapy) engine.cancel_automatic_sync();
}

template <typename Status>
ExportEndpointStatus common_status(const Status &source) {
    ExportEndpointStatus out;
    out.state = source.state;
    out.configured = source.configured;
    out.network_available = source.network_available;
    out.pending = source.pending;
    out.shares_turn = source.shares_turn;
    out.retry_due_ms = source.retry_due_ms;
    out.config_generation = source.config_generation;
    return out;
}

ExportEndpointStatus engine_status(StorageSyncEngine &engine) {
    const auto source = engine.runtime_status();
    auto out = common_status(source);
    out.configured = source.enabled && source.configured;
    out.durable_state_pending = source.durable_state_pending;
    out.ready_generation = source.completed_sequence ? source.config_generation : 0;
    out.maintenance_pending = source.scheduled_reconcile;
    out.last_maintenance_epoch = source.last_reconcile_epoch;
    return out;
}

template <typename Status>
ExportEndpointStatus import_status(const Status &source) {
    auto out = common_status(source);
    out.ready_generation = source.completed_check_generation;
    out.oximetry_generation = source.oximetry_generation;
    out.prefer_oximetry_bin = source.prefer_oximetry_bin;
    out.oximetry_deadline = source.oximetry_deadline;
    return out;
}

ExportEndpointStatus engine_status(SleepHqSyncEngine &engine) {
    return import_status(engine.runtime_status());
}

ExportEndpointStatus engine_status(CloudSyncEngine &engine) {
    const auto &source = engine.status();
    auto out = import_status(source);
    // Both import clients can retain an unstarted batch across a check.
    out.can_check_pending = source.state == ExportState::Pending;
    out.durable_state_pending = source.durable_state_pending;
    return out;
}

void defer_engine(StorageSyncEngine &engine, uint32_t until_ms) {
    engine.defer_idle_work_until(until_ms);
}

void defer_engine(SleepHqSyncEngine &, uint32_t) {}
void defer_engine(CloudSyncEngine &, uint32_t) {}

template <typename Engine>
const ExportBackend::Operations &operations() {
    static const ExportBackend::Operations ops = {
        [](void *e, const ExportRequest &r) {
            return request_engine(*static_cast<Engine *>(e), r);
        },
        [](void *e, bool yield_turn) { return static_cast<Engine *>(e)->step(yield_turn); },
        [](void *e) { return engine_status(*static_cast<Engine *>(e)); },
        [](void *e) { return static_cast<Engine *>(e)->release_media(); },
        [](void *e, ExportReason r) {
            cancel_engine(*static_cast<Engine *>(e), r);
        },
        [](void *e, bool v) {
            static_cast<Engine *>(e)->set_network_available(v);
        },
        [](void *e, const char *reason) {
            auto &engine = *static_cast<Engine *>(e);
            if constexpr (std::is_same_v<Engine, CloudSyncEngine>) engine.set_runtime_block(reason);
            else engine.set_runtime_blocked(reason != nullptr);
        },
        [](void *e, uint32_t until_ms) {
            defer_engine(*static_cast<Engine *>(e), until_ms);
        },
        [](void *e, ExportConnectionTest &test) {
            return static_cast<Engine *>(e)->test_connection(test);
        },
    };
    return ops;
}

}  // namespace

ExportBackendDefinition file_export_definition(ExportEndpoint id, const char *name) {
    return {id, name, FILE_RULES, std::size(FILE_RULES), true,
            AC_EXPORT_FULL_RECONCILE_INTERVAL_SECONDS};
}

const ExportBackendDefinition SMB_EXPORT_DEFINITION =
    file_export_definition(ExportEndpoint::Smb, "smb");
const ExportBackendDefinition NFS_EXPORT_DEFINITION =
    file_export_definition(ExportEndpoint::Nfs, "nfs");

const ExportBackendDefinition SLEEPHQ_EXPORT_DEFINITION = {
    ExportEndpoint::SleepHq, "sleephq", IMPORT_RULES, std::size(IMPORT_RULES),
};

const ExportBackendDefinition AERIVUE_EXPORT_DEFINITION = {
    ExportEndpoint::Aerivue, "aerivue", IMPORT_RULES, std::size(IMPORT_RULES),
};

const ExportBackendDefinition BREATHINGROOM_EXPORT_DEFINITION = {
    ExportEndpoint::BreathingRoom, "breathingroom", IMPORT_RULES, std::size(IMPORT_RULES),
};

ExportBackend make_export_backend(StorageSyncEngine &engine,
                                  const ExportBackendDefinition &definition) {
    return {&engine, definition, operations<StorageSyncEngine>()};
}

ExportBackend make_export_backend(SleepHqSyncEngine &engine) {
    return {&engine, SLEEPHQ_EXPORT_DEFINITION, operations<SleepHqSyncEngine>()};
}

ExportBackend make_export_backend(CloudSyncEngine &engine, const ExportBackendDefinition &definition) {
    return {&engine, definition, operations<CloudSyncEngine>()};
}

}  // namespace aircannect
