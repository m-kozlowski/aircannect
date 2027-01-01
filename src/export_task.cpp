#include "export_task.h"
#include "export_backends.h"

#include <algorithm>
#include <new>
#include <stdio.h>
#include <string.h>
#include <utility>

#include <esp_heap_caps.h>

#include "board_net.h"
#include "board_report.h"
#include "debug_log.h"
#include "memory_manager.h"
#include "runtime_clock.h"
#include "storage_export_plan.h"
#include "storage_nfs_client.h"
#include "storage_smb_client.h"
#include "string_util.h"

namespace aircannect {

struct ExportTask::Runtime {
    StorageSmbClient smb_client;
    StorageNfsClient nfs_client;
    StorageSyncEngine smb{smb_client};
    StorageSyncEngine nfs{nfs_client};
    SleepHqSyncEngine sleephq;
    AerivueSyncEngine aerivue;
    BreathingRoomSyncEngine breathingroom;

    ExportBackend installed_backends[5] = {
        make_export_backend(smb, SMB_EXPORT_DEFINITION),
        make_export_backend(sleephq),
        make_export_backend(nfs, NFS_EXPORT_DEFINITION),
        make_export_backend(aerivue, AERIVUE_EXPORT_DEFINITION),
        make_export_backend(breathingroom, BREATHINGROOM_EXPORT_DEFINITION),
    };
    ExportBackendRegistry backends{installed_backends, std::size(installed_backends)};
    PublishedInputs inputs;
    PublishedInputs input_snapshot;
    ExportTaskControlSnapshot control_status;
    uint32_t published_next_sequence = 0;
    ExportStatusSnapshot published;
    bool task_stack_external = false;
};

bool ExportTask::begin(const ExportEndpointConfig &config,
                       StorageScanPort &scan_port,
                       StorageReadPort &read_port,
                       StorageStreamPort &stream_port,
                       StorageAtomicWritePort &write_port,
                       StoragePathPort &path_port,
                       OximetryExportPlan::DayProvider originals,
                       OximetryExportPlan::SavedSensor saved_sensor) {
    if (runtime_) return true;

    input_lock_ = xSemaphoreCreateMutexStatic(&input_lock_storage_);
    status_lock_ = xSemaphoreCreateMutexStatic(&status_lock_storage_);
    if (!input_lock_ || !status_lock_) return false;

    void *memory = Memory::alloc_large(sizeof(Runtime), false);
    if (!memory) {
        Log::logf(CAT_EXPORT, LOG_ERROR,
                  "export task runtime allocation failed\n");
        return false;
    }

    runtime_ = new (memory) Runtime();
    runtime_->inputs.config = config;
    runtime_->input_snapshot.config = config;
    runtime_->sleephq.set_oximetry_sources(originals, saved_sensor);

    for (auto *engine : {&runtime_->smb, &runtime_->nfs}) {
        engine->begin(config, scan_port, read_port, stream_port, write_port, path_port);
    }

    runtime_->sleephq.begin(config.sleephq, scan_port, read_port, stream_port,
                            write_port, path_port);
    runtime_->aerivue.set_oximetry_sources(originals, saved_sensor);
    runtime_->breathingroom.set_oximetry_sources(originals, saved_sensor);
    runtime_->aerivue.begin(scan_port, read_port, stream_port, write_port, path_port);
    runtime_->breathingroom.begin(scan_port, read_port, stream_port, write_port, path_port);
    runtime_->aerivue.configure(config.aerivue, runtime_->inputs.aerivue_generation);
    runtime_->breathingroom.configure(config.breathingroom, runtime_->inputs.breathingroom_generation);
    applied_config_generation_ = runtime_->inputs.config_generation;

    runtime_->control_status.initialized = true;
    publish_status();

    BaseType_t created = pdFAIL;
    if (Memory::psram_available()) {
        created = xTaskCreatePinnedToCoreWithCaps(
            task_entry, "ac_export", AC_EXPORT_TASK_STACK, this,
            AC_EXPORT_TASK_PRIO, &task_, AC_EXPORT_TASK_CORE,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        runtime_->task_stack_external =
            created == pdPASS && task_ != nullptr;
    }

    if (!runtime_->task_stack_external) {
        task_ = nullptr;
        created = xTaskCreatePinnedToCore(
            task_entry, "ac_export", AC_EXPORT_TASK_STACK, this,
            AC_EXPORT_TASK_PRIO, &task_, AC_EXPORT_TASK_CORE);
    }

    if (created != pdPASS || !task_) {
        runtime_->~Runtime();
        Memory::free(runtime_);
        runtime_ = nullptr;
        task_ = nullptr;
        Log::logf(CAT_EXPORT, LOG_ERROR,
                  "export task creation failed\n");
        return false;
    }

    Log::logf(CAT_EXPORT, LOG_INFO,
              "export task started core=%u prio=%u stack=%u memory=%s\n",
              static_cast<unsigned>(AC_EXPORT_TASK_CORE),
              static_cast<unsigned>(AC_EXPORT_TASK_PRIO),
              static_cast<unsigned>(AC_EXPORT_TASK_STACK),
              runtime_->task_stack_external ? "psram" : "internal");
    return true;
}

bool ExportTask::lock_inputs(uint32_t timeout_ms) const {
    return input_lock_ &&
           xSemaphoreTake(input_lock_, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void ExportTask::unlock_inputs() const {
    if (input_lock_) xSemaphoreGive(input_lock_);
}

bool ExportTask::publish_config(const ExportEndpointConfig &config) {
    if (!runtime_ || !lock_inputs()) return false;

    const bool changed =
        !export_endpoint_config_equal(runtime_->inputs.config, config);
    if (changed) {
        if (!runtime_->inputs.config.aerivue.same_account(config.aerivue)) {
            runtime_->inputs.aerivue_generation = runtime_->aerivue.invalidate_account();
        }

        if (!runtime_->inputs.config.breathingroom.same_account(config.breathingroom)) {
            runtime_->inputs.breathingroom_generation = runtime_->breathingroom.invalidate_account();
        }

        runtime_->inputs.config = config;
        runtime_->inputs.config_generation++;
        if (runtime_->inputs.config_generation == 0) {
            runtime_->inputs.config_generation++;
        }
    }

    unlock_inputs();
    if (changed) wake();
    return true;
}

bool ExportTask::publish_activity(const ActivitySnapshot &activity) {
    const auto *reason = activity_block_reason(activity);
    if (runtime_ && reason) {
        // The export task may be inside blocking network I/O. Its operation
        // controls must observe the gate before the task can process inputs.
        for (const auto &backend : runtime_->backends) {
            backend.set_runtime_block(reason);
        }
    }

    if (!runtime_ || !lock_inputs()) return false;

    const bool changed =
        runtime_->inputs.activity_generation != activity.generation;
    if (changed) {
        runtime_->inputs.activity = activity;
        runtime_->inputs.activity_generation = activity.generation;
    }

    unlock_inputs();
    if (changed) wake();
    return true;
}

void ExportTask::publish_network(const NetworkSnapshot &network) {
    if (!runtime_) return;
    if (!lock_inputs()) return;

    const bool changed =
        runtime_->inputs.network_generation != network.generation;
    if (changed) {
        runtime_->inputs.network = network;
        runtime_->inputs.network_generation = network.generation;
    }

    unlock_inputs();
    if (changed) wake();
}

void ExportTask::defer_idle_until(ExportEndpoint endpoint, uint32_t until_ms) {
    if (!runtime_) return;
    if (!runtime_->backends.find(endpoint)) return;
    if (!lock_inputs()) return;

    const size_t index = static_cast<size_t>(endpoint);
    runtime_->inputs.defer_until_ms[index] = until_ms;
    runtime_->inputs.defer_changed[index] = true;

    unlock_inputs();
    wake();
}

bool ExportTask::request(const ExportRequest &request) {
    if (storage_suspend_requested_.load() || !runtime_) return false;
    const auto *backend = runtime_->backends.find(request.endpoint);
    if (!backend || !request.supported(backend->definition())) return false;
    if (!lock_inputs()) return false;

    if (storage_suspend_requested_.load()) {
        unlock_inputs();
        return false;
    }

    Command &command = runtime_->inputs.command;
    if (command.sequence != 0) {
        const ExportRequest &queued = command.request;
        const bool already_queued =
            queued.test == request.test &&
            queued.endpoint == request.endpoint &&
            queued.operation == request.operation &&
            queued.reason == request.reason &&
            queued.session_days == request.session_days &&
            strcmp(queued.day, request.day) == 0 &&
            strcmp(queued.oximetry_source, request.oximetry_source) == 0;
        unlock_inputs();

        if (already_queued) return true;

        if (status_lock_ &&
            xSemaphoreTake(status_lock_, pdMS_TO_TICKS(20)) == pdTRUE) {
            runtime_->control_status.command_drops++;
            xSemaphoreGive(status_lock_);
        }
        return false;
    }

    command.request = request;
    command.sequence = next_command_sequence_++;
    if (next_command_sequence_ == 0) next_command_sequence_++;

    work_reservation_.fetch_or(command.claim(runtime_->inputs.activity.hold_export_history()));
    unlock_inputs();
    if (request.test) {
        wake();
        return true;
    }

    const auto incoming = backend->definition().rule(
        request.operation, request.reason)->work;
    for (const auto &other : runtime_->backends) {
        const auto status = other.status();
        if (status.maintenance_pending && status.can_preempt(incoming)) {
            other.cancel(ExportReason::Maintenance);
        }
    }
    wake();
    return true;
}

void ExportTask::cancel_maintenance(ExportEndpoint endpoint) {
    if (!runtime_) return;

    const auto *backend = runtime_->backends.find(endpoint);
    if (backend) backend->cancel(ExportReason::Maintenance);
    wake();
}

bool ExportTask::cancel_post_therapy(std::optional<ExportRequest> &withdrawn) {
    if (!runtime_ || !lock_inputs(0)) return false;

    // Only the coordinator can reschedule work the engine hasn't seen.
    withdrawn.reset();
    auto &request = runtime_->inputs.command.request;
    if (request.reason == ExportReason::PostTherapy || request.shares_turn()) {
        withdrawn = std::move(request);
        runtime_->inputs.command = Command();
    }
    unlock_inputs();

    for (const auto &backend : runtime_->backends) {
        backend.cancel(ExportReason::PostTherapy);
    }
    wake();
    return true;
}

bool ExportTask::take_inputs(PublishedInputs &out) {
    if (!runtime_) return false;
    if (!lock_inputs()) return false;

    out = runtime_->inputs;
    // Deferring one endpoint must not replay another's expired deadline.
    runtime_->inputs.defer_changed.fill(false);
    unlock_inputs();
    return true;
}

const char *ExportTask::activity_block_reason(const ActivitySnapshot &activity) {
    if (activity.therapy_active) return "therapy";
    if (activity.edf_finalization_pending) return "edf_finalization";
    if (activity.realtime_stream_active) return "realtime";
    if (activity.foreground_report_demand) return "report";
    if (activity.ota_install_active) return "firmware";
    return nullptr;
}

void ExportTask::update_network_ready(const NetworkSnapshot &network,
                                      uint32_t now_ms) {
    if (!network.ipv4_ready) {
        network_ready_since_ms_ = 0;
        network_ready_ = false;
        return;
    }

    if (network_ready_since_ms_ == 0) {
        network_ready_since_ms_ = now_ms == 0 ? 1 : now_ms;
        network_ready_ = false;
        return;
    }

    // Once settled, only a new network generation starts another wait.
    if (!network_ready_) {
        network_ready_ = millis_elapsed_at_least(
            now_ms, network_ready_since_ms_, AC_EXPORT_NETWORK_SETTLE_MS);
    }
}

void ExportTask::apply_inputs(const PublishedInputs &inputs,
                              uint32_t now_ms) {
    if (inputs.config_generation != applied_config_generation_) {
        runtime_->smb.configure(inputs.config);
        runtime_->nfs.configure(inputs.config);
        runtime_->sleephq.configure(inputs.config.sleephq);
        runtime_->aerivue.configure(inputs.config.aerivue, inputs.aerivue_generation);
        runtime_->breathingroom.configure(inputs.config.breathingroom, inputs.breathingroom_generation);
        applied_config_generation_ = inputs.config_generation;
    }

    if (inputs.network_generation != applied_network_generation_) {
        network_ready_since_ms_ = 0;
        network_ready_ = false;
        applied_network_generation_ = inputs.network_generation;
    }
    update_network_ready(inputs.network, now_ms);

    if (inputs.activity_generation != applied_activity_generation_) {
        activity_block_ = activity_block_reason(inputs.activity);
        hold_history_ = inputs.activity.hold_export_history() && !activity_block_;
        applied_activity_generation_ = inputs.activity_generation;
    }

    for (const auto &backend : runtime_->backends) {
        const size_t index = static_cast<size_t>(backend.definition().id);
        if (inputs.defer_changed[index]) {
            backend.defer_idle_work_until(inputs.defer_until_ms[index]);
        }
        backend.set_network_available(network_ready_);
    }
}

bool ExportTask::apply_command(const Command &command) {
    if (command.sequence == 0) return true;

    const auto *destination = runtime_->backends.find(command.request.endpoint);
    if (!destination || !destination->status().configured) {
        finish_command(command, true);
        return true;
    }

    for (const auto &backend : runtime_->backends) {
        const auto status = backend.status();
        if (!status.busy()) continue;

        if (!status.admits_while_busy(command.request) || status.durable_state_pending) return false;

        // A manual SMB or NFS check enters Working as soon as the engine accepts it.
        // Keep it in the command slot until the current transfer has yielded.
        if (command.request.saved_check() && status.executing()) return false;
    }

    // Cancellation can withdraw the command after take_inputs(). Hand it
    // off under the same lock. Engines defer network and storage I/O to step().
    if (!lock_inputs(0)) return false;
    auto &queued = runtime_->inputs.command;
    const bool current = queued.sequence == command.sequence;
    const bool accepted = current && destination->request(command.request);
    if (accepted) queued = Command();
    unlock_inputs();
    return !current || accepted;
}

ExportStep ExportTask::step_connection_test(const Command &command, bool admitted) {
    // Keep the command slot until the network operation finishes. No configured
    // endpoint is required, and no retry or backfill is scheduled for a draft.
    auto &test = *command.request.test;
    const auto *backend = runtime_->backends.find(command.request.endpoint);
    for (const auto &other : runtime_->backends) {
        if (other.status().busy()) {
            copy_cstr(test.result.error, sizeof(test.result.error), "export_busy");
            finish_command(command, true);
            return ExportStep::Idle;
        }
    }

    if (!admitted || activity_block_ || !network_ready_) {
        copy_cstr(test.result.error, sizeof(test.result.error),
                  network_ready_ ? "export_busy" : "network_unavailable");
    }

    const auto step = backend->test_connection(test);
    if (step == ExportStep::Idle) finish_command(command, false);
    return step;
}

void ExportTask::finish_command(const Command &command, bool failed) {
    if (!runtime_ || !input_lock_ ||
        xSemaphoreTake(input_lock_, portMAX_DELAY) != pdTRUE) {
        return;
    }

    if (runtime_->inputs.command.sequence == command.sequence) {
        runtime_->inputs.command = Command();
    }

    xSemaphoreGive(input_lock_);
    if ((failed || command.request.test) && status_lock_ &&
        xSemaphoreTake(status_lock_, portMAX_DELAY) == pdTRUE) {
        if (failed) runtime_->control_status.command_failures++;
        if (command.request.test) runtime_->published.test = command.request.test->result;
        xSemaphoreGive(status_lock_);
    }
}

ExportStep ExportTask::step_endpoint(const ExportRequest *waiting) {
    const auto &backends = runtime_->backends;
    const uint32_t now_ms = millis();
    const bool expired = now_ms - turn_started_ms_ >= AC_BACKGROUND_TURN_MS;
    size_t running = backends.count;
    bool can_yield = false;
    bool check = false;
    size_t history = backends.count;
    bool resume = false;
    size_t priority = backends.count;

    for (size_t i = 0; i < backends.count; ++i) {
        const size_t index = (next_idle_endpoint_ + i) % backends.count;
        const auto status = backends[index].status();
        // A receipt still owns the atomic writer even after a transfer ends.
        if (status.durable_state_pending) return backends[index].step();

        // The target may have acquired work since the last published status.
        // Yield only if releasing the connection would let the check run.
        if (waiting && waiting->saved_check() && waiting->endpoint == status.definition->id) {
            check = !status.busy() || status.admits_while_busy(*waiting);
        }

        if (status.state == ExportState::Working) {
            running = index;
            can_yield = status.shares_turn;
            continue;
        }

        if (status.shares_turn) {
            if (activity_block_ || !status.history_ready(now_ms)) continue;

            // A short check can interrupt a turn with other uploads already queued.
            const bool interrupted = index == turn_endpoint_ && status.state == ExportState::Paused;
            if (history == backends.count || (interrupted && !expired)) {
                history = index;
                resume = interrupted;
            }
            continue;
        }

        const bool due = millis_deadline_reached(now_ms, status.retry_due_ms);
        const bool ready = !activity_block_ && status.configured && status.network_available;
        if ((due || (ready && status.awaiting())) && priority == backends.count) {
            priority = index;
        }
    }

    // Ask for a handoff, never interrupt a transfer or a receipt write.
    // The engine stays Working until it has released its connection.
    if (running != backends.count) {
        if (can_yield) next_idle_endpoint_ = (running + 1) % backends.count;
        const bool peer = history != backends.count || priority != backends.count;
        const bool yield_turn = can_yield && !activity_block_ && network_ready_ &&
                                (hold_history_ || check || (peer && expired));
        return backends[running].step(yield_turn);
    }

    // The fallback step can also resume a paused destination.
    if (hold_history_ && priority == backends.count) return ExportStep::Idle;

    // Checks do not consume a destination's place in the rotation or give
    // the interrupted backfill another five minutes when it resumes.
    if (history != backends.count) {
        if (priority != backends.count) return backends[priority].step();
        if (!resume) {
            turn_endpoint_ = history;
            turn_started_ms_ = now_ms;
        }
        return backends[history].step();
    }

    const size_t selected = priority == backends.count ? next_idle_endpoint_ : priority;
    next_idle_endpoint_ = (selected + 1) % backends.count;
    return backends[selected].step();
}

uint32_t ExportTask::next_wait_ms(const PublishedInputs &inputs, ExportStep result) const {
    const uint32_t active_wait = result == ExportStep::Working
        ? AC_EXPORT_TASK_WORK_TICK_MS : AC_EXPORT_TASK_BUSY_RECHECK_MS;

    bool busy = result == ExportStep::Waiting || inputs.command.sequence != 0 ||
                (inputs.network.ipv4_ready && !network_ready_);

    // A blocking step can consume part or all of another engine's backoff.
    const uint32_t now_ms = millis();
    uint32_t wait_ms = AC_EXPORT_TASK_IDLE_TICK_MS;
    for (const auto &backend : runtime_->backends) {
        const auto status = backend.status();
        // Rotation no longer wakes the worker by deferring its peers on
        // every main loop. A pending SD operation can finish in one tick.
        if (status.executing()) return status.shares_turn ? AC_EXPORT_HISTORY_TICK_MS : active_wait;
        if (hold_history_ && status.shares_turn) continue;

        busy = busy || status.busy();

        if (!status.retry_due_ms) continue;
        if (millis_deadline_reached(now_ms, status.retry_due_ms)) {
            // A step waiting for a lock must not spin on an expired timer.
            if (result != ExportStep::Waiting) wait_ms = 0;
        } else {
            wait_ms = std::min(wait_ms, status.retry_due_ms - now_ms);
        }
    }

    if (result == ExportStep::Working) return AC_EXPORT_TASK_WORK_TICK_MS;
    return busy ? std::min(wait_ms, AC_EXPORT_TASK_BUSY_RECHECK_MS) : wait_ms;
}

bool ExportTask::publish_work_claim() {
    if (!runtime_ || !lock_inputs(0)) return false;

    const auto &command = runtime_->inputs.command;
    bool active = command.request.test != nullptr;
    bool pending = false;
    bool history = false;
    for (const auto &backend : runtime_->backends) {
        const auto status = backend.status();
        active = active || status.executing();
        if (status.shares_turn) history = history || status.awaiting();
        else pending = pending || status.awaiting();
    }

    // Parked work still reserves the next network turn ahead of a scheduled
    // update check. Only release the card once all active I/O has drained.
    uint8_t claim = active ? ExportDemand | EndpointActive : 0;
    if (network_ready_ && !activity_block_) {
        claim |= command.claim(hold_history_);
        if (pending) claim |= ExportDemand;
        if (history) claim |= hold_history_ ? ParkedWork : ExportDemand;
    }

    uint8_t current = work_reservation_.load();
    uint8_t next;
    do {
        next = static_cast<uint8_t>(current & ~(ExportDemand | EndpointActive | ParkedWork));
        next |= claim;
    } while (!work_reservation_.compare_exchange_weak(current, next));
    unlock_inputs();
    return true;
}

void ExportTask::publish_status() {
    if (!runtime_) return;

    if (!lock_inputs()) return;
    const auto &command = runtime_->inputs.command;
    const uint32_t next_sequence = next_command_sequence_;
    const bool command_pending = command.sequence != 0;
    const bool queued = command_pending && !command.request.test;
    const auto destination = command.request.endpoint;
    const bool history = command.request.shares_turn();
    unlock_inputs();

    if (!status_lock_ ||
        xSemaphoreTake(status_lock_, pdMS_TO_TICKS(20)) != pdTRUE) {
        return;
    }

    ExportTaskControlSnapshot &control = runtime_->control_status;
    auto &published = runtime_->published;
    const auto &shq = runtime_->input_snapshot.config.sleephq;

    control.initialized = true;
    control.task_started = task_ != nullptr;
    control.network_ready = network_ready_;
    control.runtime_blocked = activity_block_ != nullptr;
    control.command_pending = command_pending;
    runtime_->published_next_sequence = next_sequence;

    published.sleephq.enabled = shq.enabled;

    copy_cstr(published.sleephq.sleephq_team_id,
              sizeof(published.sleephq.sleephq_team_id), shq.team_id);
    copy_cstr(published.sleephq.sleephq_device_id,
              sizeof(published.sleephq.sleephq_device_id), shq.device_id);

    const char *active_export = nullptr;
    control.busy = command_pending;
    control.order.count = 0;
    for (const auto &backend : runtime_->backends) {
        const auto status = backend.status();
        const auto id = backend.definition().id;
        control.order.ids[control.order.count++] = id;
        control.endpoint(id) = status;
        if (status.executing()) active_export = backend.definition().name;
        control.busy = control.busy || status.busy();
    }
    control.active = active_export != nullptr;

    // Apply the worker's gates only to the published copy. Each engine
    // owns its local waits and keeps its cursor and request reason.
    const bool usb = storage_suspend_requested_.load();
    const bool checking = work_reservation_.load() & UpdateCheck;
    const auto publish_sync = [&](ExportEndpoint id, const auto &engine, auto &out) {
        out = engine.status();
        const auto &job = control.endpoint(id);
        out.check_deferred = out.check_deferred || !control.accepts({id, ExportOperation::Check});
        if (job.executing()) return;

        // A command can be waiting in our slot before engine admission.
        const bool in_slot = queued && destination == id && job.ready() && job.configured;
        if (in_slot) {
            out.pending = true;
            out.state = ExportState::Pending;
        }

        if (job.state == ExportState::Error && job.retry_due_ms) {
            out.wait_reason = !strcmp(out.last_error, "tls_heap_guard") ? "tls_heap" : "retry";
        } else if (out.state == ExportState::Pending || out.state == ExportState::Paused) {
            if (usb) out.wait_reason = "storage_usb";
            else if (activity_block_) out.wait_reason = activity_block_;
            else if (!network_ready_) out.wait_reason = "network";
            else if (checking) out.wait_reason = "update_check";
            else if (hold_history_ && (in_slot ? history : job.shares_turn)) out.wait_reason = "report";
            else if (active_export) out.wait_reason = active_export;
            else if (!out.wait_reason) out.wait_reason = "queued";
        } else {
            out.wait_reason = nullptr;
        }
    };

    publish_sync(ExportEndpoint::Smb, runtime_->smb, published.smb);
    publish_sync(ExportEndpoint::Nfs, runtime_->nfs, published.nfs);
    publish_sync(ExportEndpoint::SleepHq, runtime_->sleephq, published.sleephq.sync);
    publish_sync(ExportEndpoint::Aerivue, runtime_->aerivue, published.aerivue);
    publish_sync(ExportEndpoint::BreathingRoom, runtime_->breathingroom, published.breathingroom);

    xSemaphoreGive(status_lock_);
}

bool ExportTask::endpoint_work_claimed() const {
    return (work_reservation_.load() & ExportDemand) != 0;
}

bool ExportTask::try_begin_update_check(bool manual) {
    uint8_t current = work_reservation_.load();
    const uint8_t blocked = EndpointStep | EndpointActive | UpdateCheck |
                            (manual ? 0 : ExportDemand | ParkedWork);
    while ((current & blocked) == 0) {
        if (work_reservation_.compare_exchange_weak(
                current, static_cast<uint8_t>(current | UpdateCheck))) {
            return true;
        }
    }
    return false;
}

void ExportTask::end_update_check() {
    work_reservation_.fetch_and(static_cast<uint8_t>(~UpdateCheck));
    wake();
}

bool ExportTask::try_begin_endpoint_step() {
    uint8_t current = work_reservation_.load();
    while ((current & UpdateCheck) == 0) {
        if (work_reservation_.compare_exchange_weak(
                current, static_cast<uint8_t>(current | EndpointStep))) {
            return true;
        }
    }
    return false;
}

ExportTaskControlSnapshot ExportTask::control_snapshot() const {
    ExportTaskControlSnapshot out;
    uint32_t next_sequence = 0;
    if (runtime_ && status_lock_ &&
        xSemaphoreTake(status_lock_, pdMS_TO_TICKS(20)) == pdTRUE) {
        out = runtime_->control_status;
        next_sequence = runtime_->published_next_sequence;
        xSemaphoreGive(status_lock_);
    }

    if (runtime_ && lock_inputs()) {
        // A command can enter and leave the slot between publications.
        // Wait for the engine status covering that command before admission.
        out.command_pending = out.command_pending || next_sequence != next_command_sequence_;
        out.busy = out.busy || out.command_pending;
        unlock_inputs();
    }
    return out;
}

bool ExportTask::status_snapshot(ExportStatusSnapshot &out) const {
    if (!runtime_ || !status_lock_ ||
        xSemaphoreTake(status_lock_, pdMS_TO_TICKS(20)) != pdTRUE) {
        return false;
    }

    out = runtime_->published;
    xSemaphoreGive(status_lock_);
    return true;
}

template <class Status>
Status ExportTask::published_status(Status ExportStatusSnapshot::*member) const {
    Status out;
    if (runtime_ && status_lock_ &&
        xSemaphoreTake(status_lock_, pdMS_TO_TICKS(20)) == pdTRUE) {
        out = runtime_->published.*member;
        xSemaphoreGive(status_lock_);
    }
    return out;
}

StorageSyncStatus ExportTask::file_status(ExportEndpoint endpoint) const {
    if (endpoint == ExportEndpoint::Smb) return published_status(&ExportStatusSnapshot::smb);
    if (endpoint == ExportEndpoint::Nfs) return published_status(&ExportStatusSnapshot::nfs);
    return {};
}

ExportSleepHqStatusSnapshot ExportTask::sleephq_status() const {
    return published_status(&ExportStatusSnapshot::sleephq);
}

CloudSyncStatus ExportTask::cloud_status(ExportEndpoint endpoint) const {
    return published_status(endpoint == ExportEndpoint::BreathingRoom
        ? &ExportStatusSnapshot::breathingroom : &ExportStatusSnapshot::aerivue);
}

#if AC_STACK_PROFILE_ENABLED
uint32_t ExportTask::stack_high_water_bytes() const {
    return task_ ? uxTaskGetStackHighWaterMark(task_) : 0;
}
#endif

void ExportTask::wake() {
    if (task_) xTaskNotifyGive(task_);
}

void ExportTask::task_entry(void *context) {
    static_cast<ExportTask *>(context)->run();
}

void ExportTask::set_storage_suspended(bool suspended) {
    if (storage_suspend_requested_.exchange(suspended) == suspended) return;
    if (suspended && runtime_) {
        for (const auto &backend : runtime_->backends) {
            backend.set_runtime_block("storage_usb");
        }
    }
    wake();
}

void ExportTask::run() {
    for (;;) {
        PublishedInputs &inputs = runtime_->input_snapshot;
        if (!take_inputs(inputs)) {
            ulTaskNotifyTake(pdTRUE,
                             pdMS_TO_TICKS(AC_EXPORT_TASK_BUSY_RECHECK_MS));
            continue;
        }

        const uint32_t now_ms = millis();
        apply_inputs(inputs, now_ms);
        if (storage_suspend_requested_.load()) {
            if (inputs.command.request.test) {
                auto &result = inputs.command.request.test->result;
                copy_cstr(result.error, sizeof(result.error), "export_busy");
            }
            if (!storage_paused_.load()) {
                bool released = true;
                for (const auto &backend : runtime_->backends) {
                    released = backend.release_media() && released;
                }
                if (released) {
                    // Keep a history request queued just before USB took
                    // ownership. Its destination has not seen it yet.
                    if (!inputs.command.request.shares_turn()) finish_command(inputs.command, false);
                    if (publish_work_claim()) {
                        work_reservation_.fetch_and(static_cast<uint8_t>(~EndpointStep));
                        publish_status();
                        storage_paused_.store(true);
                    }
                }
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
            continue;
        }
        storage_paused_.store(false);

        // Block run startup, but still let engines publish due retries and
        // process cancellation/configuration while a check is shutting down.
        const bool admitted = try_begin_endpoint_step();
        const char *block = activity_block_ ? activity_block_ : (admitted ? nullptr : "update_check");
        for (const auto &backend : runtime_->backends) {
            backend.set_runtime_block(block);
        }

        // A saved share check enters Working on dispatch. Keep it in the
        // command slot until the update checker releases its reservation.
        const bool testing = bool(inputs.command.request.test);
        const bool defer_check = !admitted && inputs.command.manual_check();
        const bool waiting = !testing && (defer_check || !apply_command(inputs.command));

        const ExportStep result = testing
            ? step_connection_test(inputs.command, admitted)
            : step_endpoint(waiting ? &inputs.command.request : nullptr);
        const bool claim_published = publish_work_claim();
        if (admitted && claim_published) {
            work_reservation_.fetch_and(static_cast<uint8_t>(~EndpointStep));
        }
        publish_status();

        const uint32_t delay_ms = next_wait_ms(inputs, result);
        ulTaskNotifyTake(pdTRUE, std::max<TickType_t>(1, pdMS_TO_TICKS(delay_ms)));
    }
}

}  // namespace aircannect
