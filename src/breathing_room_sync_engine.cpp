#include "breathing_room_sync_engine.h"

#include <algorithm>

#include "calendar_utils.h"
#include "debug_log.h"
#include "edf_file_inventory.h"
#include "edf_storage_catalog.h"
#include "runtime_clock.h"
#include "string_util.h"

namespace aircannect {
namespace {

using Phase = CloudImport::Phase;
using Directory = CloudBatch::Directory;
using File = CloudBatch::File;
using Outcome = CloudBatch::Outcome;
using Kind = EdfInventoryFileKind;

}  // namespace

bool BreathingRoomSyncEngine::pair_with_previous_day(const StorageExportInventory &day) const {
    // At therapy end the recorder supplies the actual directories. After a
    // restart only the card remains. Look for a signal starting at local noon.
    if (sync_->reason == ExportReason::PostTherapy) {
        return sync_->session_days && sync_->session_days->size() > 1;
    }
    if (*sync_->day) return false;

    int year;
    unsigned month, date;
    if (!calendar_parse_yyyymmdd(day.loaded_datalog_day(), year, month, date)) return false;

    const EdfLocalDateTime noon{year, int(month), int(date), 12, 0, 0};
    for (auto kind : {EdfFileKind::Brp, EdfFileKind::Pld, EdfFileKind::Sa2}) {
        char path[AC_STORAGE_PATH_MAX];
        StorageExportInventoryEntryView entry;
        if (edf_datalog_path(kind, noon, path, sizeof(path)) && day.find_file(path, entry)) return true;
    }
    return false;
}

bool BreathingRoomSyncEngine::select_files(bool recovered) {
    auto &batch = journal_.batch;
    if (batch.oximetry()) {
        for (const auto &file : batch.files) {
            const char *name = storage_basename_from_path(batch.path(file));
            const char *ext = strrchr(name, '.');
            if (!ext || (file.offset ? strcmp(ext, ".csv") : strcmp(ext, ".bin"))) return false;
        }
        return true;
    }
    auto &files = batch.files;
    const auto original = files.size();
    std::sort(files.begin(), files.end(), [&](const File &a, const File &b) {
        return strcmp(batch.name(a), batch.name(b)) < 0;
    });

    // The ResMed importer ignores stubs and groups neighbouring sessions.
    // Keep each complete set together. The precheck order is BRP, PLD, SA2.
    size_t kept = 0;
    bool pending = false;
    for (size_t i = 0; i < original;) {
        const char *name = batch.name(files[i]);
        const auto begin = kept;
        bool signal = false;
        bool stub = false;
        do {
            auto &file = files[i];
            EdfInventoryEntry entry;
            if (edf_inventory_describe_path(batch.path(file), entry) && entry.kind != Kind::Tcv &&
                entry.kind != Kind::IdentificationCrc) {
                file.primary = !signal &&
                    (entry.kind == Kind::Brp || entry.kind == Kind::Pld || entry.kind == Kind::Sa2);

                if (file.primary) {
                    signal = true;
                    stub = file.size < (entry.kind == Kind::Brp ? 4096 : 256);
                }
                if (kept != i) files[kept] = std::move(file);
                ++kept;
            }
            ++i;
        } while (i < original && !strncmp(name, batch.name(files[i]), 15));

        if (kept == begin || files[begin].directory == Directory::Common) continue;
        if (!signal || stub) {
            kept = begin;
            continue;
        }
        for (size_t k = begin; k < kept; ++k) pending |= files[k].included;
    }

    files.resize(kept);
    if (recovered) return kept == original;

    if (!pending) {
        // A directory can contain only stubs in addition to confirmed data.
        files.erase(std::remove_if(files.begin(), files.end(),
                                   [](const File &f) { return f.directory != Directory::Common; }), files.end());
        batch.day[0] = 0;
        batch.previous_day[0] = 0;
    }
    return true;
}

struct BreathingRoomSyncEngine::Upload {
    BreathingRoomSyncEngine &engine;
    const BackgroundOperationControl &op;
    StorageStreamReader stream;
    bool roots_only;
    size_t cursor = 0;
    const File *file = nullptr;

