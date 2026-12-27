#include "aerivue_sync_engine.h"

#include <algorithm>
#include <string.h>

#include "debug_log.h"
#include "export_upload_reader.h"
#include "hex_util.h"
#include "json_util.h"
#include "large_json_allocator.h"
#include "runtime_clock.h"
#include "storage_export_state_batch.h"
#include "string_util.h"
#include "version.h"

namespace aircannect {
namespace {

using Phase = AerivueImport::Phase;
using File = AerivueBatch::File;
using Outcome = AerivueBatch::Outcome;

constexpr uint32_t PollMs = 2000;

}  // namespace

void AerivueSyncEngine::begin(StorageScanPort &scan, StorageReadPort &read, StorageStreamPort &stream,
                               StorageAtomicWritePort &write, StoragePathPort &path) {
    inventory_.begin(scan, read);
    io_.begin(read, write, path);
    stream_ = &stream;
}

void AerivueSyncEngine::set_oximetry_sources(OximetryExportPlan::DayProvider originals,
                                             OximetryExportPlan::SavedSensor saved_sensor) {
    originals_ = originals;
    saved_sensor_ = saved_sensor;
}

uint32_t AerivueSyncEngine::invalidate_account() {
    // The input publisher holds the task input lock. Zero means unchecked.
    auto next = requested_generation_.load() + 1;
    if (!next) ++next;
    requested_generation_.store(next);
    return next;
}

void AerivueSyncEngine::configure(const AerivueExportConfig &config, uint32_t generation) {
    const bool preferences_changed = strcmp(config_.oximetry_source, config.oximetry_source) ||
                                     config_.prefer_oximetry_bin != config.prefer_oximetry_bin;
    config_ = config;
    if (generation == status_.config_generation) {
        if (preferences_changed) {
            rearm_oximetry();
            if (sync_ && sync_->reason == ExportReason::Oximetry) cancel_automatic_sync();
        }
        return;
    }

    reset_run();
    sync_.reset();
    selection_ = {};
    account_ = {};
    resume_after_check_ = false;
    retry_attempt_ = 0;
    const bool online = status_.network_available;
    status_ = {};
    status_.network_available = online;
    status_.config_generation = generation;
    status_.enabled = config.enabled;
    status_.configured = config.enabled && config.key[0];
    status_.state = status_.configured ? ExportState::Idle : ExportState::Disabled;
    rearm_oximetry();
}

void AerivueSyncEngine::rearm_oximetry() {
    if (!++oximetry_generation_) ++oximetry_generation_;
    status_.oximetry_generation = originals_ && config_.oximetry_source[0] ? oximetry_generation_ : 0;
    status_.prefer_oximetry_bin = config_.prefer_oximetry_bin;
    status_.oximetry_deadline = 0;
    if (!status_.oximetry_generation) status_.oximetry_refusal = {};
}

bool AerivueSyncEngine::current() const {
    return background_operation_result_current(
        status_.config_generation, requested_generation_.load(), blocked_.load());
}

BackgroundOperationControl AerivueSyncEngine::operation(bool draft) {
    BackgroundOperationControl op;
    op.started_ms = millis();
    op.timeout_ms = 30000;
    op.ctx = this;

    if (draft) {
        op.should_abort = [](void *ctx) {
            return static_cast<AerivueSyncEngine *>(ctx)->blocked_.load();
        };
    } else {
        op.should_abort = [](void *ctx) {
            return !static_cast<AerivueSyncEngine *>(ctx)->current();
        };
    }

    return op;
}

bool AerivueSyncEngine::take_request() {
    // At most 120 calls in a burst, then 4800 per hour. This leaves
    // headroom below the key's rolling limit of 5000 calls per hour.
    constexpr uint32_t per_call_ms = 750;
    const uint32_t now = millis();
    const uint32_t elapsed = now - last_budget_ms_;
    last_budget_ms_ = now;
    request_debt_ms_ -= std::min(request_debt_ms_, elapsed);
    if (request_debt_ms_ >= 120 * per_call_ms) return false;

    request_debt_ms_ += per_call_ms;
    return true;
}

ExportStep AerivueSyncEngine::test_connection(ExportConnectionTest &test) {
    auto &error = test.result.error;
    if (error[0]) return ExportStep::Idle;

    if (!take_request()) {
        copy_cstr(error, sizeof(error), "rate_limited");
        return ExportStep::Idle;
    }

    AerivueClient client;
    AerivueAccount draft;
    const auto op = operation(true);
    if (!client.check_account(test.config.aerivue.key, draft, &op)) {
        copy_cstr(error, sizeof(error), client.last_error());
    }
    return ExportStep::Idle;
}

bool AerivueSyncEngine::request_check() {
    if (!status_.configured || status_.state == ExportState::Working) return false;

    // A manual check must not replace a pending import or shorten Retry-After.
    if (work_ != Work::Check && (status_.pending || status_.state == ExportState::Error)) {
        resume_after_check_ = true;
    }

    work_ = Work::Check;
    if (status_.retry_due_ms && !strcmp(status_.last_error, "http_429") &&
        !millis_deadline_reached(millis(), status_.retry_due_ms)) return true;

    status_.pending = true;
    status_.state = ExportState::Pending;
    status_.checking = true;
    status_.retry_due_ms = 0;
    return true;
}

bool AerivueSyncEngine::request_import(AerivueBatch selection) {
    if (!stream_ || !status_.configured || status_.pending ||
        status_.completed_check_generation != status_.config_generation) return false;

    if (status_.retry_due_ms) return selection.files.empty();
    selection_ = std::move(selection);
    work_ = Work::Read;
    status_.pending = true;
    status_.state = ExportState::Pending;
    return true;
}

bool AerivueSyncEngine::request_sync(const ExportRequest &request) {
    if (!status_.configured || status_.pending) return false;
    if (request.reason == ExportReason::Oximetry && !status_.oximetry_generation) return true;

    // A stop can arrive before startup checks or during a backoff. Do not
    // hold the shared command slot waiting for this account to become ready.
    if (status_.state == ExportState::Error) {
        if (request.reason == ExportReason::Oximetry) rearm_oximetry();
        Log::logf(CAT_EXPORT, LOG_INFO, "[AERIVUE] sync deferred error=%s\n", status_.last_error);
        return true;
    }

    // A therapy start before admission applies only to the previous run.
    cancel_automatic_.store(false);
    sync_ = request;

    if (status_.completed_check_generation != status_.config_generation) {
        resume_after_check_ = true;
        return request_check();
    }

    return request_import();
}

ExportStep AerivueSyncEngine::check_account() {
    if (!take_request()) return ExportStep::Waiting;

    AerivueAccount account;
    const auto op = operation();
    const bool ok = client_.check_account(config_.key, account, &op);
    if (!current()) {
        status_.state = ExportState::Pending;
        return ExportStep::Waiting;
    }
    if (!ok) return remote_failure();

    if (resume_after_check_ && account_.fingerprint != account.fingerprint) selection_ = {};
    account_ = account;
    char hex[65];
    hex_encode(account.fingerprint.data(), account.fingerprint.size(), hex, sizeof(hex), HexCase::Lower);
    storage_append_child_path("/aircannect/sync/aerivue", hex, account_dir_, sizeof(account_dir_));
    storage_append_child_path(account_dir_, "inflight.state", journal_path_, sizeof(journal_path_));

    status_.completed_check_generation = status_.config_generation;
    status_.last_check_epoch = storage_export_current_epoch_seconds_or_zero();
    status_.checking = false;
    Log::logf(CAT_EXPORT, LOG_INFO, "[AERIVUE] check ok\n");

    if (resume_after_check_) {
        resume_after_check_ = false;
        return next(Work::Read);
    }
    return complete();
}

ExportStep AerivueSyncEngine::next(Work work) {
    work_ = work;
    if (work == Work::Upload) {
        const auto &files = journal_.batch.files;
        while (cursor_ < files.size() && files[cursor_].outcome != Outcome::Pending) ++cursor_;
        copy_cstr(status_.current_path, sizeof(status_.current_path),
                  cursor_ < files.size() ? journal_.batch.path(files[cursor_]) : "");
    }
    return ExportStep::Working;
}

void AerivueSyncEngine::reset_run() {
    client_.disconnect();
    planner_.reset();
    oximetry_.reset();
    inventory_.reset();
    prepared_.reset();
    io_.reset();
    reading_.reset();
    writing_.reset();
    status_.durable_state_pending = false;
    status_.current_path[0] = 0;
    receipt_path_[0] = 0;

    journal_ = {};
    cursor_ = 0;
    saved_ = selected_ = preparing_ = changed_ = deferred_ = false;
    poll_due_ = poll_started_ = 0;
    if (work_ != Work::Check) work_ = Work::Read;
}

bool AerivueSyncEngine::release_media() {
    if (status_.durable_state_pending) {
        persist();
        if (status_.durable_state_pending) return false;
    }

    reset_run();
    if (status_.state == ExportState::Working) status_.state = ExportState::Pending;
    return true;
}

ExportStep AerivueSyncEngine::complete() {
    reset_run();
    sync_.reset();
    retry_attempt_ = 0;
    status_.last_error[0] = 0;
    status_.updated_ms = millis();
    status_.checking = false;
    status_.pending = false;
    status_.state = ExportState::Idle;
    return ExportStep::Idle;
}

ExportStep AerivueSyncEngine::finish_sync() {
    status_.last_sync_epoch = storage_export_current_epoch_seconds_or_zero();
    status_.last_sync_files_uploaded = status_.files_uploaded;
    status_.last_sync_bytes_uploaded = status_.bytes_uploaded;

    // Checks, interrupted runs and work for another day cannot clear a refusal.
    if (sync_ && !saw_refusal_) {
        auto &refusal = sync_->reason == ExportReason::Oximetry
            ? status_.oximetry_refusal : status_.cpap_refusal;
        const auto &days = sync_->session_days;
        const bool covered = sync_->reason == ExportReason::PostTherapy
            ? days && std::find(days->begin(), days->end(), refusal.day) != days->end()
            : !*sync_->day || !strcmp(sync_->day, refusal.day);

        if (covered) refusal = {};
    }
    return complete();
}

void AerivueSyncEngine::note_refusal(const char *reason) {
    const auto &batch = journal_.batch;
    auto &refusal = batch.oximetry() ? status_.oximetry_refusal : status_.cpap_refusal;
    if (sync_ && (sync_->reason == ExportReason::Oximetry) == batch.oximetry()) saw_refusal_ = true;
    copy_cstr(refusal.day, sizeof(refusal.day), batch.day);

    // Keep the full explanation in the receipt. The status also goes to
    // the console and SSE, so omit account details and bound the excerpt.
    if (!reason || !*reason || strchr(reason, '@') || strstr(reason, "avu_") ||
        (*config_.key && strstr(reason, config_.key))) {
        reason = "refused";
    }
    size_t n = std::min(strlen(reason), sizeof(refusal.reason) - 1);
    while (n && (reason[n] & 0xc0) == 0x80) --n;
    for (size_t i = 0; i < n; ++i) {
        refusal.reason[i] = static_cast<unsigned char>(reason[i]) < 32 ? ' ' : reason[i];
    }
    refusal.reason[n] = 0;
}

void AerivueSyncEngine::note_saved_refusal(const StorageExportInventory::RejectedFile &file) {
    const char *details = strchr(file.record.c_str(), '\n');
    LargeJsonAllocator allocator;
    JsonDocument doc(&allocator);
    const bool parsed = details && !deserializeJson(doc, details + 1);
    note_refusal(parsed ? doc["reason"].as<const char *>() : nullptr);
}

ExportStep AerivueSyncEngine::fail(const char *error, uint32_t delay) {
    copy_cstr(status_.last_error, sizeof(status_.last_error), error);
    status_.last_failure_epoch = storage_export_current_epoch_seconds_or_zero();
    status_.updated_ms = millis();
    status_.checking = false;
    const bool denied = !strcmp(error, "http_401") || !strcmp(error, "http_403");
    if (work_ == Work::Check || denied) status_.completed_check_generation = 0;

    if (!denied) {
        if (!delay) delay = export_retry_backoff_ms(retry_attempt_);
        if (retry_attempt_ < UINT8_MAX) ++retry_attempt_;
        status_.retry_due_ms = nonzero_millis(millis() + delay);
    } else {
        sync_.reset();
        resume_after_check_ = false;
    }

    Log::logf(CAT_EXPORT, LOG_WARN,
              "[AERIVUE] %s failed error=%s retry_ms=%lu\n",
              work_ == Work::Check ? "check" : "import", status_.last_error,
              static_cast<unsigned long>(delay));

    reset_run();
    status_.state = ExportState::Error;
    status_.pending = false;
    return ExportStep::Idle;
}

ExportStep AerivueSyncEngine::remote_failure() {
    if (!current()) {
        release_media();
        return ExportStep::Waiting;
    }

    const char *error = client_.last_error();
    uint32_t delay = client_.retry_after_ms();
    if (!delay && !retry_attempt_ && work_ != Work::Check &&
        (client_.dropped() || !strcmp(error, "response_header_failed") ||
         !strcmp(error, "response_incomplete") || !strcmp(error, "http_404"))) {
        delay = PollMs;
    }
    return fail(error, delay);
}

ExportStep AerivueSyncEngine::step() try {
    if (status_.durable_state_pending) return persist();

    if (cancel_automatic_.exchange(false) && sync_ && sync_->reason != ExportReason::Manual) {
        // A new therapy supersedes the old stop and its idle pass. Keep the
        // journal and any server cooldown. The next stop rearms backfill.
        if (sync_->reason == ExportReason::Oximetry) rearm_oximetry();
        sync_.reset();
        if (work_ == Work::Check) {
            resume_after_check_ = false;
        } else if (status_.retry_due_ms) {
            work_ = Work::Select;
        } else {
            return complete();
        }
    }

    if (millis_deadline_reached(millis(), status_.retry_due_ms)) {
        status_.retry_due_ms = 0;
        status_.pending = true;
        status_.state = ExportState::Pending;
    }

    if (!status_.pending) return ExportStep::Idle;
    if (!status_.network_available || !current()) {
        if (status_.state == ExportState::Working) release_media();
        status_.state = ExportState::Pending;
        return ExportStep::Waiting;
    }

    if (status_.state == ExportState::Pending) {
        status_.state = ExportState::Working;
        status_.checking = work_ == Work::Check;
        status_.started_ms = millis();
        status_.files_uploaded = 0;
        status_.bytes_uploaded = 0;
        saw_refusal_ = false;
        if (sync_) {
            const auto reason = sync_->reason == ExportReason::PostTherapy ? "post_therapy"
                : sync_->reason == ExportReason::IdleBackfill ? "idle_backfill"
                : sync_->reason == ExportReason::Oximetry ? "oximetry" : "manual";
            Log::logf(CAT_EXPORT, LOG_INFO, "[AERIVUE] started reason=%s day=%s session_days=%u\n",
                      reason, *sync_->day ? sync_->day : "*",
                      unsigned(sync_->session_days ? sync_->session_days->size() : 0));
        }
        return ExportStep::Working;
    }

    switch (work_) {
        case Work::Check: return check_account();
        case Work::Read: return load();
        case Work::Decode: return decode();
        case Work::Select: return select();
        case Work::PlanCatalog:
        case Work::PlanDay: return load_plan();
        case Work::Plan: return plan();
        case Work::OximetryDay: return oximetry_day();
        case Work::OximetrySource: return oximetry_source();
        case Work::OximetryFile: return oximetry_file();
        case Work::Catalog:
        case Work::Day: return inventory();
        case Work::Inspect: return inspect();
        case Work::Create:
            if (!take_request()) return ExportStep::Waiting;
            if (!client_.create(config_.key, journal_.id, operation())) return remote_failure();

            journal_.phase = Phase::Receiving;
            Log::logf(CAT_EXPORT, LOG_INFO, "[AERIVUE] created id=%s day=%s files=%u\n",
                      journal_.id.text, journal_.batch.day, unsigned(journal_.batch.files.size()));
            return checkpoint(Work::Upload);

        case Work::Upload: return upload();
        case Work::Process:
            if (!take_request()) return ExportStep::Waiting;
            if (!client_.process(config_.key, journal_.id, operation())) return remote_failure();

            poll_started_ = millis();
            poll_due_ = nonzero_millis(poll_started_ + PollMs);
            return next(Work::Status);

        case Work::Status: return remote_status();
        case Work::VerifyMissing: return verify_missing();
        case Work::Receipts: return receipts();
        case Work::Remove:
        case Work::Quarantine: return persist();
    }
    return fail("invalid_phase");
} catch (const std::bad_alloc &) {
    return fail("allocation_failed");
}

ExportStep AerivueSyncEngine::load() {
    if (!io_.active()) {
        const auto admission = io_.request_read(journal_path_, AC_STORAGE_PREPARED_READ_MAX_BYTES,
                                                status_.config_generation);
        if (admission == OperationAdmission::Busy) return ExportStep::Waiting;
        if (admission != OperationAdmission::Accepted) return fail("journal_read_rejected");
    }

    const auto result = io_.poll();
    if (result == StorageFileClientResult::Waiting) return ExportStep::Waiting;
    if (result == StorageFileClientResult::Error) {
        if (strcmp(io_.error(), "storage_file_too_large")) return fail(io_.error());
        io_.reset();
        return next(Work::Quarantine);
    }

    prepared_ = io_.take_file();
    if (!prepared_.exists()) return next(Work::Select);
    if (!prepared_.size()) return next(Work::Quarantine);

    reading_ = LargeByteBuffer::allocate(prepared_.size());
    if (!reading_) return fail("journal_read_alloc");
    cursor_ = 0;
    return next(Work::Decode);
}

ExportStep AerivueSyncEngine::decode() {
    const auto wanted = std::min<size_t>(reading_->size() - cursor_, 4096);
    const auto read = prepared_.read(cursor_, reading_->data() + cursor_, wanted);
    if (read.state == PreparedByteReadState::Retry) return ExportStep::Waiting;
    if (read.state != PreparedByteReadState::Data || !read.bytes || read.bytes > wanted) {
        return fail("journal_read_failed");
    }

    cursor_ += read.bytes;
    if (cursor_ < reading_->size()) return ExportStep::Working;
    prepared_.reset();
    cursor_ = 0;

    const auto decoded = journal_.decode(storage_basename_from_path(account_dir_), *reading_);
    reading_.reset();
    if (decoded == AerivueImport::Decode::OutOfMemory) return fail("journal_decode_alloc");
    if (decoded == AerivueImport::Decode::Damaged) return next(Work::Quarantine);

    saved_ = true;
    if (sync_ && sync_->reason == ExportReason::PostTherapy) {
        const auto &days = sync_->session_days;
        const auto &batch = journal_.batch;
        const bool in_session = days && std::find(days->begin(), days->end(), batch.day) != days->end();

        if (batch.oximetry() || (*batch.day && !in_session)) {
            Log::logf(CAT_EXPORT, LOG_INFO, "[AERIVUE] import day=%s left for idle backfill\n",
                      batch.day);

            return complete();
        }
    }

    Log::logf(CAT_EXPORT, LOG_INFO, "[AERIVUE] resume id=%s day=%s phase=%s\n",
              journal_.id.text, journal_.batch.day, journal_.phase_name());
    if (journal_.terminal() || !*journal_.id.text) return next(Work::Catalog);
    return next(Work::Status);
}

ExportStep AerivueSyncEngine::checkpoint(Work after) {
    writing_ = journal_.encode(storage_basename_from_path(account_dir_));
    if (!writing_) return fail("journal_encode_failed");

    receipt_path_[0] = 0;
    next(after);
    return persist();
}

ExportStep AerivueSyncEngine::persist() {
    if (!io_.active()) {
        const auto generation = status_.config_generation;
        OperationAdmission admission;
        if (writing_) {
            admission = *receipt_path_
                ? inventory_.replace_receipt(io_, receipt_path_, writing_, generation)
                : io_.request_replace(journal_path_, writing_, generation);
        } else if (work_ == Work::Quarantine) {
            char name[64], diagnostic[AC_STORAGE_PATH_MAX];
            snprintf(name, sizeof(name), "inflight.bad-%llu-%lu",
                     static_cast<unsigned long long>(storage_export_current_epoch_seconds_or_zero()),
                     static_cast<unsigned long>(millis()));
            if (!storage_append_child_path(account_dir_, name, diagnostic, sizeof(diagnostic))) {
                return fail("journal_path_invalid");
            }
            admission = io_.request_move(journal_path_, diagnostic, generation);
        } else {
            admission = io_.request_remove(journal_path_, generation);
        }

        if (admission == OperationAdmission::Rejected) return fail("import_write_rejected");
        status_.durable_state_pending = true;
        if (admission == OperationAdmission::Busy) return ExportStep::Waiting;
    }

    const auto result = io_.poll();
    if (result == StorageFileClientResult::Waiting) return ExportStep::Waiting;
    if (result != StorageFileClientResult::Ready) return fail(io_.error());

    io_.reset();
    status_.durable_state_pending = false;
    if (writing_) {
        if (!*receipt_path_) {
            saved_ = true;
            // After the plan reaches storage, retries use that copy.
            if (selected_) selection_ = {};
        }
        writing_.reset();
        return ExportStep::Working;
    }

    if (work_ == Work::Quarantine) {
        Log::logf(CAT_EXPORT, LOG_WARN,
                  "[AERIVUE] damaged journal preserved, using receipts, files may be imported again\n");
    } else {
        Log::logf(CAT_EXPORT, LOG_INFO, "[AERIVUE] closed id=%s day=%s phase=%s\n",
                  journal_.id.text, journal_.batch.day, journal_.phase_name());
    }

    saved_ = false;
    if (deferred_) {
        if (!sync_ && selection_.files.empty()) selection_ = std::move(journal_.batch);
        return fail("import_deferred");
    }
    return next(Work::Select);
}

ExportStep AerivueSyncEngine::select() {
    if (sync_) {
        // The planner retains its list of days. Receipts loaded before a
        // completed import are stale, including refusals of common files.
        if (!planner_.started() || journal_.terminal()) inventory_.reset();
        journal_ = {};
        if (sync_->reason == ExportReason::Oximetry) {
            return next(oximetry_ ? Work::OximetrySource : Work::OximetryDay);
        }
        if (planner_.started()) return next(Work::Plan);

        copy_cstr(state_dir_, sizeof(state_dir_), account_dir_);
        return next(Work::PlanCatalog);
    }

    if (selected_ || selection_.files.empty()) {
        selection_ = {};
        return selected_ ? finish_sync() : complete();
    }

    selected_ = preparing_ = true;
    journal_ = {};
    journal_.batch = selection_;
    journal_.firmware = aircannect_version();
    inventory_.reset();
    return next(Work::Catalog);
}

ExportStep AerivueSyncEngine::load_plan() {
    using Load = StorageExportInventoryLoadResult;

    if (work_ == Work::PlanDay) {
        const auto result = inventory_.poll_datalog_day(
            state_dir_, nullptr, planner_, error_, sizeof(error_));

        if (result == Load::Waiting) return ExportStep::Waiting;
        if (result == Load::Error) return fail(error_);
        return next(Work::Plan);
    }

    const StorageScanChildren empty;
    const auto &days = sync_->session_days ? *sync_->session_days : empty;
    const auto result = inventory_.poll_catalog(
        state_dir_, error_, sizeof(error_), nullptr, false, sync_->day,
        sync_->reason == ExportReason::PostTherapy ? &days : nullptr);

    if (result == Load::Waiting) return ExportStep::Waiting;
    if (result == Load::Error) return fail(error_);

    StorageExportPlannerConfig config;
    config.scope = StorageExportPlannerScope::Aerivue;
    config.state_dir = state_dir_;
    config.now_epoch = storage_export_current_epoch_seconds_or_zero();
    config.only_datalog_day = *sync_->day ? sync_->day : nullptr;
    config.require_pending_datalog_file = true;

    if (!planner_.begin(config, inventory_.catalog(), error_, sizeof(error_))) return fail(error_);
    return next(Work::Plan);
}

ExportStep AerivueSyncEngine::plan() {
    using Result = StorageExportPlannerResult;
    StorageExportPlannerItem item;
    auto &batch = journal_.batch;

    switch (planner_.next(item, error_, sizeof(error_))) {
        case Result::InventoryRequired: {
            char day[9]{};
            if (!planner_.pending_datalog_day_inventory(day, sizeof(day))) return fail("export_day_missing");

            const auto request = inventory_.request_datalog_day(day, planner_, error_, sizeof(error_));
            if (request == StorageExportDayRequestResult::Error) return fail(error_);
            return next(request == StorageExportDayRequestResult::Queued ? Work::PlanDay : Work::Plan);
        }

        case Result::Yield: return ExportStep::Working;
        case Result::DecisionRequired: return fail("unexpected_day_decision");
        case Result::Error: return fail(error_);
        case Result::Item:
            if (item.kind == StorageExportPlannerItemKind::DatalogDayComplete) break;
            if (item.local_state_complete && !item.force_export) return ExportStep::Working;
            if (batch.files.empty() && !batch.select(item.datalog_day)) return fail("invalid_import_day");
            if (!batch.add(item.path)) return fail("invalid_import_path");
            return ExportStep::Working;
        case Result::Done:
            if (batch.files.empty()) return finish_sync();
            break;
    }

    // The day is already loaded. Refresh common receipts only when another
    // batch actually needs them.
    return prepare_batch();
}

ExportStep AerivueSyncEngine::prepare_batch() {
    journal_.firmware = aircannect_version();
    preparing_ = true;
    changed_ = false;
    cursor_ = 0;
    return next(inventory_.catalog() ? Work::Inspect : Work::Catalog);
}

ExportStep AerivueSyncEngine::oximetry_day() {
    const char *after = oximetry_ ? oximetry_->sweep_day() : "";
    auto day = originals_(config_.oximetry_source, sync_->day, after);
    if (!day) return ExportStep::Waiting;

    // A single publication cannot discharge another day's noon deadline.
    if (!oximetry_ && !*sync_->day) status_.oximetry_deadline = 0;
    if (day->rows.empty() && !*day->sweep_day) return finish_sync();

    oximetry_.emplace().begin(std::move(*day), config_.prefer_oximetry_bin);
    return next(Work::OximetrySource);
}

ExportStep AerivueSyncEngine::oximetry_source() {
    auto &plan = *oximetry_;
    const char *source = plan.next_source();
    if (!source && plan.collecting()) {
        plan.start_uploads();
        source = plan.next_source();
    }

    inventory_.reset();
    journal_ = {};
    if (!source) {
        const auto due = plan.next_deadline();
        auto &deadline = status_.oximetry_deadline;
        if (due && (!deadline || due < deadline)) deadline = due;

        return *plan.sweep_day() ? next(Work::OximetryDay) : finish_sync();
    }

    if (!journal_.batch.select(plan.inventory_day(), source)) return fail("invalid_recording_day");
    return next(Work::Catalog);
}

ExportStep AerivueSyncEngine::oximetry_file() {
    auto &batch = journal_.batch;
    const auto &day = *inventory_.datalog_day();
    if (cursor_ == day.source_size()) {
        return batch.files.empty() ? next(Work::OximetrySource) : prepare_batch();
    }

    StorageExportInventoryEntryView entry;
    if (!day.entry(cursor_++, entry)) return fail("recording_source_missing");
    if (oximetry_->collecting()) return collect_recording(entry);

    OximetryExportPlan::Selection selection;
    const auto now = storage_export_current_epoch_seconds_or_zero();
    if (entry.local_state_complete || !oximetry_->eligible(entry.path, now, saved_sensor_, &selection)) {
        return ExportStep::Working;
    }

    const bool bin = selection.kind == OximetryArchiveFile::RingBin;
    const auto &csv = selection.csv;
    if (!bin && (csv.size != entry.info.size || csv.modified != entry.info.mtime)) {
        return fail("recording_changed");
    }

    if (!batch.add(entry.path, bin ? selection.record->id : nullptr, bin ? 0 : csv.offset)) {
        return fail("invalid_recording_name");
    }

    auto &file = batch.files.back();
    file.size = entry.info.size;
    file.modified = entry.info.mtime;
    return ExportStep::Working;
}

ExportStep AerivueSyncEngine::collect_recording(const StorageExportInventoryEntryView &entry) {
    const auto *r = entry.local_state_complete ? nullptr : oximetry_->pending_csv(entry.path, true);
    if (!r) {
        oximetry_->inspect(entry.path, entry.local_state_complete);
        return ExportStep::Working;
    }

    // An unrecognized CSV must not displace a usable overlapping recording.
    // Keep the offset with the local version whose header we read.
    OximetryExportPlan::CsvRange csv{entry.info.size, entry.info.mtime, 0};
    StorageStreamReader stream;
    stream.configure(*stream_, entry.path, csv.size, csv.modified);
    const auto op = operation();
    char prefix[OximetryCsv::MaxHeader];
    const size_t size = std::min<uint64_t>(sizeof(prefix), csv.size);

    if (!stream.open(op, error_, sizeof(error_)) ||
        !stream.read_exact(reinterpret_cast<uint8_t *>(prefix), size, op, error_, sizeof(error_))) {
        return fail(error_);
    }

    OximetryCsv::Header header;
    if (OximetryCsv::parse_header({prefix, size}, r->source, r->id, header, &csv.offset)) {
        oximetry_->inspect(entry.path, false, &csv);
    }

    return ExportStep::Working;
}

ExportStep AerivueSyncEngine::inventory() {
    using Load = StorageExportInventoryLoadResult;
    const auto &batch = journal_.batch;
    const char *source = batch.oximetry() ? batch.source : nullptr;

    if (work_ == Work::Catalog) {
        if (source) {
            const int n = snprintf(state_dir_, sizeof(state_dir_), "%s/ox/%s", account_dir_, source);
            if (n < 0 || size_t(n) >= sizeof(state_dir_)) return fail("invalid_state_path");
        } else {
            copy_cstr(state_dir_, sizeof(state_dir_), account_dir_);
        }

        const bool load_day = *batch.day && !inventory_.datalog_day();
        const StorageScanChildren roots_only;
        const auto result = inventory_.poll_catalog(
            state_dir_, error_, sizeof(error_), source, false,
            load_day ? batch.day : nullptr, load_day ? nullptr : &roots_only);

        if (result == Load::Waiting) return ExportStep::Waiting;
        if (result == Load::Error) return fail(error_);
        if (load_day) return next(Work::Day);
    } else {
        const auto result = inventory_.poll_saved_day(state_dir_, source, batch.day, error_, sizeof(error_));
        if (result == Load::Waiting) return ExportStep::Waiting;
        if (result == Load::Error) return fail(error_);
    }

    cursor_ = 0;
    changed_ = false;
    if (oximetry_ && !saved_) return next(Work::OximetryFile);
    return next(Work::Inspect);
}

const StorageExportInventory &AerivueSyncEngine::owner(const File &file) const {
    const bool daily = journal_.batch.oximetry() ||
        storage_export_path_starts_with(journal_.batch.path(file), AC_STORAGE_EXPORT_DATALOG_PREFIX);
    return daily ? *inventory_.datalog_day() : *inventory_.catalog();
}

void AerivueSyncEngine::configure_stream(StorageStreamReader &reader, const File &file) {
    StorageStreamCommand cmd;
    cmd.path = journal_.batch.path(file);
    cmd.expected_size = file.size;
    cmd.expected_modified = file.modified;
    cmd.verification = StorageStreamVerification::SizeAndModified;
    cmd.source_offset = file.offset;
    reader.configure(*stream_, cmd);
}

bool AerivueSyncEngine::hash_file(const File &file, char (&hash)[33]) {
    StorageStreamReader stream;
    configure_stream(stream, file);
    const auto op = operation();
    ExportUploadReader reader(stream, op);

    return stream.open(op, error_, sizeof(error_)) &&
           reader.compute_content_hash(journal_.batch.name(file), hash, sizeof(hash), error_, sizeof(error_));
}

ExportStep AerivueSyncEngine::inspect() {
    auto &batch = journal_.batch;
    auto &files = batch.files;
    if (cursor_ == files.size()) {
        cursor_ = 0;
        if (journal_.terminal()) return next(Work::Receipts);

        if (!preparing_ && changed_) {
            // A lost file reply can leave that name occupied. Never replace
            // it with a different version in the receiving import.
            Log::logf(CAT_EXPORT, LOG_WARN,
                      "[AERIVUE] local version changed id=%s day=%s, replanning\n",
                      journal_.id.text, batch.day);
            journal_.id = {};
            journal_.phase = Phase::Planned;
            journal_.firmware = aircannect_version();
            preparing_ = true;
            changed_ = false;
            return next(Work::Inspect);
        }

        if (!preparing_) return next(*journal_.id.text ? Work::Upload : Work::Create);

        files.erase(std::remove_if(files.begin(), files.end(),
                                   [](const File &f) { return !f.included; }), files.end());
        if (!changed_ || files.empty()) return next(saved_ ? Work::Remove : Work::Select);

        const auto key = journal_.rejection_key();
        if (key.empty()) return fail("submission_key_invalid");
        for (const auto &file : files) {
            const auto *rejected = owner(file).rejected_file(batch.path(file));
            if (rejected && key == rejected->key) {
                note_saved_refusal(*rejected);
                return next(saved_ ? Work::Remove : Work::Select);
            }
        }

        preparing_ = false;
        const bool send = std::any_of(files.begin(), files.end(),
                                     [](const File &f) { return f.outcome == Outcome::Pending; });
        if (!send) journal_.phase = Phase::Done;
        return checkpoint(send ? Work::Create : Work::Receipts);
    }

    auto &file = files[cursor_++];
    // A rejection describes the submitted version even when the local
    // file has changed. Only a positive receipt needs a current match.
    if (journal_.terminal() && file.outcome != Outcome::Confirmed) {
        file.included = true;
        return ExportStep::Working;
    }

    const auto &snapshot = owner(file);
    StorageExportInventoryEntryView entry;
    const bool present = snapshot.find_file(batch.path(file), entry) && entry.info.size >= file.offset;
    const bool same = present && file.size == entry.info.size && file.modified == entry.info.mtime;

    if (!preparing_) {
        file.included = same;
        if (same && *file.hash) {
            char hash[33];
            if (!hash_file(file, hash)) return fail(error_);
            file.included = !strcmp(hash, file.hash);
        }
        changed_ |= !file.included;
        return ExportStep::Working;
    }

    file.included = false;
    if (!present) return ExportStep::Working;
    // A changed CSV needs a fresh projection from its new header.
    if (file.offset && file.size && !same) return ExportStep::Working;
    const bool daily = &snapshot == inventory_.datalog_day().get();
    if (daily && entry.local_state_complete) return ExportStep::Working;

    file.size = entry.info.size;
    file.modified = entry.info.mtime;
    file.reason.clear();
    file.outcome = Outcome::Pending;
    file.hash[0] = 0;

    if (file.size - file.offset > batch.file_limit()) {
        file.outcome = Outcome::Rejected;
        file.reason = "file_too_large";
    } else if (!hash_file(file, file.hash)) {
        return fail(error_);
    }

    const auto *rejected = snapshot.rejected_file(batch.path(file));
    if (rejected && journal_.rejection_key(&file) == rejected->key) {
        note_saved_refusal(*rejected);
        return ExportStep::Working;
    }

    file.included = true;
    changed_ |= !entry.local_state_complete;

    // FAT timestamps can hide rewrites. Refresh a receipt without a hash once.
    if (!strcmp(batch.path(file), "/STR.edf")) {
        changed_ |= strcmp(file.hash, snapshot.str_content_hash()) != 0;
    }

    return ExportStep::Working;
}

ExportStep AerivueSyncEngine::upload() {
    auto &files = journal_.batch.files;
    if (cursor_ == files.size()) {
        const bool stored = std::any_of(files.begin(), files.end(),
                                       [](const File &f) { return f.outcome == Outcome::Stored; });
        journal_.phase = stored ? Phase::Processing : Phase::Done;
        cursor_ = 0;
        inventory_.reset();
        return checkpoint(stored ? Work::Process : Work::Catalog);
    }

    if (!take_request()) return ExportStep::Waiting;
    auto &file = files[cursor_];
    auto op = operation();
    const auto length = file.size - file.offset;
    op.timeout_ms += std::min<uint64_t>(600000, (length * 1000) / 8192);

    StorageStreamReader stream;
    configure_stream(stream, file);
    if (!stream.open(op, error_, sizeof(error_))) return fail(error_);

    char folder[AC_STORAGE_PATH_MAX];
    journal_.batch.folder(file, folder);
    ExportUploadReader reader(stream, op);
    ExportUpload request;
    request.path = folder;
    request.name = journal_.batch.name(file);
    request.size = length;
    request.content_hash = file.hash;
    request.operation = &op;
    request.ctx = &reader;
    request.read = ExportUploadReader::read_callback;

    const bool ok = client_.upload(config_.key, journal_.id, request, file.reason);
    stream.close(stream.offset() == stream.size());
    if (!ok) return remote_failure();

    file.outcome = file.reason.empty() ? Outcome::Stored : Outcome::Rejected;
    ++cursor_;
    return checkpoint(Work::Upload);
}

ExportStep AerivueSyncEngine::remote_status() {
    if (poll_due_ && !millis_deadline_reached(millis(), poll_due_)) return ExportStep::Waiting;
    if (!take_request()) return ExportStep::Waiting;

    AerivueImportResult result;
    if (!client_.status(config_.key, journal_.id, result, operation())) return remote_failure();

    using State = AerivueImportResult::State;
    switch (result.state) {
        case State::Missing:
            return next(Work::VerifyMissing);

        case State::Importing:
            if (!poll_started_) poll_started_ = millis();
            if (millis_elapsed_at_least(millis(), poll_started_, 60000)) return fail("import_pending");
            poll_due_ = nonzero_millis(millis() + PollMs);
            return ExportStep::Waiting;

        case State::Receiving:
            Log::logf(CAT_EXPORT, LOG_INFO, "[AERIVUE] receiving id=%s\n", journal_.id.text);
            journal_.phase = Phase::Receiving;
            inventory_.reset();
            return next(Work::Catalog);

        case State::Done:
        case State::Failed:
            journal_.finish(result);
            client_.disconnect();
            inventory_.reset();
            return checkpoint(Work::Catalog);
    }
    return fail("unknown_import_status");
}

ExportStep AerivueSyncEngine::verify_missing() {
    if (!take_request()) return ExportStep::Waiting;
    AerivueAccount account;
    const auto op = operation();
    if (!client_.check_account(config_.key, account, &op)) return remote_failure();
    if (account.fingerprint != account_.fingerprint) return fail("account_changed");

    Log::logf(CAT_EXPORT, LOG_WARN,
              "[AERIVUE] missing id=%s, checking local receipts day=%s\n",
              journal_.id.text, journal_.batch.day);
    journal_.id = {};
    journal_.phase = Phase::Planned;
    journal_.firmware = aircannect_version();
    preparing_ = true;
    inventory_.reset();
    return next(Work::Catalog);
}

ExportStep AerivueSyncEngine::receipts() {
    auto &batch = journal_.batch;
    auto &files = batch.files;
    while (cursor_ < files.size() && !files[cursor_].included) ++cursor_;
    if (cursor_ == files.size()) return next(Work::Remove);

    const auto &first = files[cursor_];
    const auto &snapshot = owner(first);
    if (!storage_export_build_state_path(state_dir_, batch.path(first), receipt_path_, sizeof(receipt_path_))) {
        return fail("receipt_path_invalid");
    }

    // One replacement per day or common file. Preserve unrelated negative
    // receipts, just as StorageExportStateBatch preserves positive ones.
    StorageExportStateBatch receipts;
    LargeTextBuffer header;
    const auto belongs = [&](const char *path) {
        char other[AC_STORAGE_PATH_MAX];
        return storage_export_build_state_path(state_dir_, path, other, sizeof(other)) &&
               !strcmp(other, receipt_path_);
    };

    for (const auto &rejected : snapshot.rejected_files()) {
        StorageExportInventoryEntryView entry;
        if (!snapshot.entry(rejected.source_index, entry)) return fail("receipt_source_missing");
        if (!belongs(entry.path)) continue;

        const auto replaces = [&](const File &f) {
            return f.included && !strcmp(batch.path(f), entry.path);
        };
        if (std::none_of(files.begin(), files.end(), replaces)) header += rejected.record.c_str();
    }

    const auto failed_import = journal_.phase == Phase::Failed
        ? journal_.rejection_key() : AerivueText{};
    for (auto &file : files) {
        const char *path = batch.path(file);
        if (!file.included || !belongs(path)) continue;
        file.included = false;

        if (file.outcome == Outcome::Confirmed) {
            if (!strcmp(path, "/STR.edf")) {
                header += "str_hash\t";
                header += file.hash;
                header += '\n';
            }

            if (!receipts.add(receipt_path_, batch.paths, file.location.path, file.size, file.modified)) {
                return fail("receipt_alloc_failed");
            }
            ++status_.files_uploaded;
            status_.bytes_uploaded += file.size - file.offset;
            continue;
        }

        if (file.outcome == Outcome::Deferred) {
            deferred_ = true;
            header += "deferred\t";
        } else {
            note_refusal(file.reason.c_str());
            header += "failed_file\t";
            header += file.outcome == Outcome::ImportFailed
                ? failed_import.c_str() : journal_.rejection_key(&file).c_str();
            header += '\t';
        }

        header += path;
        header += "\n{";
        json_add_string(header, "id", journal_.id.text, false);
        json_add_string(header, "status", journal_.phase_name());
        json_add_string(header, "name", batch.name(file));
        json_add_string(header, "reason", file.reason.c_str());
        header += "}\n";
    }

    if (header.overflowed()) return fail("receipt_alloc_failed");
    writing_ = receipts.build_file(snapshot, receipt_path_, header.c_str());
    if (!writing_) return fail("receipt_build_failed");
    return persist();
}

}  // namespace aircannect
