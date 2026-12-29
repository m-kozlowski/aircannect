#include "background_work_coordinator.h"

#include "board_report.h"
#include "debug_log.h"
#include "runtime_clock.h"
#include "storage_export_plan.h"
#include "string_util.h"

namespace aircannect {

uint32_t BackgroundWorkCoordinator::due_after(uint32_t now_ms, uint32_t delay_ms) {
    return nonzero_millis(now_ms + delay_ms);
}

void BackgroundWorkCoordinator::begin(ExportTask &task) {
    task_ = &task;
}

ExportTaskControlSnapshot BackgroundWorkCoordinator::control_snapshot() const {
    return task_ ? task_->control_snapshot() : ExportTaskControlSnapshot();
}

bool BackgroundWorkCoordinator::endpoint_status_snapshot(ExportStatusSnapshot &out) const {
    return task_ && task_->status_snapshot(out);
}

StorageSyncStatus BackgroundWorkCoordinator::file_status(ExportEndpoint endpoint) const {
    return task_ ? task_->file_status(endpoint) : StorageSyncStatus();
}

ExportSleepHqStatusSnapshot BackgroundWorkCoordinator::sleephq_snapshot() const {
    return task_ ? task_->sleephq_status()
                 : ExportSleepHqStatusSnapshot();
}

CloudSyncStatus BackgroundWorkCoordinator::cloud_status(ExportEndpoint endpoint) const {
    return task_ ? task_->cloud_status(endpoint) : CloudSyncStatus();
}

BackgroundWorkCoordinator::EndpointSchedule &BackgroundWorkCoordinator::schedule(ExportEndpoint id) {
    return endpoints_[static_cast<size_t>(id)];
}

const BackgroundWorkCoordinator::EndpointSchedule &BackgroundWorkCoordinator::schedule(
    ExportEndpoint id) const {
    return endpoints_[static_cast<size_t>(id)];
}

bool BackgroundWorkCoordinator::check_settled(
    ExportEndpoint id, const ExportTaskControlSnapshot &status) const {
    const auto &current = status.endpoint(id);
    if (!current.configured || !current.definition->requires_check()) return true;
    if (current.check_succeeded()) return true;

    // A failed attempt releases ordering, but never authorizes backfill.
    // The engine retains its retry even when USB resets startup requests.
    const bool requested = schedule(id).check_requested_generation == current.config_generation;
    return current.config_generation != 0 && (requested || current.retry_due_ms) &&
           !status.command_pending && !current.busy() &&
           current.state == ExportState::Error;
}

bool BackgroundWorkCoordinator::endpoint_work_claimed() const {
    if (!task_) return false;
    if (task_->endpoint_work_claimed()) return true;

    const auto status = control_snapshot();
    for (const auto id : status.order) {
        if (schedule(id).check_requested_generation != 0 &&
            !check_settled(id, status)) return true;
    }
    return false;
}

void BackgroundWorkCoordinator::record_request(
    const ExportRequest &work, const ExportEndpointStatus &status) {
    auto &state = schedule(work.endpoint);
    if (work.reason == ExportReason::PostTherapy) {
        state.backfill_queued_generation = 0;
        return;
    }

    const bool full_sync = work.operation != ExportOperation::Check &&
                           work.reason != ExportReason::Maintenance && work.reason != ExportReason::Oximetry &&
                           !work.day[0];

    if (work.operation == ExportOperation::Check ||
        (full_sync && status.definition->sync_confirms_readiness)) {
        state.check_requested_generation = status.config_generation;
    }
    if (full_sync) state.backfill_queued_generation = status.config_generation;
}

const char *BackgroundWorkCoordinator::reconcile_block_reason() {
    return storage_export_current_epoch_seconds_or_zero() ? nullptr : "clock_not_synchronized";
}

bool BackgroundWorkCoordinator::request(const ExportRequest &work, const char **error) {
    if (error) *error = nullptr;
    if (work.operation == ExportOperation::Reconcile) {
        if (const char *reason = reconcile_block_reason()) {
            if (error) *error = reason;
            return false;
        }
    }

    if (!task_) return false;

    const auto current = control_snapshot();
    const ExportBackendDefinition *definition = nullptr;
    for (const auto id : current.order) {
        if (id == work.endpoint) definition = current.endpoint(id).definition;
    }
    if (!definition || !work.supported(*definition)) return false;

    if (!work.test && !current.endpoint(work.endpoint).configured) {
        if (error) *error = "export_not_configured";
        return false;
    }

    if (work.test && (!current.network_ready || current.busy || current.runtime_blocked)) {
        if (error) *error = current.network_ready ? "export_busy" : "network_unavailable";
        return false;
    }

    const auto *rule = definition->rule(work.operation, work.reason);
    if (!current.accepts(rule->work) || !task_->request(work)) return false;

    if (work.operation != ExportOperation::Check) {
        record_request(work, current.endpoint(work.endpoint));
    }
    return true;
}

bool BackgroundWorkCoordinator::request_sync() {
    if (!task_) return false;
    for (const auto &state : endpoints_) {
        if (state.manual_pending) return false;
    }

    const auto current = control_snapshot();
    bool queued = false;
    for (const auto id : current.order) {
        const auto &endpoint = current.endpoint(id);
        if (!endpoint.configured ||
            !endpoint.definition->rule(ExportOperation::Sync, ExportReason::Manual)) {
            continue;
        }

        if (!queued) {
            if (!request({id, ExportOperation::Sync, ExportReason::Manual})) return false;
            queued = true;
        } else {
            schedule(id).manual_pending = true;
        }
    }
    return queued;
}

void BackgroundWorkCoordinator::defer_idle_work(
    const ExportTaskControlSnapshot &status, uint32_t until_ms) {
    for (const auto id : status.order) task_->defer_idle_until(id, until_ms);
}

void BackgroundWorkCoordinator::poll(
    const ReportWorkSnapshot &report, const ActivitySnapshot &activity,
    uint32_t now_ms, const SessionDays &session_days) {
    if (!task_) return;

    const auto status = task_->control_snapshot();
    if (!status.order.count) return;
    status_snapshot_ = status;

    for (const auto id : status.order) {
        const auto &current = status.endpoint(id);
        auto &state = schedule(id);
        if (state.config_generation != current.config_generation) {
            if (state.config_generation || !current.configured) state = {};
            state.config_generation = current.config_generation;
        }

        // Supplemental imports can be turned off without changing the account.
        if (state.publications && current.oximetry_scope() == ExportScope::Unscoped)
            state.publications.reset();
    }

    distribute_publications(status);
    poll_post_therapy(report, session_days,
                      activity.realtime_stream_active || activity.edf_finalization_pending,
                      activity.therapy_active, status, now_ms);
    poll_manual_sync(status);
    poll_turn(report, activity, status, now_ms);
    poll_maintenance(report, activity, status, now_ms);

    for (const auto active : status.order) {
        const auto &work = status.endpoint(active);
        if (!work.executing() || work.shares_turn) continue;

        for (const auto other : status.order) {
            if (other != active &&
                (work.work.exclusive || status.endpoint(other).work.exclusive)) {
                task_->defer_idle_until(
                    other, due_after(now_ms, AC_EXPORT_TASK_BUSY_RECHECK_MS));
            }
        }
    }

    const bool startup_idle =
        startup_idle_work_allowed(now_ms) && !report.foreground_active &&
        !activity.therapy_active && !activity.realtime_stream_active &&
        !activity.ota_install_active;

    if (startup_idle) queue_startup_checks(status);
    poll_idle_backfill(report, activity, status, now_ms);
}

void BackgroundWorkCoordinator::poll_turn(
    const ReportWorkSnapshot &report, const ActivitySnapshot &activity,
    const ExportTaskControlSnapshot &status, uint32_t now_ms) {
    if (activity.therapy_active || activity.edf_finalization_pending ||
        activity.ota_install_active || post_therapy_pending()) {
        turn_ = BackgroundTurn::Idle;
        turn_deadline_ms_ = 0;
        return;
    }

    // A foreground request may interrupt either worker. Keep the existing
    // deadline so repeated requests cannot renew the same background turn.
    if (!report.initialized || report.foreground_active || activity.realtime_stream_active ||
        activity.manual_update_check_active) return;

    bool exports = false;
    for (const auto id : status.order) {
        if (status.endpoint(id).history_ready(now_ms)) {
            exports = true;
            break;
        }
    }

    const bool reports = report.background_requested || report.background_active;
    const bool expired = millis_deadline_reached(now_ms, turn_deadline_ms_);
    BackgroundTurn next = turn_;
    if (!reports) {
        next = exports ? BackgroundTurn::Exports : BackgroundTurn::Idle;
    } else if (!exports) {
        next = BackgroundTurn::Reports;
    } else if (turn_ == BackgroundTurn::DrainingReports) {
        if (report.background_released) next = BackgroundTurn::Exports;
    } else if (turn_ == BackgroundTurn::Reports) {
        if (expired) next = BackgroundTurn::DrainingReports;
    } else if (turn_ == BackgroundTurn::Idle) {
        next = task_->endpoint_work_claimed() ? BackgroundTurn::Exports : BackgroundTurn::Reports;
    } else if (expired) {
        next = BackgroundTurn::Reports;
    }

    if (next != turn_) {
        turn_ = next;
        turn_deadline_ms_ = 0;
    }

    // A file transfer can outlast the deadline. The report's budget starts
    // only after the worker has released its connection and durable writes.
    if (!turn_deadline_ms_ && (turn_ == BackgroundTurn::Exports ||
        (turn_ == BackgroundTurn::Reports && !task_->endpoint_work_claimed()))) {
        turn_deadline_ms_ = due_after(now_ms, AC_BACKGROUND_TURN_MS);
    }
}

void BackgroundWorkCoordinator::poll_manual_sync(const ExportTaskControlSnapshot &status) {
    if (status.command_pending || status.busy) return;

    for (const auto id : status.order) {
        auto &state = schedule(id);
        if (!state.manual_pending) continue;
        if (!status.endpoint(id).configured) {
            state.manual_pending = false;
            continue;
        }

        if (request({id, ExportOperation::Sync, ExportReason::Manual})) {
            state.manual_pending = false;
        }
        return;
    }
}

void BackgroundWorkCoordinator::poll_post_therapy(
    const ReportWorkSnapshot &report, const SessionDays &session_days,
    bool stream_activity_active, bool therapy_active, const ExportTaskControlSnapshot &status, uint32_t now_ms) {
    if (!post_therapy_.state_initialized) {
        post_therapy_.last_therapy_active = therapy_active;
        post_therapy_.state_initialized = true;
    }
    if (therapy_active && !post_therapy_.last_therapy_active) {
        post_therapy_.cancel_pending = true;
    }

    if (post_therapy_.cancel_pending) {
        std::optional<ExportRequest> withdrawn;
        post_therapy_.cancel_pending = !task_->cancel_post_therapy(withdrawn);

        // The next file backfill includes recordings. Cloud imports have
        // their own schedule, separate from CPAP backfill.
        if (withdrawn && withdrawn->reason == ExportReason::Oximetry &&
            status.endpoint(withdrawn->endpoint).oximetry_scope() == ExportScope::OptionalDay) {
            auto *days = schedule(withdrawn->endpoint).reserve_publications(ExportScope::OptionalDay);
            if (days) days->add_day(withdrawn->day);
        }
    }

    if (therapy_active) {
        reset_post_therapy_after_running();
        post_therapy_.last_therapy_active = true;
        return;
    }
    if (post_therapy_.cancel_pending) return;

    if (post_therapy_.last_therapy_active) arm_post_therapy_after_stop(now_ms);

    maybe_finish_report_settle(report, stream_activity_active, now_ms);
    queue_post_therapy(session_days, stream_activity_active, status, now_ms);
    post_therapy_.last_therapy_active = false;
}

void BackgroundWorkCoordinator::reset_post_therapy_after_running() {
    post_therapy_.report_settle_due_ms = 0;
    post_therapy_.report_settle_deadline_ms = 0;
    for (auto &state : endpoints_) {
        state.post_therapy_pending = false;
        state.post_therapy_due_ms = 0;
    }
}

void BackgroundWorkCoordinator::arm_post_therapy_after_stop(uint32_t now_ms) {
    const auto status = control_snapshot();
    bool pending = false;
    for (const auto id : status.order) {
        const auto &endpoint = status.endpoint(id);
        auto &state = schedule(id);
        state.post_therapy_pending = endpoint.configured &&
            endpoint.definition->rule(ExportOperation::Sync, ExportReason::PostTherapy);
        state.post_therapy_due_ms = 0;
        pending = pending || state.post_therapy_pending;
    }

    post_therapy_.report_settle_due_ms =
        pending ? due_after(now_ms, AC_REPORT_POST_THERAPY_SUMMARY_DELAY_MS) : 0;
    post_therapy_.report_settle_deadline_ms =
        pending ? due_after(now_ms, AC_EXPORT_POST_THERAPY_SETTLE_MAX_WAIT_MS) : 0;

    if (pending) defer_idle_work(status, post_therapy_.report_settle_due_ms);
}

void BackgroundWorkCoordinator::maybe_finish_report_settle(
    const ReportWorkSnapshot &report, bool stream_activity_active, uint32_t now_ms) {
    if (post_therapy_.report_settle_due_ms == 0 ||
        static_cast<int32_t>(now_ms - post_therapy_.report_settle_due_ms) < 0) {
        return;
    }

    const bool deadline_reached = post_therapy_.report_settle_deadline_ms != 0 &&
        static_cast<int32_t>(now_ms - post_therapy_.report_settle_deadline_ms) >= 0;

    if (stream_activity_active || (report.post_therapy_settle_pending && !deadline_reached)) {
        defer_idle_work(control_snapshot(), due_after(now_ms, AC_EXPORT_TASK_BUSY_RECHECK_MS));
        return;
    }

    if (report.post_therapy_settle_pending) {
        Log::logf(CAT_EXPORT, LOG_WARN,
                  "post-therapy exports proceeding after report wait\n");
    }

    post_therapy_.report_settle_due_ms = 0;
    post_therapy_.report_settle_deadline_ms = 0;
}

void BackgroundWorkCoordinator::queue_post_therapy(
    const SessionDays &session_days, bool stream_activity_active,
    const ExportTaskControlSnapshot &status, uint32_t now_ms) {
    if (post_therapy_.report_settle_due_ms != 0) return;

    bool previous_active = false;
    for (const auto id : status.order) {
        auto &state = schedule(id);
        if (state.post_therapy_pending) {
            if (stream_activity_active || previous_active) {
                state.post_therapy_due_ms = 0;
                task_->defer_idle_until(id, due_after(now_ms, AC_EXPORT_ACTIVITY_GRACE_MS));
            } else if (state.post_therapy_due_ms == 0) {
                state.post_therapy_due_ms = due_after(now_ms, AC_EXPORT_ACTIVITY_GRACE_MS);
                task_->defer_idle_until(id, state.post_therapy_due_ms);
            } else if (static_cast<int32_t>(now_ms - state.post_therapy_due_ms) >= 0) {
                const auto current = control_snapshot();
                ExportRequest work{id, ExportOperation::Sync, ExportReason::PostTherapy};
                const auto &endpoint = current.endpoint(id);
                work.session_days = session_days;

                if (task_->request(work)) {
                    record_request(work, endpoint);
                    state.post_therapy_pending = false;
                    state.post_therapy_due_ms = 0;
                } else {
                    state.post_therapy_due_ms = due_after(now_ms, AC_EXPORT_TASK_BUSY_RECHECK_MS);
                }
            }
        }

        previous_active = previous_active || state.post_therapy_pending ||
                          status.endpoint(id).active();
    }
}

bool BackgroundWorkCoordinator::post_therapy_pending() const {
    if (post_therapy_.report_settle_due_ms != 0) return true;
    for (const auto &state : endpoints_) {
        if (state.post_therapy_pending) return true;
    }
    return false;
}

bool BackgroundWorkCoordinator::startup_idle_work_allowed(uint32_t now_ms) {
    if (startup_idle_grace_complete_) return true;
    if (static_cast<int32_t>(now_ms - AC_RUNTIME_STARTUP_IDLE_GRACE_MS) < 0) return false;

    startup_idle_grace_complete_ = true;
    return true;
}

void BackgroundWorkCoordinator::queue_startup_checks(const ExportTaskControlSnapshot &status) {
    if (!status.network_ready) return;

    for (const auto id : status.order) {
        const auto &current = status.endpoint(id);
        auto &state = schedule(id);
        if (!current.configured) {
            state.check_requested_generation = 0;
            continue;
        }

        if (check_settled(id, status)) {
            if (current.active()) return;
            continue;
        }

        if (status.busy || !current.config_generation ||
            state.check_requested_generation == current.config_generation) return;

        const ExportRequest work{id, ExportOperation::Check, ExportReason::Startup};
        if (task_->request(work)) record_request(work, current);
        return;
    }
}

void BackgroundWorkCoordinator::storage_returned() {
    turn_ = BackgroundTurn::Idle;
    turn_deadline_ms_ = 0;

    // An interrupted check needs another request. Completed checks and
    // scheduled retries remain visible through the endpoint snapshot.
    for (auto &state : endpoints_) state.check_requested_generation = 0;
}

void BackgroundWorkCoordinator::oximetry_published(
    const ReportOximetryChange &change, const OximetryPublicationDays &days) {
    std::lock_guard<std::mutex> lock(oximetry_mutex_);
    oximetry_inbox_.merge(change);
    publication_inbox_.merge(days);
    oximetry_changed_.store(true);
}

OximetryPublicationDays *BackgroundWorkCoordinator::EndpointSchedule::reserve_publications(ExportScope scope) {
    if (!publications) publications.reset(LargeObject::create<Days>());

    if (!publications) {
        // A full pass covers the lost scope for this destination only.
        if (scope == ExportScope::SourceDay) backfill_queued_generation = 0;
        else oximetry_generation = 0;
    }
    return publications.get();
}

void BackgroundWorkCoordinator::distribute_publications(const ExportTaskControlSnapshot &status) {
    if (!oximetry_changed_.exchange(false)) return;

    ReportOximetryChange change;
    OximetryPublicationDays days;
    {
        std::lock_guard<std::mutex> lock(oximetry_mutex_);
        change = oximetry_inbox_;
        days = publication_inbox_;
        oximetry_inbox_ = {};
        publication_inbox_ = {};
    }
    if (!change.file_published) return;

    for (const auto id : status.order) {
        const auto &current = status.endpoint(id);
        const auto scope = current.oximetry_scope();
        if (scope == ExportScope::Unscoped) continue;

        const bool files = scope == ExportScope::SourceDay;
        if (!files && !change.csv_published && !current.prefer_oximetry_bin) continue;

        idle_backfill_due_ms_ = 0;
        auto *pending = schedule(id).reserve_publications(scope);
        if (!pending) continue;

        if (files) {
            pending->merge(days);
        } else {
            // A clock arriving with a file can redate older recordings.
            pending->add_day(change.source[0] && !change.clock_file[0] ? change.directory_day : "");
        }
    }
}

void BackgroundWorkCoordinator::poll_idle_backfill(
    const ReportWorkSnapshot &report, const ActivitySnapshot &activity,
    const ExportTaskControlSnapshot &status, uint32_t now_ms) {
    const uint64_t now_epoch = storage_export_current_epoch_seconds_or_zero();
    if (!now_epoch) {
        idle_backfill_due_ms_ = 0;
        return;
    }

    bool history_running = false;
    for (const auto id : status.order) {
        const auto &current = status.endpoint(id);
        if (!current.configured) schedule(id).backfill_queued_generation = 0;
        if (!check_settled(id, status)) {
            idle_backfill_due_ms_ = 0;
            return;
        }
        if (current.state == ExportState::Working && current.shares_turn) history_running = true;
    }

    // Let the other ready destinations queue their own pending work during
    // the same idle interval. Only the worker grants access to the network.
    const bool report_turn = turn_ == BackgroundTurn::Reports &&
        !millis_deadline_reached(now_ms, turn_deadline_ms_);
    const bool busy = !status.network_ready || status.command_pending ||
        (!history_running && (task_->endpoint_work_claimed() || status.busy)) ||
        report.foreground_active || report_turn || activity.manual_update_check_active ||
        activity.therapy_active || activity.realtime_stream_active || activity.ota_install_active ||
        activity.edf_finalization_pending || post_therapy_pending();
    if (busy) {
        idle_backfill_due_ms_ = 0;
        return;
    }

    for (const auto id : status.order) {
        const auto &current = status.endpoint(id);
        if (!current.configured || !current.ready() || !current.backfill_ready()) continue;

        auto &state = schedule(id);
        auto &pending = state.publications;
        const auto scope = current.oximetry_scope();
        const bool backfill = state.backfill_queued_generation != current.config_generation &&
            current.definition->rule(ExportOperation::Sync, ExportReason::IdleBackfill);
        const bool files = scope == ExportScope::SourceDay && pending;
        const bool reconcile = scope == ExportScope::OptionalDay &&
            (state.oximetry_generation != current.oximetry_generation ||
             (current.oximetry_deadline && now_epoch >= current.oximetry_deadline));
        const bool supplement = !backfill && scope == ExportScope::OptionalDay &&
            (reconcile || pending);
        if (!backfill && !supplement && !files) continue;

        if (idle_backfill_due_ms_ == 0) {
            idle_backfill_due_ms_ = due_after(now_ms, AC_EXPORT_ACTIVITY_GRACE_MS);
            return;
        }
        if (static_cast<int32_t>(now_ms - idle_backfill_due_ms_) < 0) return;

        ExportRequest work{id, ExportOperation::Sync,
            supplement ? ExportReason::Oximetry : ExportReason::IdleBackfill};
        if (supplement && !reconcile && pending && pending->count == 1) {
            copy_cstr(work.day, sizeof(work.day), pending->entries[0].day);
        }
        if (!backfill && files && pending->count) {
            const auto &first = pending->entries[0];
            work.reason = ExportReason::Oximetry;
            copy_cstr(work.oximetry_source, sizeof(work.oximetry_source), first.source);
            copy_cstr(work.day, sizeof(work.day), first.day);
        }

        if (task_->request(work)) {
            if (files) {
                if (work.reason == ExportReason::Oximetry) pending->pop_front();
                if (backfill || !pending->count) pending.reset();
            } else if (supplement) {
                state.oximetry_generation = current.oximetry_generation;
                pending.reset();
            }
            record_request(work, current);
            idle_backfill_due_ms_ = 0;
        }
        return;
    }
    idle_backfill_due_ms_ = 0;
}

bool BackgroundWorkCoordinator::idle_backfill_pending(const ExportTaskControlSnapshot &status) const {
    for (const auto id : status.order) {
        const auto &current = status.endpoint(id);
        if (current.configured && current.state != ExportState::Error && current.backfill_ready() &&
            current.definition->rule(ExportOperation::Sync, ExportReason::IdleBackfill) &&
            (schedule(id).backfill_queued_generation != current.config_generation ||
             schedule(id).publications)) return true;
    }
    return false;
}

void BackgroundWorkCoordinator::poll_maintenance(
    const ReportWorkSnapshot &report, const ActivitySnapshot &activity,
    const ExportTaskControlSnapshot &status, uint32_t now_ms) {
    bool priority_work = !status.network_ready || report.foreground_active ||
        report.background_active || report.background_requested ||
        activity.therapy_active || activity.realtime_stream_active ||
        activity.ota_install_active || post_therapy_pending() || idle_backfill_pending(status);

    for (const auto id : status.order) {
        if (!check_settled(id, status)) priority_work = true;
    }

    for (const auto id : status.order) {
        const auto &current = status.endpoint(id);
        const auto *rule = current.definition->rule(ExportOperation::Reconcile,
                                                    ExportReason::Maintenance);
        if (!rule) continue;

        auto &state = schedule(id);

        bool peers_busy = false;
        bool peers_preempt = false;
        for (const auto other : status.order) {
            const auto &peer = status.endpoint(other);
            if (other == id || !peer.active()) continue;

            peers_busy = true;
            peers_preempt = peers_preempt || current.can_preempt(peer.work);
        }

        if (current.maintenance_pending) {
            if ((priority_work && current.can_preempt({})) || peers_preempt) {
                state.maintenance_due_ms = 0;
                task_->cancel_maintenance(id);
            }
            continue;
        }

        if (state.maintenance_queued) {
            if (status.command_pending || current.active()) continue;
            state.maintenance_queued = false;
            state.maintenance_due_ms = 0;
        }

        const uint64_t now_epoch = storage_export_current_epoch_seconds_or_zero();
        const auto interval = current.definition->maintenance_interval_seconds;
        const bool due = interval != 0 && now_epoch != 0 &&
            (current.last_maintenance_epoch == 0 ||
             now_epoch >= current.last_maintenance_epoch + interval);

        if (!due || priority_work || peers_busy || status.command_pending ||
            !current.configured || !current.ready() || !current.backfill_ready()) {
            state.maintenance_due_ms = 0;
            continue;
        }

        if (state.maintenance_due_ms == 0) {
            state.maintenance_due_ms = due_after(now_ms, AC_EXPORT_FULL_RECONCILE_IDLE_GRACE_MS);
        } else if (static_cast<int32_t>(now_ms - state.maintenance_due_ms) >= 0) {
            if (task_->request({id, ExportOperation::Reconcile, ExportReason::Maintenance})) {
                state.maintenance_queued = true;
                state.maintenance_due_ms = 0;
            }
        }
    }
}

}  // namespace aircannect
