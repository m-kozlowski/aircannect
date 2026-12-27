#include "aerivue_sync_engine.h"

#include <algorithm>
#include <strings.h>

#include "debug_log.h"
#include "export_upload_reader.h"
#include "runtime_clock.h"
#include "version.h"

namespace aircannect {
namespace {

using Phase = CloudImport::Phase;
using Outcome = CloudBatch::Outcome;
using File = CloudBatch::File;

bool account_problem(const char *message) {
    // The API can refuse a valid recording until the account has a time zone.
    return strcasestr(message, "time zone") || strcasestr(message, "timezone") ||
           strcasestr(message, "time_zone");
}

}  // namespace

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

ExportStep AerivueSyncEngine::transfer() {
    switch (work_) {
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
        default: return fail("invalid_phase");
    }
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
            finish(result);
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

void AerivueSyncEngine::finish(const AerivueImportResult &result) {
    auto &phase = journal_.phase;
    auto &batch = journal_.batch;
    phase = result.state == AerivueImportResult::State::Failed ? Phase::Failed : Phase::Done;
    for (auto &file : batch.files) {
        if (file.outcome == Outcome::Rejected) continue;

        if (phase == Phase::Failed) {
            file.reason = result.error;
        } else if (file.outcome != Outcome::Stored) {
            // bytesReceived is cumulative, including retransmissions.
            file.reason = "no_file_reply";
        } else if (!batch.oximetry()) {
            if (result.cpap) {
                file.outcome = Outcome::Confirmed;
                continue;
            }
            file.reason = "missing_cpap_result";
        } else {
            const auto *match = result.recording(batch.name(file));
            if (match && match->imported) {
                file.outcome = Outcome::Confirmed;
                continue;
            }
            if (match && !match->error.empty()) {
                file.reason = match->error;
                file.outcome = account_problem(file.reason.c_str()) ? Outcome::Deferred : Outcome::Rejected;
                continue;
            }
            file.reason = "missing_recording_result";
        }

        file.outcome = phase == Phase::Failed && !account_problem(file.reason.c_str())
            ? Outcome::ImportFailed : Outcome::Deferred;
    }
}

}  // namespace aircannect
