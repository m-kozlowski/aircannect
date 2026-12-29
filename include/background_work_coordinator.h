#pragma once

#include <stdint.h>
#include <memory>
#include <mutex>

#include "export_task.h"
#include "large_object.h"
#include "report_source_change.h"
#include "runtime_snapshots.h"

namespace aircannect {

// Coordinates report and export work. The workers own their safe stopping
// points. ExportTask also selects the destination within the export turn.
class BackgroundWorkCoordinator {
public:
    using SessionDays = std::shared_ptr<const StorageScanChildren>;

    // lifecycle
    void begin(ExportTask &task);

    // scheduling policy
    void poll(const ReportWorkSnapshot &report,
              const ActivitySnapshot &activity,
              uint32_t now_ms,
              const SessionDays &session_days = {});
    BackgroundTurn turn() const { return turn_; }
    bool endpoint_work_claimed() const;
    bool post_therapy_pending() const;
    ExportTaskControlSnapshot status_snapshot() const {
        return status_snapshot_;
    }
    bool endpoint_status_snapshot(ExportStatusSnapshot &out) const;
    StorageSyncStatus file_status(ExportEndpoint endpoint) const;
    ExportSleepHqStatusSnapshot sleephq_snapshot() const;
    CloudSyncStatus cloud_status(ExportEndpoint endpoint) const;

    // external requests
    static const char *reconcile_block_reason();
    bool request(const ExportRequest &request, const char **error = nullptr);
    bool request_sync();
    void storage_returned();
    void oximetry_published(const ReportOximetryChange &change, const OximetryPublicationDays &days);

private:
    struct PostTherapyState {
        bool state_initialized = false;
        bool last_therapy_active = false;
        bool cancel_pending = false;
        uint32_t report_settle_due_ms = 0;
        uint32_t report_settle_deadline_ms = 0;
    };

    struct EndpointSchedule {
        using Days = OximetryPublicationDays;

        Days *reserve_publications(ExportScope scope);

        uint32_t config_generation = 0;
        uint32_t check_requested_generation = 0;
        uint32_t backfill_queued_generation = 0;
        bool post_therapy_pending = false;
        uint32_t post_therapy_due_ms = 0;
        bool manual_pending = false;
        uint32_t maintenance_due_ms = 0;
        bool maintenance_queued = false;

        uint32_t oximetry_generation = 0;
        std::unique_ptr<Days, decltype(&LargeObject::destroy<Days>)>
            publications{nullptr, &LargeObject::destroy<Days>};
    };

    // task snapshots and requests
    static uint32_t due_after(uint32_t now_ms, uint32_t delay_ms);
    ExportTaskControlSnapshot control_snapshot() const;
    EndpointSchedule &schedule(ExportEndpoint id);
    const EndpointSchedule &schedule(ExportEndpoint id) const;
    void record_request(const ExportRequest &request,
                        const ExportEndpointStatus &status);

    // shared background time
    void poll_turn(const ReportWorkSnapshot &report,
                   const ActivitySnapshot &activity,
                   const ExportTaskControlSnapshot &status,
                   uint32_t now_ms);

    // post-therapy sequence
    void poll_post_therapy(const ReportWorkSnapshot &report,
                           const SessionDays &session_days,
                           bool stream_activity_active,
                           bool therapy_active,
                           const ExportTaskControlSnapshot &status,
                           uint32_t now_ms);
    void reset_post_therapy_after_running();
    void arm_post_therapy_after_stop(uint32_t now_ms);
    void maybe_finish_report_settle(const ReportWorkSnapshot &report,
                                    bool stream_activity_active,
                                    uint32_t now_ms);
    void queue_post_therapy(const SessionDays &session_days, bool stream_activity_active,
                            const ExportTaskControlSnapshot &status,
                            uint32_t now_ms);
    void defer_idle_work(const ExportTaskControlSnapshot &status,
                         uint32_t until_ms);

    // startup and idle backfill
    bool startup_idle_work_allowed(uint32_t now_ms);
    bool check_settled(ExportEndpoint endpoint,
                       const ExportTaskControlSnapshot &status) const;
    void queue_startup_checks(const ExportTaskControlSnapshot &status);
    void distribute_publications(const ExportTaskControlSnapshot &status);
    void poll_idle_backfill(
        const ReportWorkSnapshot &report,
        const ActivitySnapshot &activity,
        const ExportTaskControlSnapshot &task_status,
        uint32_t now_ms);
    bool idle_backfill_pending(
        const ExportTaskControlSnapshot &task_status) const;

    // manual all-endpoint sync
    void poll_manual_sync(const ExportTaskControlSnapshot &task_status);

    // preemptible endpoint maintenance
    void poll_maintenance(const ReportWorkSnapshot &report,
                          const ActivitySnapshot &activity,
                          const ExportTaskControlSnapshot &status,
                          uint32_t now_ms);

    // export task command/status port
    ExportTask *task_ = nullptr;

    // One budget across all destinations, including changes of destination.
    BackgroundTurn turn_ = BackgroundTurn::Idle;
    uint32_t turn_deadline_ms_ = 0;

    // export schedules
    PostTherapyState post_therapy_;
    std::array<EndpointSchedule, AC_EXPORT_ENDPOINT_CAPACITY> endpoints_;
    bool startup_idle_grace_complete_ = false;
    uint32_t idle_backfill_due_ms_ = 0;
    ReportOximetryChange oximetry_inbox_;
    OximetryPublicationDays publication_inbox_;
    std::mutex oximetry_mutex_;
    std::atomic<bool> oximetry_changed_{false};
    ExportTaskControlSnapshot status_snapshot_;
};

}  // namespace aircannect
