#include "as11_device_service.h"

#include <algorithm>
#include <stdio.h>
#include <time.h>

#include "as11_rpc.h"
#include "board.h"
#include "resmed_device_protocol.h"
#include "utc_time.h"
#ifdef ARDUINO
#include "debug_log.h"
#endif

namespace aircannect {
namespace {

constexpr int64_t ValidUtcMinMs = 1609459200000LL;
constexpr uint32_t MiniSetDateTimeDispatchWindowMs = 500;

bool event_suggests_identity_refresh(const std::string &event) {
    return event == "PowerUp" ||
           event == "SettingsReset" ||
           event == "ResetToDefaultsComplete" ||
           event == "RpcEraseData";
}

bool event_suggests_status_refresh(const std::string &event) {
    return event == "TherapyStarted" ||
           event == "StandbyStarted" ||
           event == "MaskfitStarted" ||
           event == "TestDriveStarted" ||
           event == "CalibrationStarted";
}

bool event_suggests_motor_refresh(const std::string &event) {
    return event == "StandbyStarted" || event == "CooldownStopped";
}

std::string format_utc_ms(int64_t epoch_ms) {
    char out[32];
    return format_utc_iso8601_ms(epoch_ms, out, sizeof(out)) ? out : "";
}

const char *therapy_method(As11TherapyTarget target) {
    switch (target) {
        case As11TherapyTarget::Running: return "EnterTherapy";
        case As11TherapyTarget::Standby: return "EnterStandby";
        case As11TherapyTarget::None:
        default: return nullptr;
    }
}

const char *reset_params(As11ResetMode mode) {
    switch (mode) {
        case As11ResetMode::Fast: return "{\"type\":\"Fast\"}";
        case As11ResetMode::PowerLoss:
            return "{\"type\":\"TriggerPowerLoss\"}";
        case As11ResetMode::Watchdog:
            return "{\"type\":\"TriggerWatchdog\"}";
    }
    return nullptr;
}

}  // namespace

bool As11DeviceService::request_healthcheck(RpcRequestPort &rpc,
                                            RpcSource source,
                                            uint32_t now_ms) {
    if (unavailable()) {
        schedule_query(QueryKind::Platform, now_ms, source);
        if (!query_ticket_.valid()) {
            (void)submit_query(rpc, QueryKind::Platform, now_ms);
        }
        return true;
    }

    schedule_initialized_ = true;
    schedule_query(QueryKind::Identity, now_ms, source);
    schedule_query(QueryKind::Runtime, now_ms, source);
    schedule_query(QueryKind::MotorRuntime, now_ms, source);
    schedule_query(QueryKind::Timezone, now_ms, source);
    schedule_query(QueryKind::Clock, now_ms, source);

    if (!query_ticket_.valid()) {
        const QueryKind due = next_due_query(now_ms, false);
        if (due != QueryKind::None) (void)submit_query(rpc, due, now_ms);
    }
    return true;
}

bool As11DeviceService::request_clock_read(RpcRequestPort &rpc,
                                           RpcSource source,
                                           uint32_t now_ms) {
    if (unavailable() || !query_supported(QueryKind::Clock)) return false;

    schedule_initialized_ = true;
    schedule_query(QueryKind::Clock, now_ms, source);

    if (!query_ticket_.valid()) {
        const QueryKind due = next_due_query(now_ms, false);
        if (due != QueryKind::None) (void)submit_query(rpc, due, now_ms);
    }
    return true;
}

bool As11DeviceService::request_identity_refresh(RpcRequestPort &rpc,
                                                 RpcSource source,
                                                 uint32_t now_ms) {
    schedule_initialized_ = true;
    schedule_query(QueryKind::Identity, now_ms, source);

    if (!query_ticket_.valid()) {
        const QueryKind due = next_due_query(now_ms, false);
        if (due != QueryKind::None) (void)submit_query(rpc, due, now_ms);
    }
    return true;
}

void As11DeviceService::cancel_queries_for_source(RpcRequestPort &rpc,
                                                  RpcSource source,
                                                  uint32_t now_ms) {
    for (ScheduledQuery &query : queries_) {
        if (query.scheduled && query.source == source) {
            query.source = RpcSource::Scheduler;
        }
    }

    if (!query_ticket_.valid() || active_query_source_ != source) return;

    const QueryKind kind = active_query_kind_;
    cancel_ticket(rpc, query_ticket_);
    active_query_kind_ = QueryKind::None;
    active_query_source_ = RpcSource::Scheduler;
    if (kind != QueryKind::None) {
        schedule_query(kind, now_ms, RpcSource::Scheduler);
    }
}

OperationSubmission As11DeviceService::request_therapy(
    RpcRequestPort &rpc,
    As11TherapyTarget target,
    RpcSource source,
    uint32_t now_ms) {
    if (unavailable() || state_.model() == ResmedDeviceModel::Unknown) {
        return OperationSubmission::rejected();
    }

    const char *method = therapy_method(target);
    if (!method) return OperationSubmission::rejected();
    if (therapy_ticket_.valid() || state_.therapy_command_pending()) {
        return OperationSubmission::busy();
    }

    RpcRequestCommand command;
    command.method = method;
    command.source = source;
    command.timeout_ms = AC_RPC_DEFAULT_TIMEOUT_MS;
    command.generation = next_generation();

    const OperationSubmission submitted = rpc.request(command);
    if (!submitted.accepted()) return submitted;

    therapy_ticket_ = submitted.ticket;
    therapy_method_ = method;
    state_.mark_therapy_command_sent(therapy_method_, now_ms);
    note_change();
    return submitted;
}

OperationAdmission As11DeviceService::set_therapy_running(
    RpcRequestPort &rpc, bool running, RpcSource source, uint32_t now_ms) {
    const auto desired = running ? As11TherapyState::Running : As11TherapyState::Standby;

    if (state_.therapy_state() == desired && state_.model() != ResmedDeviceModel::Unknown &&
        !therapy_ticket_.valid() && !state_.therapy_command_pending()) {
        return OperationAdmission::Accepted;
    }

    const auto target = running ? As11TherapyTarget::Running : As11TherapyTarget::Standby;
    return request_therapy(rpc, target, source, now_ms).admission;
}

OperationSubmission As11DeviceService::request_reset(
    RpcRequestPort &rpc,
    As11ResetMode mode,
    RpcSource source) {
    if (unavailable() || state_.model() != ResmedDeviceModel::AirSense11) {
        return OperationSubmission::rejected();
    }

    const char *params = reset_params(mode);
    if (!params) return OperationSubmission::rejected();
    if (reset_ticket_.valid()) return OperationSubmission::busy();

    RpcRequestCommand command;
    command.method = "ResetDevice";
    command.params_json = params;
    command.source = source;
    command.timeout_ms = AC_RPC_DEFAULT_TIMEOUT_MS;
    command.generation = next_generation();

    const OperationSubmission submitted = rpc.request(command);
    if (!submitted.accepted()) return submitted;

    reset_ticket_ = submitted.ticket;
    return submitted;
}

OperationSubmission As11DeviceService::request_set_datetime_now(
    RpcRequestPort &rpc,
    RpcSource source,
    uint32_t now_ms,
    int64_t utc_ms) {
    const ResmedDeviceModel model = state_.model();
    if (unavailable() ||
        (model != ResmedDeviceModel::AirSense11 &&
         model != ResmedDeviceModel::AirMini)) {
        return OperationSubmission::rejected();
    }
    if (clock_write_ticket_.valid()) return OperationSubmission::busy();
    if (utc_ms < ValidUtcMinMs) return OperationSubmission::rejected();

    int64_t target_utc_ms = utc_ms;
    int64_t remaining_ms = 0;
    if (model == ResmedDeviceModel::AirSense11) {
        target_utc_ms = ((utc_ms / 1000) + 1) * 1000;
        remaining_ms = target_utc_ms - utc_ms;
        if (remaining_ms <=
            static_cast<int64_t>(AC_RPC_SET_DATETIME_APPLY_LEAD_MS +
                                 AC_RPC_SET_DATETIME_TARGET_MARGIN_MS)) {
            target_utc_ms += 1000;
            remaining_ms += 1000;
        }
    }

    const std::string target = format_utc_ms(target_utc_ms);
    if (target.empty()) return OperationSubmission::rejected();

    RpcRequestCommand command;
    command.method = "SetDateTime";
    command.params_json = build_set_datetime_params(target);
    command.source = source;
    command.timeout_ms = AC_RPC_DEFAULT_TIMEOUT_MS;
    command.generation = next_generation();
    if (model == ResmedDeviceModel::AirSense11) {
        command.dispatch_window.enabled = true;
        command.dispatch_window.not_before_ms =
            now_ms + static_cast<uint32_t>(
                remaining_ms - AC_RPC_SET_DATETIME_APPLY_LEAD_MS);
        command.dispatch_window.deadline_ms =
            now_ms + static_cast<uint32_t>(
                remaining_ms + AC_RPC_SET_DATETIME_TARGET_MARGIN_MS);
    } else {
        command.dispatch_window.enabled = true;
        command.dispatch_window.not_before_ms = now_ms;
        command.dispatch_window.deadline_ms =
            now_ms + MiniSetDateTimeDispatchWindowMs;
    }

    const OperationSubmission submitted = rpc.request(command);
    if (!submitted.accepted()) return submitted;

    clock_write_ticket_ = submitted.ticket;
    return submitted;
}

void As11DeviceService::cancel_clock_write(RpcRequestPort &rpc,
                                            const char *reason) {
    if (!clock_write_ticket_.valid()) return;

    cancel_ticket(rpc, clock_write_ticket_);
    clock_write_result_ = {};
    clock_write_result_pending_ = true;

#ifdef ARDUINO
    Log::logf(CAT_GENERAL, LOG_WARN,
              "[TIME] SetDateTime cancelled reason=%s\n",
              reason ? reason : "cancelled");
#else
    (void)reason;
#endif
}

bool As11DeviceService::take_clock_write_result(
    As11ClockWriteResult &result) {
    if (!clock_write_result_pending_) return false;

    result = clock_write_result_;
    clock_write_result_pending_ = false;
    return true;
}

bool As11DeviceService::apply_activity_event_frame(
    const As11EventFrame &frame,
    uint32_t now_ms) {
    const As11TherapyState before_state = state_.therapy_state();
    if (!state_.apply_activity_event_frame(frame, now_ms)) return false;

    note_query_response(now_ms);

    const std::string &event = state_.last_activity_event();
    if (event_suggests_identity_refresh(event)) {
        schedule_query(QueryKind::Identity,
                       now_ms + AC_AS11_THERAPY_STATUS_POLL_DELAY_MS,
                       RpcSource::Scheduler);
        schedule_query(QueryKind::Runtime,
                       now_ms + AC_AS11_THERAPY_STATUS_POLL_DELAY_MS,
                       RpcSource::Scheduler);
        schedule_query(QueryKind::MotorRuntime,
                       now_ms + AC_AS11_THERAPY_STATUS_POLL_DELAY_MS,
                       RpcSource::Scheduler);
        schedule_query(QueryKind::Timezone,
                       now_ms + AC_AS11_THERAPY_STATUS_POLL_DELAY_MS,
                       RpcSource::Scheduler);
    }

    if (state_.therapy_state() != before_state ||
        event_suggests_status_refresh(event)) {
        schedule_query(QueryKind::Runtime,
                       now_ms + AC_AS11_THERAPY_STATUS_POLL_DELAY_MS,
                       RpcSource::Scheduler);
    }

    if (event_suggests_motor_refresh(event) &&
        state_.therapy_state() != As11TherapyState::Running) {
        schedule_query(QueryKind::MotorRuntime,
                       now_ms + AC_AS11_THERAPY_STATUS_POLL_DELAY_MS,
                       RpcSource::Scheduler);
    }

    note_change();
    return true;
}

void As11DeviceService::set_warmup_supported(bool supported, uint32_t now_ms) {
    if (warmup_supported_ == supported) return;

    warmup_supported_ = supported;
    if (supported) {
        schedule_query(QueryKind::Humidifier, now_ms, RpcSource::Scheduler);
    } else {
        refresh_warmup_state(now_ms);
    }
}

void As11DeviceService::refresh_bootloader(RpcRequestPort &rpc, uint32_t now_ms) {
    if (active_query_kind_ == QueryKind::Bootloader) {
        cancel_ticket(rpc, query_ticket_);
        active_query_kind_ = QueryKind::None;
    }

    state_.invalidate_bootloader();
    queries_[query_index(QueryKind::Bootloader)] = {};
    schedule_query(QueryKind::Bootloader, now_ms, RpcSource::Scheduler);
    note_change();
}

void As11DeviceService::refresh_warmup_state(uint32_t now_ms) {
    state_.invalidate_warmup();
    queries_[query_index(QueryKind::Humidifier)] = {};
    schedule_query(QueryKind::Humidifier, now_ms, RpcSource::Scheduler);
    note_change();
}

void As11DeviceService::device_reset(RpcRequestPort &rpc, uint32_t now_ms) {
    cancel_ticket(rpc, query_ticket_);
    cancel_ticket(rpc, therapy_ticket_);
    cancel_ticket(rpc, reset_ticket_);
    cancel_ticket(rpc, clock_write_ticket_);

    active_query_kind_ = QueryKind::None;
    therapy_method_.clear();
    for (ScheduledQuery &query : queries_) query = {};

    state_.reset();
    warmup_supported_ = false;
    consecutive_query_timeouts_ = 0;
    schedule_initialized_ = false;
    initialize_schedule(now_ms);

    clock_write_result_ = {};
    clock_write_result_pending_ = false;

    boot_revision_++;
    if (boot_revision_ == 0) boot_revision_++;
    note_change();
}

void As11DeviceService::poll(RpcRequestPort &rpc,
                             uint32_t now_ms,
                             bool background_suspended) {
    RpcRequestCompletion completion;
    if (query_ticket_.valid() &&
        rpc.take_completion(query_ticket_, completion)) {
        query_ticket_ = {};
        complete_query(completion, now_ms);
        active_query_kind_ = QueryKind::None;
    }

    if (therapy_ticket_.valid() &&
        rpc.take_completion(therapy_ticket_, completion)) {
        therapy_ticket_ = {};
        complete_therapy(completion, now_ms);
        therapy_method_.clear();
    }

    if (reset_ticket_.valid() &&
        rpc.take_completion(reset_ticket_, completion)) {
        reset_ticket_ = {};
    }

    if (clock_write_ticket_.valid() &&
        rpc.take_completion(clock_write_ticket_, completion)) {
        clock_write_ticket_ = {};
        complete_clock_write(completion);
    }

    if (background_suspended && clock_write_ticket_.valid()) {
        cancel_clock_write(rpc, "rpc_quiesce");
    }

    const bool therapy_pending = state_.therapy_command_pending();
    state_.poll(now_ms);
    if (therapy_pending != state_.therapy_command_pending()) note_change();

    if (!schedule_initialized_) initialize_schedule(now_ms);
    if (query_ticket_.valid()) return;

    const QueryKind due = next_due_query(now_ms, background_suspended);
    if (due != QueryKind::None) (void)submit_query(rpc, due, now_ms);
}

uint32_t As11DeviceService::next_generation() {
    next_generation_++;
    if (next_generation_ == 0) next_generation_++;
    return next_generation_;
}

void As11DeviceService::note_change() {
    revision_++;
    if (revision_ == 0) revision_++;
}

void As11DeviceService::initialize_schedule(uint32_t now_ms) {
    clear_schedule();
    schedule_initialized_ = true;
    if (state_.model() == ResmedDeviceModel::Unknown) {
        schedule_query(QueryKind::Platform,
                       now_ms + AC_AS11_INITIAL_STATUS_POLL_DELAY_MS,
                       RpcSource::Scheduler);
        return;
    }

    schedule_query(QueryKind::Identity,
                   now_ms + AC_AS11_INITIAL_STATUS_POLL_DELAY_MS,
                   RpcSource::Scheduler);
    schedule_query(QueryKind::Runtime,
                   now_ms + AC_AS11_INITIAL_STATUS_POLL_DELAY_MS,
                   RpcSource::Scheduler);
    schedule_query(QueryKind::MotorRuntime,
                   now_ms + AC_AS11_INITIAL_STATUS_POLL_DELAY_MS +
                       AC_RPC_MIN_TX_INTERVAL_MS,
                   RpcSource::Scheduler);
    schedule_query(QueryKind::Timezone,
                   now_ms + AC_AS11_INITIAL_STATUS_POLL_DELAY_MS +
                       (AC_RPC_MIN_TX_INTERVAL_MS * 2),
                   RpcSource::Scheduler);
    schedule_query(QueryKind::Clock,
                   now_ms + AC_AS11_INITIAL_STATUS_POLL_DELAY_MS +
                       AC_RPC_DEFAULT_TIMEOUT_MS,
                   RpcSource::Scheduler);
}

void As11DeviceService::initialize_recovery_schedule(uint32_t now_ms) {
    clear_schedule();
    schedule_initialized_ = true;
    schedule_query(QueryKind::Runtime, now_ms, RpcSource::Scheduler);
    schedule_query(QueryKind::MotorRuntime,
                   now_ms + AC_RPC_MIN_TX_INTERVAL_MS,
                   RpcSource::Scheduler);
    schedule_query(QueryKind::Timezone,
                   now_ms + (AC_RPC_MIN_TX_INTERVAL_MS * 2),
                   RpcSource::Scheduler);
    schedule_query(QueryKind::Clock,
                   now_ms + AC_RPC_DEFAULT_TIMEOUT_MS,
                   RpcSource::Scheduler);
    schedule_query(QueryKind::Humidifier, now_ms, RpcSource::Scheduler);
}

void As11DeviceService::clear_schedule() {
    for (ScheduledQuery &query : queries_) query = {};
}

void As11DeviceService::schedule_query(QueryKind kind,
                                       uint32_t due_ms,
                                       RpcSource source) {
    if (kind == QueryKind::None || kind == QueryKind::Count) return;

    if (kind == QueryKind::Identity &&
        state_.model() == ResmedDeviceModel::Unknown) {
        kind = QueryKind::Platform;
    }
    if (!query_supported(kind)) return;

    ScheduledQuery &query = queries_[query_index(kind)];
    if (!query.scheduled ||
        static_cast<int32_t>(due_ms - query.due_ms) < 0) {
        query.due_ms = due_ms;
    }
    if (!query.scheduled ||
        (background_source(query.source) && !background_source(source))) {
        query.source = source;
    }
    query.scheduled = true;
}

As11DeviceService::QueryKind As11DeviceService::next_due_query(
    uint32_t now_ms,
    bool background_suspended) const {
    QueryKind selected = QueryKind::None;
    uint32_t selected_due_ms = 0;

    for (size_t i = query_index(QueryKind::Platform);
         i < query_index(QueryKind::Count); ++i) {
        const ScheduledQuery &query = queries_[i];
        if (!query.scheduled ||
            static_cast<int32_t>(now_ms - query.due_ms) < 0) {
            continue;
        }
        if (background_suspended && background_source(query.source)) {
            continue;
        }
        if (selected == QueryKind::None ||
            static_cast<int32_t>(query.due_ms - selected_due_ms) < 0) {
            selected = static_cast<QueryKind>(i);
            selected_due_ms = query.due_ms;
        }
    }
    return selected;
}

bool As11DeviceService::submit_query(RpcRequestPort &rpc,
                                     QueryKind kind,
                                     uint32_t now_ms) {
    ScheduledQuery &query = queries_[query_index(kind)];
    if (!query_supported(kind)) {
        // A model change can make an already scheduled read unsupported.
        query = {};
        return false;
    }

    RpcRequestCommand command;
    command.method = kind == QueryKind::Clock ? "GetDateTime" : "Get";
    command.params_json = query_params(kind);
    command.source = query.source;
    command.timeout_ms = AC_RPC_DEFAULT_TIMEOUT_MS;
    command.generation = next_generation();
    if (unavailable() || kind == QueryKind::Platform) {
        command.admission = RpcRequestAdmission::PresenceProbe;
    }

    const OperationSubmission submitted = rpc.request(command);
    if (!submitted.accepted()) {
        query.due_ms = now_ms + QueryRetryMs;
        return false;
    }

    query = {};
    query_ticket_ = submitted.ticket;
    active_query_kind_ = kind;
    active_query_source_ = command.source;
    if (kind == QueryKind::Humidifier) {
        humidifier_query_revision_ = state_.warmup_revision();
    }
    return true;
}

void As11DeviceService::complete_query(
    const RpcRequestCompletion &completion,
    uint32_t now_ms) {
    if (active_query_kind_ == QueryKind::Bootloader) {
        // A stock APPL can return useful fields alongside InvalidObject.
        // Unsupported selectors are final. A transport timeout still
        // contributes to the device-wide consecutive timeout count.
        if (completion.cause == RpcCompletionCause::Timeout) {
            note_query_timeout(now_ms);
        } else if (completion.cause == RpcCompletionCause::Response) {
            note_query_response(now_ms);
        }

        if (unavailable()) return;
        state_.apply_bootloader_response(
            completion.cause == RpcCompletionCause::Response
                ? rpc_payload_view(completion.payload) : RpcPayloadView{});

        if (state_.awaiting_openfgbl()) {
            schedule_query(QueryKind::Bootloader, now_ms, active_query_source_);
        } else {
            note_change();
        }
        return;
    }

    if (active_query_kind_ == QueryKind::Humidifier) {
        // Optional one-shot read: never retry or overwrite a newer event/reset.
        if (completion_succeeded(completion) &&
            humidifier_query_revision_ == state_.warmup_revision() &&
            state_.apply_status_get_response(
                rpc_payload_view(completion.payload), now_ms)) {
            note_change();
        }
        return;
    }

    if (completion.cause == RpcCompletionCause::Response) {
        note_query_response(now_ms);
    }

    if (!completion_succeeded(completion)) {
        if (completion.cause == RpcCompletionCause::Timeout) {
            note_query_timeout(now_ms);
            return;
        }

        schedule_query(active_query_kind_, now_ms + QueryRetryMs,
                       active_query_source_);
        return;
    }

    const As11TherapyState before_state = state_.therapy_state();
    const bool had_pending_therapy = state_.therapy_command_pending();
    bool applied = false;
    const RpcPayloadView payload = rpc_payload_view(completion.payload);
    if (active_query_kind_ == QueryKind::Clock) {
        applied = state_.apply_datetime_response(
            payload, now_ms, completion.dispatch_utc_ms,
            completion.response_utc_ms, completion.dispatch_ms,
            completion.response_ms);
    } else {
        applied = state_.apply_status_get_response(payload, now_ms);
    }

    if (!applied) {
        schedule_query(active_query_kind_, now_ms + QueryRetryMs,
                       active_query_source_);
        return;
    }
    note_change();

    switch (active_query_kind_) {
        case QueryKind::Platform:
            if (state_.model() != ResmedDeviceModel::Unknown) {
                initialize_recovery_schedule(now_ms);
                schedule_query(QueryKind::Identity, now_ms,
                               RpcSource::Scheduler);
            } else {
                schedule_query(QueryKind::Platform,
                               now_ms + AC_AS11_PRESENCE_PROBE_INTERVAL_MS,
                               active_query_source_);
            }
            break;
        case QueryKind::Identity:
            if (!state_.bootloader().queried) {
                schedule_query(QueryKind::Bootloader, now_ms, active_query_source_);
            }
            identity_revision_++;
            if (identity_revision_ == 0) identity_revision_++;
            break;
        case QueryKind::Runtime:
            if (before_state == As11TherapyState::Running &&
                state_.therapy_state() == As11TherapyState::Standby) {
                schedule_query(
                    QueryKind::MotorRuntime,
                    now_ms + AC_AS11_THERAPY_STATUS_POLL_DELAY_MS,
                    RpcSource::Scheduler);
            }
            if (state_.therapy_state() == As11TherapyState::Running) {
                schedule_query(
                    QueryKind::MotorRuntime,
                    now_ms + AC_AS11_MOTOR_RUNTIME_POLL_INTERVAL_MS,
                    RpcSource::Scheduler);
            }
            schedule_query(
                QueryKind::Runtime,
                now_ms + (had_pending_therapy &&
                                  state_.therapy_command_pending()
                              ? AC_AS11_THERAPY_STATUS_POLL_INTERVAL_MS
                              : AC_AS11_STATUS_POLL_INTERVAL_MS),
                RpcSource::Scheduler);
            break;
        case QueryKind::MotorRuntime:
            if (state_.therapy_state() == As11TherapyState::Running) {
                schedule_query(
                    QueryKind::MotorRuntime,
                    now_ms + AC_AS11_MOTOR_RUNTIME_POLL_INTERVAL_MS,
                    RpcSource::Scheduler);
            }
            break;
        case QueryKind::Timezone:
            schedule_query(QueryKind::Timezone,
                           now_ms + AC_AS11_TIMEZONE_POLL_INTERVAL_MS,
                           RpcSource::Scheduler);
            break;
        case QueryKind::Clock:
            schedule_query(QueryKind::Clock,
                           now_ms + AC_AS11_CLOCK_POLL_INTERVAL_MS,
                           RpcSource::Scheduler);
            break;
        case QueryKind::None:
        case QueryKind::Humidifier:
        case QueryKind::Bootloader:
        case QueryKind::Count:
            break;
    }
}

void As11DeviceService::note_query_response(uint32_t now_ms) {
    consecutive_query_timeouts_ = 0;
    const As11Availability before = state_.availability();
    if (!state_.set_availability(As11Availability::Available, now_ms)) return;

    if (before == As11Availability::Unavailable) {
        initialize_recovery_schedule(now_ms);
#ifdef ARDUINO
        Log::logf(CAT_RPC, LOG_INFO,
                  "AS11 available; background polling resumed\n");
#endif
    }
    note_change();
}

void As11DeviceService::note_query_timeout(uint32_t now_ms) {
    if (unavailable()) {
        schedule_query(QueryKind::Platform,
                       now_ms + AC_AS11_PRESENCE_PROBE_INTERVAL_MS,
                       active_query_source_);
        return;
    }

    if (consecutive_query_timeouts_ < UINT8_MAX) {
        consecutive_query_timeouts_++;
    }
    if (consecutive_query_timeouts_ >= AC_AS11_UNAVAILABLE_TIMEOUTS) {
        enter_unavailable(now_ms);
        return;
    }

    if (active_query_kind_ != QueryKind::Bootloader) {
        schedule_query(active_query_kind_, now_ms + QueryRetryMs, active_query_source_);
    }
}

void As11DeviceService::enter_unavailable(uint32_t now_ms) {
    const RpcSource probe_source = active_query_source_;
    clear_schedule();
    schedule_initialized_ = true;
    schedule_query(QueryKind::Platform,
                   now_ms + AC_AS11_PRESENCE_PROBE_INTERVAL_MS,
                   probe_source);
    consecutive_query_timeouts_ = 0;

    if (!state_.set_availability(As11Availability::Unavailable, now_ms)) {
        return;
    }
    note_change();

#ifdef ARDUINO
    Log::logf(
        CAT_RPC, LOG_INFO,
        "AS11 unavailable; background polling stopped, probe_interval_ms=%lu\n",
        static_cast<unsigned long>(AC_AS11_PRESENCE_PROBE_INTERVAL_MS));
#endif
}

void As11DeviceService::complete_therapy(
    const RpcRequestCompletion &completion,
    uint32_t now_ms) {
    if (completion.cause == RpcCompletionCause::Response) {
        state_.mark_therapy_command_response(
            therapy_method_, !completion_succeeded(completion), now_ms);
    } else if (completion.cause == RpcCompletionCause::Timeout) {
        state_.mark_therapy_command_timeout(therapy_method_, now_ms);
    } else {
        state_.clear_pending_therapy_command(
            completion.reason.empty() ? "cancelled"
                                      : completion.reason.c_str(),
            now_ms);
    }
    note_change();

    if (completion_succeeded(completion)) {
        schedule_query(QueryKind::Runtime,
                       now_ms + AC_AS11_THERAPY_STATUS_POLL_DELAY_MS,
                       RpcSource::Scheduler);
    }
}

void As11DeviceService::complete_clock_write(
    const RpcRequestCompletion &completion) {
    clock_write_result_.succeeded = completion_succeeded(completion);
    clock_write_result_.dispatch_window_expired =
        completion.cause == RpcCompletionCause::DispatchFailure &&
        completion.reason == RpcDispatchWindow::ExpiredReason;
    clock_write_result_.rpc_error_code = 0;

    const RpcPayloadView payload = rpc_payload_view(completion.payload);
    if (completion.response_error) {
        (void)json_extract_rpc_error_code(
            payload.data(), payload.size(),
            clock_write_result_.rpc_error_code);
    }
    clock_write_result_pending_ = true;

    if (clock_write_result_.succeeded) return;

#ifdef ARDUINO
    if (clock_write_result_.rpc_error_code) {
        Log::logf(CAT_GENERAL, LOG_WARN,
                  "[TIME] AS11 SetDateTime failed rpc_error=%ld\n",
                  static_cast<long>(clock_write_result_.rpc_error_code));
    } else {
        Log::logf(CAT_GENERAL, LOG_WARN,
                  "[TIME] AS11 SetDateTime failed reason=%s\n",
                  completion.reason.empty() ? "request_failed"
                                            : completion.reason.c_str());
    }
#endif
}

void As11DeviceService::cancel_ticket(RpcRequestPort &rpc,
                                      OperationTicket &ticket) {
    if (!ticket.valid()) return;

    (void)rpc.cancel(ticket);
    RpcRequestCompletion completion;
    (void)rpc.take_completion(ticket, completion);
    ticket = {};
}

size_t As11DeviceService::query_index(QueryKind kind) {
    return static_cast<size_t>(kind);
}

bool As11DeviceService::background_source(RpcSource source) {
    return source == RpcSource::Scheduler || source == RpcSource::Internal;
}

bool As11DeviceService::completion_succeeded(
    const RpcRequestCompletion &completion) {
    return completion.cause == RpcCompletionCause::Response &&
           completion.outcome.disposition ==
               OperationDisposition::Succeeded &&
           !completion.response_error;
}

bool As11DeviceService::query_supported(QueryKind kind) const {
    if (kind == QueryKind::None || kind == QueryKind::Count) return false;
    if (kind == QueryKind::Platform) return true;
    if (kind == QueryKind::Bootloader) {
        return state_.model() == ResmedDeviceModel::AirSense11 && !unavailable();
    }
    if (kind == QueryKind::Humidifier) {
        return warmup_supported_ && state_.model() == ResmedDeviceModel::AirSense11;
    }

    const ResmedDeviceProtocol *protocol = resmed_device_protocol(state_.model());
    return protocol && (kind != QueryKind::Timezone || protocol->timezone);
}

std::string As11DeviceService::query_params(QueryKind kind) const {
    const ResmedDeviceProtocol *protocol = resmed_device_protocol(state_.model());

    switch (kind) {
        case QueryKind::Platform:
            return build_get_params({RESMED_IDENTITY.platform_id});
        case QueryKind::Identity: return RESMED_IDENTITY.params_json();
        case QueryKind::Runtime: return protocol->runtime.params_json();
        case QueryKind::MotorRuntime:
            return build_get_params({RESMED_MOTOR_RUNTIME});
        case QueryKind::Timezone: return build_get_params({protocol->timezone});
        case QueryKind::Bootloader:
            // Some APPL builds emit invalid JSON for absent OpenFGBL objects.
            return state_.awaiting_openfgbl()
                ? R"(["OpenFgblVersion","OpenFgblPolicy"])"
                : R"(["_SBA","_SBE","_SKF"])";
        case QueryKind::Humidifier: return "[\"_HUS\"]";
        case QueryKind::Clock:
        case QueryKind::None:
        case QueryKind::Count:
        default: return {};
    }
}

}  // namespace aircannect