    bool send(const File &item) const {
        return item.outcome == Outcome::Pending &&
               (!roots_only || item.directory == Directory::Common);
    }

    static bool describe(void *ctx, size_t index, ExportUpload &part) {
        auto &upload = *static_cast<Upload *>(ctx);
        const auto &batch = upload.engine.journal_.batch;
        if (!index) upload.cursor = 0;
        while (upload.cursor < batch.files.size()) {
            const auto &item = batch.files[upload.cursor++];
            if (!upload.send(item)) continue;
            upload.file = &item;

            part.name = batch.name(item);
            part.size = item.size;
            part.read = read;
            part.ctx = ctx;
            return true;
        }
        return false;
    }

    static bool read(void *ctx, uint8_t *out, size_t size, size_t &got) {
        auto &upload = *static_cast<Upload *>(ctx);
        auto &engine = upload.engine;
        auto &stream = upload.stream;
        if (!stream.open()) {
            engine.configure_stream(stream, *upload.file);
            if (!stream.open(upload.op, engine.error_, sizeof(engine.error_))) return false;
        }

        if (!stream.read_exact(out, size, upload.op, engine.error_, sizeof(engine.error_))) return false;
        got = size;
        if (stream.offset() == stream.size()) stream.close(true);
        return true;
    }
};

ExportStep BreathingRoomSyncEngine::transfer() {
    if (journal_.batch.oximetry()) {
        if (work_ == Work::Create) return next(Work::Upload);
        if (work_ == Work::Upload) return upload_recording();
        return fail("invalid_recording_phase");
    }

    switch (work_) {
        case Work::Create: return upload(false);
        case Work::Status: return poll_sessions();
        case Work::VerifyMissing: return verify_sessions();
        default: return fail("invalid_import_phase");
    }
}

ExportStep BreathingRoomSyncEngine::upload(bool roots_only) {
    auto &batch = journal_.batch;
    auto op = operation();
    Upload body{*this, op, {}, roots_only};
    ExportUploadFiles parts{0, &body, Upload::describe};
    uint64_t bytes = 0;
    for (const auto &file : batch.files) {
        if (!body.send(file)) continue;
        bytes += file.size;
        ++parts.count;
    }
    if (!parts.count) return finish();
    if (parts.count > 1000) return finish("too_many_files");

    op.timeout_ms += std::min<uint64_t>(600000, bytes * 1000 / 8192);
    BreathingRoomUpload result;
    error_[0] = 0;
    if (!client_.upload(config_.key, parts, result, op)) {
        return *error_ ? fail(error_) : remote_failure();
    }
    if (!result.refusal.empty()) return finish(result.refusal.c_str());

    Log::logf(CAT_EXPORT, LOG_INFO,
              "[BR] day=%s%s%s files=%u bytes=%llu created=%u skipped=%lu deferred=%lu\n",
              batch.previous_day, *batch.previous_day ? "," : "", batch.day,
              unsigned(parts.count), static_cast<unsigned long long>(result.bytes),
              unsigned(result.sessions.size()), static_cast<unsigned long>(result.skipped),
              static_cast<unsigned long>(result.deferred));

    if (roots_only || !*batch.day) return finish();
    for (auto &file : batch.files) {
        if (file.outcome == Outcome::Pending) file.outcome = Outcome::Stored;
    }

    cursor_ = 0;
    journal_.deferred = result.deferred != 0;
    if (result.sessions.empty()) {
        journal_.phase = Phase::Verifying;
        return checkpoint(Work::VerifyMissing);
    }

    journal_.sessions = std::move(result.sessions);
    journal_.phase = Phase::Processing;
    poll_due_ = poll_started_ = 0;
    return checkpoint(Work::Status);
}

ExportStep BreathingRoomSyncEngine::poll_sessions() {
    if (poll_due_ && !millis_deadline_reached(millis(), poll_due_)) return ExportStep::Waiting;

    const auto op = operation();
    const auto &ids = journal_.sessions;
    BreathingRoomStatus result;
    if (!client_.status(config_.key, ids.data(), ids.size(), result, &op)) return remote_failure();

    if (result.waiting) {
        if (!poll_started_) poll_started_ = millis();
        if (millis_elapsed_at_least(millis(), poll_started_, 60000)) return fail("import_pending");
        poll_due_ = nonzero_millis(millis() + PollMs);
        return ExportStep::Waiting;
    }

    if (result.failed) return finish("session_parse_failed");
    if (result.total != ids.size()) return fail("session_status_missing");

    const auto &files = journal_.batch.files;
    const size_t count = std::count_if(files.begin(), files.end(), [](const File &f) { return f.primary; });
    if (count == ids.size() && !journal_.deferred) return finish();

    journal_.sessions.clear();
    journal_.phase = Phase::Verifying;
    cursor_ = 0;
    return checkpoint(Work::VerifyMissing);
}

ExportStep BreathingRoomSyncEngine::verify_sessions() {
    // A skipped session has no ID. After a lost reply none of the IDs
    // are known. Check presence, which can precede parsing on the server.
    const auto &batch = journal_.batch;
    const bool lost_reply = journal_.phase == Phase::Planned;
    constexpr size_t limit = 16;
    std::vector<BreathingRoomClient::Head, LargeAllocator<BreathingRoomClient::Head>> heads;
    heads.reserve(limit);
    const auto op = operation();
    while (cursor_ < batch.files.size() && heads.size() < limit) {
        const auto &file = batch.files[cursor_++];
        if (!file.primary || file.outcome == Outcome::Rejected) continue;

        // A single head can match its neighbour. Never split the two sides
        // of noon between precheck requests, even on a busy card.
        if (heads.size() + 1 == limit && file.directory == Directory::PreviousDay) {
            const auto neighbour = std::find_if(batch.files.begin() + cursor_, batch.files.end(),
                [](const File &f) { return f.primary && f.outcome != Outcome::Rejected; });

            if (neighbour != batch.files.end() && neighbour->directory == Directory::Day) {
                --cursor_;
                break;
            }
        }

        auto &head = heads.emplace_back();
        StorageStreamReader stream;
        configure_stream(stream, file);
        if (!stream.open(op, error_, sizeof(error_)) ||
            !stream.read_exact(head.data(), head.size(), op, error_, sizeof(error_))) return fail(error_);
    }

    if (!heads.empty()) {
        bool existing[limit]{};
        if (!client_.precheck(config_.key, heads.data(), heads.size(), existing, op)) return remote_failure();
        for (size_t i = 0; i < heads.size(); ++i) {
            if (existing[i]) continue;
            if (lost_reply) return next(Work::Create);
            return finish(journal_.deferred ? "import_deferred" : "missing_session");
        }
    }

    if (cursor_ < batch.files.size()) return ExportStep::Working;
    Log::logf(CAT_EXPORT, LOG_INFO, "[BR] day=%s precheck=existing after=%s\n",
              batch.day, lost_reply ? "lost_reply" : "upload");

    // Precheck does not cover STR.edf or device identity.
    if (lost_reply) return upload(true);
    return finish();
}

ExportStep BreathingRoomSyncEngine::finish(const char *error) {
    const bool deferred = error && journal_.deferred;
    for (auto &file : journal_.batch.files) {
        if (file.outcome == Outcome::Rejected) continue;
        file.outcome = deferred ? Outcome::Deferred : error ? Outcome::ImportFailed : Outcome::Confirmed;
        if (error) file.reason = error;
    }

    journal_.phase = error && !deferred ? Phase::Failed : Phase::Done;
    journal_.sessions.clear();
    journal_.deferred = false;
    client_.disconnect();
    inventory_.reset();
    other_day_.reset();
    cursor_ = 0;
    return checkpoint(Work::Catalog);
}

}  // namespace aircannect
