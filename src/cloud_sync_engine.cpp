#include "cloud_sync_engine.h"

#include <algorithm>
#include <string.h>
#include <utility>

#include "debug_log.h"
#include "export_upload_reader.h"
#include "hex_util.h"
#include "json_util.h"
#include "large_json_allocator.h"
#include "runtime_clock.h"
#include "storage_export_state_batch.h"
#include "string_util.h"
#include "tls_memory.h"
#include "version.h"

namespace aircannect {
namespace {

using Phase = CloudImport::Phase;
using File = CloudBatch::File;
using Outcome = CloudBatch::Outcome;

}  // namespace

void CloudSyncEngine::begin(StorageScanPort &scan, StorageReadPort &read, StorageStreamPort &stream,
                               StorageAtomicWritePort &write, StoragePathPort &path) {
    inventory_.begin(scan, read);
    io_.begin(read, write, path);
    stream_ = &stream;
}

void CloudSyncEngine::set_oximetry_sources(OximetryExportPlan::DayProvider originals,
                                             OximetryExportPlan::SavedSensor saved_sensor) {
    originals_ = originals;
    saved_sensor_ = saved_sensor;
}

uint32_t CloudSyncEngine::invalidate_account() {
    // The input publisher holds the task input lock. Zero means unchecked.
    auto next = requested_generation_.load() + 1;
    if (!next) ++next;
    requested_generation_.store(next);
    return next;
}

void CloudSyncEngine::configure(const CloudExportConfig &config, uint32_t generation) {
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

void CloudSyncEngine::rearm_oximetry() {
    status_.oximetry_requires_premium = false;
    if (!++oximetry_generation_) ++oximetry_generation_;
    status_.oximetry_generation = originals_ && config_.oximetry_source[0] ? oximetry_generation_ : 0;
    status_.prefer_oximetry_bin = config_.prefer_oximetry_bin;
    status_.oximetry_deadline = 0;
    if (!status_.oximetry_generation) status_.oximetry_refusal = {};
}

bool CloudSyncEngine::current() const {
    return background_operation_result_current(
        status_.config_generation, requested_generation_.load(), runtime_block_.load() != nullptr);
}

BackgroundOperationControl CloudSyncEngine::operation(bool draft) {
    BackgroundOperationControl op;
    op.started_ms = millis();
    op.timeout_ms = 30000;
    op.ctx = this;

    if (draft) {
        op.should_abort = [](void *ctx) {
            return static_cast<CloudSyncEngine *>(ctx)->runtime_block_.load() != nullptr;
        };
    } else {
        op.should_abort = [](void *ctx) {
            return !static_cast<CloudSyncEngine *>(ctx)->current();
        };
    }

    return op;
}

ExportStep CloudSyncEngine::test_connection(ExportConnectionTest &test) {
    auto &error = test.result.error;
    if (error[0]) return ExportStep::Idle;

    if (!take_request()) {
        copy_cstr(error, sizeof(error), "rate_limited");
        return ExportStep::Idle;
    }

    ExportAccount draft;
    const auto op = operation(true);
    if (!client().check_account((test.config.*settings_).key, draft, &op)) {
        copy_cstr(error, sizeof(error), client().last_error());
    }
    client().disconnect();
    return ExportStep::Idle;
}

void CloudSyncEngine::queue_run() {
    status_.pending = true;
    status_.state = ExportState::Pending;
    status_.started_ms = 0;
    status_.files_uploaded = 0;
    status_.bytes_uploaded = 0;
    saw_refusal_ = false;
}

bool CloudSyncEngine::request_check() {
    if (!status_.configured || status_.state == ExportState::Working ||
        status_.state == ExportState::Paused) return false;

    // A manual check must not replace a pending import or shorten Retry-After.
    if (work_ != Work::Check && (status_.pending || status_.state == ExportState::Error)) {
        resume_after_check_ = true;
    }

    work_ = Work::Check;
    status_.shares_turn = false;

    if (status_.check_deferred && !millis_deadline_reached(millis(), status_.retry_due_ms)) return true;

    if (!status_.pending) queue_run();
    status_.checking = true;
    status_.check_deferred = false;
    status_.retry_due_ms = 0;
    return true;
}

bool CloudSyncEngine::request_import(CloudBatch selection) {
    if (!stream_ || !status_.configured || status_.pending ||
        status_.completed_check_generation != status_.config_generation) return false;

    if (status_.retry_due_ms) return selection.files.empty();
    selection_ = std::move(selection);
    work_ = Work::Read;
    status_.shares_turn = sync_ && sync_->shares_turn();
    queue_run();
    return true;
}

bool CloudSyncEngine::request_sync(const ExportRequest &request) {
    if (!status_.configured || status_.pending) return false;
    if (request.reason == ExportReason::Oximetry && !status_.oximetry_generation) return true;

    // A stop can arrive before startup checks or during a backoff. Do not
    // hold the shared command slot waiting for this account to become ready.
    if (status_.state == ExportState::Error) {
        if (request.reason == ExportReason::PostTherapy && status_.retry_due_ms &&
            (!sync_ || sync_->reason != ExportReason::Manual)) {
            // Keep the server's deadline. The coordinator will rearm idle
            // backfill for the interrupted work after this stop.
            if (sync_ && sync_->reason == ExportReason::Oximetry) rearm_oximetry();
            cancel_automatic_.store(false);
            sync_ = request;
            status_.shares_turn = false;
            if (work_ == Work::Check) resume_after_check_ = true;
            else work_ = Work::Read;
        }

        if (request.reason == ExportReason::Oximetry) rearm_oximetry();
        Log::logf(CAT_EXPORT, LOG_INFO, "[%s] sync deferred error=%s\n", tag_, status_.last_error);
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

ExportStep CloudSyncEngine::check_account() {
    if (!take_request()) return ExportStep::Waiting;

    ExportAccount account;
    const auto op = operation();
    const bool ok = client().check_account(config_.key, account, &op);
    if (!current()) return preempt();
    if (!ok) return remote_failure();

    if (resume_after_check_ && account_.fingerprint != account.fingerprint) selection_ = {};
    account_ = account;
    char hex[65];
    hex_encode(account.fingerprint.data(), account.fingerprint.size(), hex, sizeof(hex), HexCase::Lower);
    storage_append_child_path(root_, hex, account_dir_, sizeof(account_dir_));

    status_.completed_check_generation = status_.config_generation;
    status_.last_check_epoch = storage_export_current_epoch_seconds_or_zero();
    if (status_.oximetry_requires_premium) rearm_oximetry();
    status_.checking = false;
    Log::logf(CAT_EXPORT, LOG_INFO, "[%s] check ok\n", tag_);

    if (resume_after_check_) {
        resume_after_check_ = false;
        status_.shares_turn = sync_ && sync_->shares_turn();
        reset_import(JournalSlot::PostTherapy);

        // The worker still decides when this queued upload gets its turn.
        if (status_.shares_turn) {
            client().disconnect();
            status_.state = ExportState::Pending;
            status_.updated_ms = millis();
            status_.last_error[0] = 0;
        }
        return next(Work::Read);
    }
    return complete();
}

ExportStep CloudSyncEngine::next(Work work) {
    work_ = work;
    status_.current_path[0] = 0;
    if (work == Work::Upload) {
        const auto &files = journal_.batch.files;
        while (cursor_ < files.size() && files[cursor_].outcome != Outcome::Pending) ++cursor_;
        copy_cstr(status_.current_path, sizeof(status_.current_path),
                  cursor_ < files.size() ? journal_.batch.path(files[cursor_]) : "");
    }
    return ExportStep::Working;
}

void CloudSyncEngine::reset_run() {
    client().disconnect();
    planner_.reset();
    recovered_through_[0] = 0;
    oximetry_.reset();
    selected_ = false;
    reset_import(JournalSlot::PostTherapy);
    if (work_ != Work::Check) work_ = Work::Read;
}

void CloudSyncEngine::reset_import(JournalSlot slot) {
    journal_slot_ = slot;
    const char *name = slot == JournalSlot::PostTherapy ? "post.state" : "inflight.state";
    storage_append_child_path(account_dir_, name, journal_path_, sizeof(journal_path_));

    inventory_.reset();
    other_day_.reset();
    prepared_.reset();
    io_.reset();
    reading_.reset();
    writing_.reset();
    status_.durable_state_pending = false;
    status_.current_path[0] = 0;
    receipt_path_[0] = 0;
    receipt_files_ = 0;
    receipt_bytes_ = 0;

    journal_ = {};
    cursor_ = 0;
    saved_ = preparing_ = changed_ = refreshed_str_ = deferred_ = false;
    poll_due_ = poll_started_ = 0;
}

bool CloudSyncEngine::release_media() {
    if (status_.durable_state_pending) {
        persist();
        if (status_.durable_state_pending) return false;
    }

    reset_run();
    if (status_.state == ExportState::Working || status_.state == ExportState::Paused)
        status_.state = ExportState::Pending;
    return true;
}

ExportStep CloudSyncEngine::complete() {
    reset_run();
    sync_.reset();
    retry_attempt_ = 0;
    status_.last_error[0] = 0;
    status_.updated_ms = millis();
    status_.checking = false;
    status_.pending = false;
    status_.shares_turn = false;
    status_.state = ExportState::Idle;
    return ExportStep::Idle;
}

ExportStep CloudSyncEngine::finish_sync() {
    // The automatic recording sweep can follow a full backfill immediately.
    const bool recordings = sync_ && sync_->reason == ExportReason::Oximetry;
    if (recordings) {
        Log::logf(CAT_EXPORT, LOG_INFO, "[%s] done reason=oximetry confirmed=%u bytes=%llu\n",
                  tag_, unsigned(status_.files_uploaded), static_cast<unsigned long long>(status_.bytes_uploaded));
    }

    if (!recordings || status_.files_uploaded) {
        status_.last_sync_epoch = storage_export_current_epoch_seconds_or_zero();
        status_.last_sync_files_uploaded = status_.files_uploaded;
        status_.last_sync_bytes_uploaded = status_.bytes_uploaded;
    }

    // Checks, interrupted runs and work for another day cannot clear a refusal.
    if (sync_ && !saw_refusal_) {
        auto &refusal = recordings ? status_.oximetry_refusal : status_.cpap_refusal;
        const auto &days = sync_->session_days;
        const bool covered = sync_->reason == ExportReason::PostTherapy
            ? days && std::find(days->begin(), days->end(), refusal.day) != days->end()
            : !*sync_->day || !strcmp(sync_->day, refusal.day);

        if (covered) refusal = {};
    }
    return complete();
}

void CloudSyncEngine::note_refusal(const char *reason) {
    const auto &batch = journal_.batch;
    auto &refusal = batch.oximetry() ? status_.oximetry_refusal : status_.cpap_refusal;
    if (sync_ && (sync_->reason == ExportReason::Oximetry) == batch.oximetry()) saw_refusal_ = true;
    copy_cstr(refusal.day, sizeof(refusal.day), batch.day);

    // Keep the full explanation in the receipt. The status also goes to
    // the console and SSE, so omit account details and bound the excerpt.
    if (!reason || !*reason || strchr(reason, '@') || strstr(reason, "avu_") || strstr(reason, "slp_") ||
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

void CloudSyncEngine::note_saved_refusal(const StorageExportInventory::RejectedFile &file) {
    const char *details = strchr(file.record.c_str(), '\n');
    LargeJsonAllocator allocator;
    JsonDocument doc(&allocator);
    const bool parsed = details && !deserializeJson(doc, details + 1);
    note_refusal(parsed ? doc["reason"].as<const char *>() : nullptr);
}

ExportStep CloudSyncEngine::stop_with_error(const char *error, uint64_t delay, bool defer_check) {
    copy_cstr(status_.last_error, sizeof(status_.last_error), error);
    status_.updated_ms = millis();
    status_.checking = false;
    status_.check_deferred = defer_check;

    // A longer Retry-After stays in the journal. Recheck it when
    // this signed millis() interval expires.
    const uint32_t wait_ms = std::min<uint64_t>(delay, INT32_MAX - 1);
    status_.retry_due_ms = wait_ms ? nonzero_millis(status_.updated_ms + wait_ms) : 0;

    reset_run();
    status_.state = ExportState::Error;
    status_.pending = false;
    return ExportStep::Idle;
}

ExportStep CloudSyncEngine::preempt() {
    const auto *cause = runtime_block_.load();
    if (!cause) cause = status_.network_available ? "configuration" : "network";
    const auto &active = status_.activity;

    Log::logf(CAT_EXPORT, LOG_INFO, "[%s] preempted phase=%s day=%s cause=%s\n", tag_,
              active.phase, *active.day ? active.day : "*", cause);

    // Keep the request and its journals just as we do between steps.
    release_media();
    status_.updated_ms = millis();
    return ExportStep::Waiting;
}

ExportStep CloudSyncEngine::fail(const char *error, uint64_t delay) {
    if (!strcmp(error, "preempted")) return preempt();

    const bool waiting_for_heap = !strcmp(error, "tls_heap_guard");
    if (!waiting_for_heap) status_.last_failure_epoch = storage_export_current_epoch_seconds_or_zero();

    const bool denied = !strcmp(error, "http_401") || !strcmp(error, "http_403");
    if (work_ == Work::Check || denied) status_.completed_check_generation = 0;

    bool defer_check = !strcmp(error, "http_429") || (!strcmp(error, "http_413") && delay);
    if (!denied) {
        if (!delay) {
            delay = waiting_for_heap ? EXPORT_TLS_HEAP_RETRY_MS : export_retry_backoff_ms(retry_attempt_);

            // Report failed checkpoint writes without shortening Retry-After.
            if (saved_ && journal_.retry_413_epoch) {
                delay = std::max(delay, client().retry_after_ms());
                defer_check = true;
            }
        }

        if (!waiting_for_heap && retry_attempt_ < UINT8_MAX) ++retry_attempt_;
    } else {
        // A later manual retry can release an import queued before this check.
        resume_after_check_ = work_ == Work::Check && sync_ && sync_->shares_turn();
        if (!resume_after_check_) sync_.reset();
    }

    Log::logf(CAT_EXPORT, LOG_WARN,
              "[%s] %s %s error=%s retry_ms=%llu\n", tag_,
              work_ == Work::Check ? "check" : "import",
              waiting_for_heap ? "deferred" : "failed", error,
              static_cast<unsigned long long>(delay));

    return stop_with_error(error, delay, defer_check);
}

ExportStep CloudSyncEngine::remote_failure() {
    if (!current()) return preempt();

    const char *error = client().last_error();
    uint64_t delay = client().retry_after_ms();

    // Keep the existing import and its recovery phase. Only the server's
    // deadline needs to survive a reboot, not a local millis() value.
    if (saved_ && delay && !strcmp(error, "http_413")) {
        const auto now = storage_export_current_epoch_seconds_or_zero();
        if (now) {
            journal_.retry_413_epoch = now + delay / 1000;
            return checkpoint(work_);
        }
    }

    if (!delay && !retry_attempt_ && work_ != Work::Check &&
        (client().dropped() || !strcmp(error, "response_header_failed") ||
         !strcmp(error, "response_incomplete") || !strcmp(error, "http_404"))) {
        delay = PollMs;
    }
    return fail(error, delay);
}

CloudSyncActivity CloudSyncEngine::activity() const {
    CloudSyncActivity out;
    const auto &batch = journal_.batch;
    const bool recordings = sync_ && sync_->reason == ExportReason::Oximetry;

    if (status_.durable_state_pending) {
        out.phase = *receipt_path_ || work_ == Work::Remove ? "confirming" : "saving";
    } else {
        switch (work_) {
            case Work::Check: out.phase = "checking"; break;
            case Work::Read:
            case Work::Decode:
            case Work::Quarantine: out.phase = "recovering"; break;
            case Work::Select:
            case Work::PlanCatalog:
            case Work::PlanDay:
            case Work::Plan: out.phase = recordings ? "oximetry" : "scanning"; break;
            case Work::OximetryDay:
            case Work::OximetrySource:
            case Work::OximetryFile: out.phase = "oximetry"; break;
            case Work::Catalog:
            case Work::Day:
                out.phase = oximetry_ && !saved_ ? "oximetry" : "scanning";
                break;
            case Work::Inspect: out.phase = preparing_ ? "preparing" : "verifying"; break;
            case Work::Create:
                // Breathing Room sends the entire CPAP batch in this request.
                out.phase = scope_ == StorageExportPlannerScope::BreathingRoom ? "uploading" : "creating";
                break;
            case Work::Upload: out.phase = "uploading"; break;
            case Work::Process:
            case Work::Status: out.phase = "processing"; break;
            case Work::VerifyMissing: out.phase = "verifying"; break;
            case Work::Receipts:
            case Work::Remove: out.phase = "confirming"; break;
        }
    }

    if (work_ == Work::PlanDay) {
        planner_.pending_datalog_day_inventory(out.day, sizeof(out.day));
    } else if (work_ != Work::Select) {
        copy_cstr(out.day, sizeof(out.day), batch.day);
        copy_cstr(out.previous_day, sizeof(out.previous_day), batch.previous_day);
    }
    if (!*out.day && sync_) copy_cstr(out.day, sizeof(out.day), sync_->day);

    if (!status_.durable_state_pending && (work_ == Work::Upload || work_ == Work::Inspect)) {
        out.file_count = batch.files.size();
        if (cursor_ < out.file_count) out.file_number = cursor_ + 1;
    } else if (work_ == Work::Create && !status_.durable_state_pending) {
        out.file_count = batch.files.size();
    }
    return out;
}

ExportStep CloudSyncEngine::step(bool yield_turn) {
    const auto result = step_once(yield_turn);
    status_.activity = status_.state == ExportState::Working ? activity() : CloudSyncActivity{};
    return result;
}

ExportStep CloudSyncEngine::step_once(bool yield_turn) try {
    if (status_.durable_state_pending) return persist();

    if (cancel_automatic_.exchange(false) && sync_ && sync_->reason != ExportReason::Manual) {
        // A new therapy supersedes the old stop and its idle pass. Keep the
        // journal and any server cooldown. The next stop rearms backfill.
        if (sync_->reason == ExportReason::Oximetry) rearm_oximetry();
        sync_.reset();
        status_.shares_turn = false;
        if (work_ == Work::Check) {
            resume_after_check_ = false;
        } else if (status_.retry_due_ms) {
            work_ = Work::Select;
        } else {
            return complete();
        }
    }

    const auto now_ms = millis();
    if (millis_deadline_reached(now_ms, status_.retry_due_ms)) {
        if (!strcmp(status_.last_error, "tls_heap_guard") && !TlsMemory::admission().available) {
            status_.retry_due_ms = nonzero_millis(now_ms + EXPORT_TLS_HEAP_RETRY_MS);
            return ExportStep::Idle;
        }

        status_.retry_due_ms = 0;
        status_.check_deferred = false;
        queue_run();
    }

    if (!status_.pending) return ExportStep::Idle;
    if (!status_.network_available || !current()) {
        if (status_.state == ExportState::Paused) return ExportStep::Waiting;
        if (status_.state == ExportState::Working) return preempt();
        status_.state = ExportState::Pending;
        return ExportStep::Waiting;
    }

    if (status_.state == ExportState::Paused) {
        // Poll immediately if due. Only this destination's turns count
        // toward the processing timeout.
        if (poll_started_) {
            const uint32_t paused_ms = millis() - status_.updated_ms;
            poll_started_ = nonzero_millis(poll_started_ + paused_ms);
        }

        status_.state = ExportState::Working;
        Log::logf(CAT_EXPORT, LOG_INFO, "[%s] resumed history\n", tag_);
    } else if (status_.state == ExportState::Pending) {
        status_.state = ExportState::Working;
        status_.checking = work_ == Work::Check;
        if (!status_.started_ms) status_.started_ms = nonzero_millis(millis());

        if (sync_ && !status_.checking) {
            const auto reason = sync_->reason == ExportReason::PostTherapy ? "post_therapy"
                : sync_->reason == ExportReason::IdleBackfill ? "idle_backfill"
                : sync_->reason == ExportReason::Oximetry ? "oximetry" : "manual";
            Log::logf(CAT_EXPORT, LOG_INFO, "[%s] started reason=%s day=%s session_days=%u\n", tag_,
                      reason, *sync_->day ? sync_->day : "*",
                      unsigned(sync_->session_days ? sync_->session_days->size() : 0));
        }
        return ExportStep::Working;
    }

    // Transfer phases run a complete HTTP request in one step. The durable
    // write above must finish before releasing the connection or the cursor.
    if (yield_turn && (work_ == Work::Select || work_ == Work::Plan || work_ == Work::OximetryDay ||
                       work_ == Work::Create || work_ == Work::Upload ||
                       work_ == Work::Process || work_ == Work::Status ||
                       work_ == Work::VerifyMissing)) {
        client().disconnect();
        status_.state = ExportState::Paused;
        status_.updated_ms = millis();
        Log::logf(CAT_EXPORT, LOG_INFO, "[%s] paused history\n", tag_);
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
        case Work::Upload:
        case Work::Process:
        case Work::Status:
        case Work::VerifyMissing: return transfer();
        case Work::Receipts: return receipts();
        case Work::Remove:
        case Work::Quarantine: return persist();
    }
    return fail("invalid_phase");
} catch (const std::bad_alloc &) {
    return fail("allocation_failed");
}

ExportStep CloudSyncEngine::advance_journal() {
    // Recover the interrupted stop before opening the main journal. Once
    // planning starts, all batches in this run already have their slot.
    if (journal_slot_ == JournalSlot::PostTherapy && !planner_.started()) {
        reset_import(JournalSlot::Main);
        return next(Work::Read);
    }

    return next(Work::Select);
}

ExportStep CloudSyncEngine::load() {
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
    if (!prepared_.exists()) return advance_journal();
    if (!prepared_.size()) return next(Work::Quarantine);

    reading_ = LargeByteBuffer::allocate(prepared_.size());
    if (!reading_) return fail("journal_read_alloc");
    cursor_ = 0;
    return next(Work::Decode);
}

ExportStep CloudSyncEngine::decode() {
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

    const auto decoded = journal_.decode(storage_basename_from_path(account_dir_), *reading_,
                                         scope_ == StorageExportPlannerScope::BreathingRoom);
    reading_.reset();
    if (decoded == CloudImport::Decode::OutOfMemory) return fail("journal_decode_alloc");
    if (decoded == CloudImport::Decode::Damaged || !select_files(true)) return next(Work::Quarantine);

    if (sync_ && sync_->reason == ExportReason::PostTherapy) {
        const auto &days = sync_->session_days;
        const auto &batch = journal_.batch;
        bool overlaps = !*batch.day && (!days || days->empty());
        bool newer = false;

        // Either half of a Breathing Room noon pair needs the same import.
        if (days) {
            for (const auto &day : *days) {
                if (!batch.oximetry() && (day == batch.day || day == batch.previous_day)) {
                    overlaps = true;
                    break;
                }
                if (batch.oximetry() || day > batch.day) newer = true;
            }
        }

        // A third stop must finish the previous stop before reusing its
        // slot. The main journal stays on the card for idle backfill.
        if (!overlaps && (!newer || journal_slot_ == JournalSlot::Main)) {
            Log::logf(CAT_EXPORT, LOG_INFO, "[%s] import day=%s left for idle backfill\n", tag_,
                      batch.day);

            if (!newer) return complete();
            reset_import(JournalSlot::PostTherapy);
            return next(Work::Select);
        }
    }

    if (journal_.retry_413_epoch) {
        const auto now = storage_export_current_epoch_seconds_or_zero();
        if (!now) return fail("clock_not_synchronized");

        const auto due = journal_.retry_413_epoch;
        // Restoring an existing delay is not another failed attempt.
        if (due > now) return stop_with_error("http_413", (due - now) * 1000, true);

        journal_.retry_413_epoch = 0;
    }

    saved_ = true;
    if (scope_ == StorageExportPlannerScope::BreathingRoom) {
        Log::logf(CAT_EXPORT, LOG_INFO, "[%s] resume day=%s phase=%s sessions=%u\n", tag_,
                  journal_.batch.day, journal_.phase_name(), unsigned(journal_.sessions.size()));
    } else {
        Log::logf(CAT_EXPORT, LOG_INFO, "[%s] resume id=%s day=%s phase=%s\n", tag_,
                  journal_.id.text, journal_.batch.day, journal_.phase_name());
    }

    if (journal_.terminal() || (!*journal_.id.text && journal_.sessions.empty())) {
        return next(Work::Catalog);
    }
    return next(Work::Status);
}

ExportStep CloudSyncEngine::checkpoint(Work after) {
    writing_ = journal_.encode(storage_basename_from_path(account_dir_));
    if (!writing_) return fail("journal_encode_failed");

    receipt_path_[0] = 0;
    next(after);
    return persist();
}

ExportStep CloudSyncEngine::persist() {
    if (!io_.active()) {
        const auto generation = status_.config_generation;
        OperationAdmission admission;
        if (writing_) {
            admission = *receipt_path_
                ? inventory_.replace_receipt(io_, receipt_path_, writing_, generation)
                : io_.request_replace(journal_path_, writing_, generation);
        } else if (work_ == Work::Quarantine) {
            char name[64], diagnostic[AC_STORAGE_PATH_MAX];
            snprintf(name, sizeof(name), "%s.bad-%llu-%lu",
                     journal_slot_ == JournalSlot::PostTherapy ? "post" : "inflight",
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
        if (journal_.retry_413_epoch) return fail("http_413", client().retry_after_ms());
        return ExportStep::Working;
    }

    if (work_ == Work::Quarantine) {
        Log::logf(CAT_EXPORT, LOG_WARN,
                  "[%s] damaged journal preserved, using receipts, files may be imported again\n", tag_);
    } else {
        // A report can interrupt the writes between receipts. Recovery
        // replays the batch until its journal is durably removed.
        status_.files_uploaded += std::exchange(receipt_files_, 0);
        status_.bytes_uploaded += std::exchange(receipt_bytes_, 0);

        Log::logf(CAT_EXPORT, LOG_INFO, "[%s] closed id=%s day=%s phase=%s\n", tag_,
                  *journal_.id.text ? journal_.id.text : "-", journal_.batch.day, journal_.phase_name());
    }

    saved_ = false;
    if (deferred_) {
        if (!sync_ && selection_.files.empty()) selection_ = std::move(journal_.batch);
        return fail("import_deferred");
    }

    // Both the receipts and journal removal are durable. A fresh plan
    // covers the whole night, but more files may have arrived since a
    // recovered journal was written.
    const auto &batch = journal_.batch;
    if (retry_attempt_ && work_ == Work::Remove && journal_.phase == Phase::Done &&
        *batch.day && !batch.oximetry() && !changed_ &&
        std::all_of(batch.files.begin(), batch.files.end(),
                    [](const File &file) { return file.outcome == Outcome::Confirmed; })) {
        if (planner_.started()) {
            retry_attempt_ = 0;
        } else {
            copy_cstr(recovered_through_, sizeof(recovered_through_),
                      *batch.previous_day ? batch.previous_day : batch.day);
        }
    }

    return advance_journal();
}

ExportStep CloudSyncEngine::select() {
    other_day_.reset();
    if (sync_) {
        // The planner retains its list of days. Receipts loaded before a
        // completed import are stale, including refusals of common files.
        if (!planner_.started() || journal_.terminal()) inventory_.reset();
        journal_ = {};
        if (sync_->reason == ExportReason::Oximetry) {
            if (!status_.oximetry_generation) return finish_sync();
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

ExportStep CloudSyncEngine::load_plan() {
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
    config.scope = scope_;
    config.state_dir = state_dir_;
    config.now_epoch = storage_export_current_epoch_seconds_or_zero();
    config.only_datalog_day = *sync_->day ? sync_->day : nullptr;
    config.require_pending_datalog_file = true;
    config.defer_datalog_day_decision = scope_ == StorageExportPlannerScope::BreathingRoom;

    if (!planner_.begin(config, inventory_.catalog(), error_, sizeof(error_))) return fail(error_);
    return next(Work::Plan);
}

ExportStep CloudSyncEngine::plan() {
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
        case Result::DecisionRequired: {
            // A confirmed noon segment may be needed beside an unconfirmed
            // morning segment. Decide before discarding the newer directory.
            const auto &day = *inventory_.datalog_day();
            const bool pair = pair_with_previous_day(day);
            if (pair && (!batch.select(day.loaded_datalog_day()) || !batch.include_previous_day())) {
                return fail("invalid_import_day");
            }

            if (!planner_.resolve_datalog_day_decision(pair, error_, sizeof(error_))) return fail(error_);
            return ExportStep::Working;
        }

        case Result::Error: return fail(error_);
        case Result::Item:
            if (item.kind == StorageExportPlannerItemKind::DatalogDayComplete) {
                if (!*batch.previous_day || other_day_) break;
                if (!planner_.extend_import(batch.previous_day)) {
                    batch.previous_day[0] = 0;
                    break;
                }

                other_day_ = inventory_.datalog_day();
                return ExportStep::Working;
            }

            // Breathing Room groups nearby sessions within one request.
            // A new file needs the rest of that day, even confirmed files.
            if (item.local_state_complete && !item.force_export &&
                scope_ != StorageExportPlannerScope::BreathingRoom) return ExportStep::Working;
            if (batch.files.empty() && !*batch.day && !batch.select(item.datalog_day)) {
                return fail("invalid_import_day");
            }
            if (!batch.add(item.path)) return fail("invalid_import_path");
            batch.files.back().size = item.info.size;
            batch.files.back().included = !item.local_state_complete;
            return ExportStep::Working;
        case Result::Done:
            if (batch.files.empty()) return finish_sync();
            break;
    }

    // The day is already loaded. Refresh common receipts only when another
    // batch actually needs them.
    if (!select_files(false)) return fail("invalid_import_selection");
    if (batch.files.empty()) return next(Work::Select);

    // The planner walks newest first. Moving past both sides of a noon
    // pair proves that there was no second batch for the recovered night.
    if (*recovered_through_ && *batch.day) {
        if (strcmp(batch.day, recovered_through_) < 0) retry_attempt_ = 0;
        recovered_through_[0] = 0;
    }

    return prepare_batch();
}

ExportStep CloudSyncEngine::prepare_batch() {
    journal_.firmware = aircannect_version();
    preparing_ = true;
    changed_ = false;
    cursor_ = 0;
    return next(inventory_.catalog() ? Work::Inspect : Work::Catalog);
}

ExportStep CloudSyncEngine::oximetry_day() {
    const char *after = oximetry_ ? oximetry_->sweep_day() : "";
    auto day = originals_(config_.oximetry_source, sync_->day, after);
    if (!day) return ExportStep::Waiting;

    // A single publication cannot discharge another day's noon deadline.
    if (!oximetry_ && !*sync_->day) status_.oximetry_deadline = 0;
    if (day->rows.empty() && !*day->sweep_day) return finish_sync();

    oximetry_.emplace().begin(std::move(*day), config_.prefer_oximetry_bin);
    return next(Work::OximetrySource);
}

ExportStep CloudSyncEngine::oximetry_source() {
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

ExportStep CloudSyncEngine::oximetry_file() {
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
    if (!bin && scope_ == StorageExportPlannerScope::BreathingRoom) file.offset_minutes = csv.offset_minutes;
    return ExportStep::Working;
}

ExportStep CloudSyncEngine::collect_recording(const StorageExportInventoryEntryView &entry) {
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
        csv.offset_minutes = static_cast<int16_t>(header.offset_minutes);
        oximetry_->inspect(entry.path, false, &csv);
    }

    return ExportStep::Working;
}

ExportStep CloudSyncEngine::inventory() {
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
        const char *day = other_day_ ? batch.previous_day : batch.day;
        const auto result = inventory_.poll_saved_day(state_dir_, source, day, error_, sizeof(error_));
        if (result == Load::Waiting) return ExportStep::Waiting;
        if (result == Load::Error) return fail(error_);

        if (*batch.previous_day && !other_day_) {
            other_day_ = inventory_.datalog_day();
            return next(Work::Day);
        }
    }

    cursor_ = 0;
    changed_ = false;
    refreshed_str_ = false;
    if (oximetry_ && !saved_) return next(Work::OximetryFile);
    return next(Work::Inspect);
}

const StorageExportInventory &CloudSyncEngine::select_inventory(const File &file) {
    const auto &batch = journal_.batch;
    if (file.directory == CloudBatch::Directory::Common) return *inventory_.catalog();

    // Keep the receipt layout of the selected directory active through
    // replace_receipt(), including when only one day uses a legacy path.
    if (other_day_) {
        const char *day = file.directory == CloudBatch::Directory::PreviousDay ? batch.previous_day : batch.day;
        if (strcmp(inventory_.datalog_day()->loaded_datalog_day(), day)) {
            inventory_.swap_datalog_day(other_day_);
        }
    }
    return *inventory_.datalog_day();
}

void CloudSyncEngine::configure_stream(StorageStreamReader &reader, const File &file) {
    StorageStreamCommand cmd;
    cmd.path = journal_.batch.path(file);
    cmd.expected_size = file.size;
    cmd.expected_modified = file.modified;
    cmd.verification = StorageStreamVerification::SizeAndModified;
    cmd.source_offset = file.offset;
    reader.configure(*stream_, cmd);
}

bool CloudSyncEngine::hash_file(const File &file, char (&hash)[33]) {
    StorageStreamReader stream;
    if (file.offset && scope_ == StorageExportPlannerScope::BreathingRoom) {
        // The V2 header sets the local time in the converted CSV.
        stream.configure(*stream_, journal_.batch.path(file), file.size, file.modified);
    } else {
        configure_stream(stream, file);
    }

    const auto op = operation();
    ExportUploadReader reader(stream, op);

    return stream.open(op, error_, sizeof(error_)) &&
           reader.compute_content_hash(journal_.batch.name(file), hash, sizeof(hash), error_, sizeof(error_));
}

ExportStep CloudSyncEngine::inspect() {
    auto &batch = journal_.batch;
    auto &files = batch.files;
    if (cursor_ == files.size()) {
        cursor_ = 0;
        if (journal_.terminal()) return next(Work::Receipts);

        if (!preparing_ && changed_) {
            if (batch.oximetry() && scope_ == StorageExportPlannerScope::BreathingRoom) {
                // Each recording has its own reply. Finish the unchanged
                // files and let the next selection read corrected headers.
                files.erase(std::remove_if(files.begin(), files.end(),
                                           [](const File &f) { return !f.included; }), files.end());

                return next(files.empty() ? Work::Remove : Work::Create);
            }

            // A lost file reply can leave that name occupied. Never replace
            // it with a different version in the receiving import.
            Log::logf(CAT_EXPORT, LOG_WARN,
                      "[%s] local version changed id=%s day=%s, replanning\n", tag_,
                      journal_.id.text, batch.day);
            journal_.id = {};
            journal_.deferred = false;
            journal_.phase = Phase::Planned;
            journal_.firmware = aircannect_version();
            preparing_ = true;
            changed_ = false;
            return next(Work::Inspect);
        }

        files.erase(std::remove_if(files.begin(), files.end(),
                                   [](const File &f) { return !f.included; }), files.end());

        if (!preparing_) {
            if (files.empty()) return next(Work::Remove);

            // A planned Breathing Room POST may have reached the server.
            // Updating STR must preserve the session precheck on every retry.
            const bool verify = scope_ == StorageExportPlannerScope::BreathingRoom &&
                                !batch.oximetry() && *batch.day;
            const Work resume = verify ? Work::VerifyMissing
                : *journal_.id.text ? Work::Upload : Work::Create;

            return refreshed_str_ ? checkpoint(resume) : next(resume);
        }

        if ((!sync_ || saved_) && !select_files(false)) return fail("invalid_import_selection");
        if (!changed_ || files.empty()) return next(saved_ ? Work::Remove : Work::Select);

        const auto key = journal_.rejection_key();
        if (key.empty()) return fail("submission_key_invalid");
        for (const auto &file : files) {
            const auto *rejected = select_inventory(file).rejected_file(batch.path(file));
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

    // The next therapy can rewrite STR independently of this night's EDFs.
    // Keep an acknowledged STR in the import. Recheck it for the receipt.
    const bool dated_str = !preparing_ && !journal_.terminal() && *batch.day &&
                           !strcmp(batch.path(file), "/STR.edf");
    if (dated_str && file.outcome == Outcome::Stored) {
        file.included = true;
        return ExportStep::Working;
    }

    const auto &snapshot = select_inventory(file);
    StorageExportInventoryEntryView entry;
    const bool present = snapshot.find_file(batch.path(file), entry) && entry.info.size >= file.offset;
    const bool same = present && file.size == entry.info.size && file.modified == entry.info.mtime;

    // Only a plan without an import ID can safely replace a pending STR.
    // A receiving import may already contain it after a lost file reply.
    const bool refresh = dated_str && journal_.phase == Phase::Planned && file.outcome == Outcome::Pending;
    if (!preparing_ && !refresh) {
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
    if (!present) {
        if (refresh) refreshed_str_ = true;
        return ExportStep::Working;
    }
    // A changed CSV needs a fresh projection from its new header.
    if (file.offset && file.size && !same) return ExportStep::Working;
    const bool daily = file.directory != CloudBatch::Directory::Common;
    if (daily && entry.local_state_complete &&
        (batch.oximetry() || scope_ != StorageExportPlannerScope::BreathingRoom)) return ExportStep::Working;

    file.size = entry.info.size;
    file.modified = entry.info.mtime;
    file.reason.clear();
    file.outcome = Outcome::Pending;
    char hash[33]{};

    const bool breathing_room = scope_ == StorageExportPlannerScope::BreathingRoom;
    if (file.size - file.offset > batch.file_limit(file, breathing_room)) {
        file.outcome = Outcome::Rejected;
        file.reason = "file_too_large";
    } else if (!hash_file(file, hash)) {
        return fail(error_);
    }

    if (refresh) refreshed_str_ = !same || strcmp(file.hash, hash);
    copy_cstr(file.hash, sizeof(file.hash), hash);

    const auto *rejected = snapshot.rejected_file(batch.path(file));
    if (rejected && journal_.rejection_key(&file) == rejected->key) {
        if (refresh) refreshed_str_ = true;
        note_saved_refusal(*rejected);
        return ExportStep::Working;
    }

    file.included = true;
    if (refresh) return ExportStep::Working;

    changed_ |= !entry.local_state_complete;

    // FAT timestamps can hide rewrites. Refresh a receipt without a hash once.
    if (!strcmp(batch.path(file), "/STR.edf")) {
        changed_ |= strcmp(file.hash, snapshot.str_content_hash()) != 0;
    }

    return ExportStep::Working;
}

ExportStep CloudSyncEngine::receipts() {
    auto &batch = journal_.batch;
    auto &files = batch.files;
    while (cursor_ < files.size() && !files[cursor_].included) ++cursor_;
    if (cursor_ == files.size()) return next(Work::Remove);

    const auto &first = files[cursor_];
    const auto &snapshot = select_inventory(first);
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
        ? journal_.rejection_key() : ExportText{};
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
            ++receipt_files_;
            receipt_bytes_ += file.size - file.offset;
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
