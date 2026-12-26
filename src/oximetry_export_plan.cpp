#include "oximetry_export_plan.h"
#include "oximetry_status.h"

#include <algorithm>
#include <cstring>

namespace aircannect {

void OximetryExportPlan::begin(ReportOximetryExportDay day, bool prefer_bin) {
    decltype(files_)().swap(files_);
    files_.reserve(day.rows.size());
    for (auto &row : day.rows) files_.push_back({std::move(row)});

    memcpy(sweep_day_, day.sweep_day, sizeof(sweep_day_));
    cursor_ = 0;
    collecting_ = true;
    prefer_bin_ = prefer_bin;
    inventory_day_[0] = 0;
    deadline_ = 0;
}

const char *OximetryExportPlan::next_source() {
    while (cursor_ < files_.size()) {
        const char *source = files_[cursor_].record->source;
        const auto day = files_[cursor_].record->directory_day();
        day.copy(inventory_day_, 8);
        bool needed = collecting_;
        do {
            const auto &f = files_[cursor_++];
            needed |= f.resume_import || ((!*sweep_day_ || day == sweep_day_) &&
                                          f.upload != OximetryArchiveFile::Other && !f.confirmed);
        } while (cursor_ < files_.size() && !strcmp(source, files_[cursor_].record->source) &&
                 day == files_[cursor_].record->directory_day());
        if (needed) return source;
    }
    return nullptr;
}

void OximetryExportPlan::start_uploads() {
    collecting_ = false;
    cursor_ = 0;
}

OximetryExportPlan::File *OximetryExportPlan::find(const char *path, OximetryArchiveFile &kind) {
    std::string_view source, suffix, id;
    if (!oximetry_archive_path(path, source, suffix)) return nullptr;
    kind = oximetry_recording_file(source, suffix, id);
    if (kind == OximetryArchiveFile::Other) return nullptr;

    const auto key = std::make_pair(source, id);
    auto it = std::lower_bound(files_.begin(), files_.end(), key,
        [](const File &f, const auto &k) { return f.record->key() < k; });
    return it != files_.end() && it->record->key() == key ? &*it : nullptr;
}

const ReportOximetryRecording *OximetryExportPlan::pending_csv(const char *path, bool include_live) {
    OximetryArchiveFile kind;
    const auto *file = find(path, kind);
    if (!file || file->confirmed || file->upload == OximetryArchiveFile::RingBin) return nullptr;

    return kind == OximetryArchiveFile::RingCsv || (include_live && kind == OximetryArchiveFile::LiveCsv)
        ? file->record.get() : nullptr;
}

bool OximetryExportPlan::inspect(const char *path, bool confirmed, const CsvRange *csv) {
    OximetryArchiveFile kind;
    auto *file = find(path, kind);
    if (!file) return false;

    file->confirmed |= confirmed;
    if (kind == OximetryArchiveFile::RingBin) {
        if (prefer_bin_) file->upload = kind;
    } else if (file->upload != OximetryArchiveFile::RingBin) {
        file->upload = kind;
        if (csv) file->csv = *csv;
    }
    return true;
}

void OximetryExportPlan::skip_rejected(const char *path) {
    OximetryArchiveFile kind;
    auto *file = find(path, kind);
    if (file && file->upload == kind) file->rejected = true;
}

bool OximetryExportPlan::eligible(const char *path, int64_t now, SavedSensor saved,
                                  Selection *selection) {
    OximetryArchiveFile kind;
    const auto *file = find(path, kind);
    if (!file || file->upload != kind || file->confirmed || file->rejected) return false;
    if (!choose(*file, now, saved)) return false;

    if (selection) *selection = {file->record.get(), kind, file->csv};
    return true;
}

bool OximetryExportPlan::choose(const File &file, int64_t now, SavedSensor saved) {
    const auto &r = *file.record;
    // On a whole-archive pass each original is decided in its own day,
    // with all of its own overlaps present (overlap is not transitive).
    if (*sweep_day_ && r.directory_day() != sweep_day_) return false;
    const bool live = r.csv_bytes != 0;
    bool counterpart_ready = false;

    for (const auto &other : files_) {
        const auto &s = *other.record;
        if (&other == &file || r.identity_conflict || s.identity_conflict ||
            strcmp(r.device, s.device) || !r.overlaps(s)) continue;
        if (other.confirmed) return false;
        if (other.upload == OximetryArchiveFile::Other || live == (s.csv_bytes != 0)) continue;

        // Ring live samples are nominally 1 Hz; CSV timestamps have no fixed interval in the catalog.
        counterpart_ready = true;
        const auto &memory = live ? other : file;
        const bool prefer_live = memory.upload != OximetryArchiveFile::RingBin &&
                                 memory.record->interval_s > 1;
        if (live != prefer_live) return false;
    }

    const bool before_deadline = !counterpart_ready && now < r.next_noon_s;
    if (file.upload == OximetryArchiveFile::RingBin || (!prefer_bin_ && !before_deadline)) return true;

    char ble[17];
    const char *device = live ? r.source : r.device;
    if (!live && oximetry_ble_source(r.peer, ble)) device = ble;
    const bool downloads_enabled = !strncmp(device, "ble-", 4) && saved && saved(device).recordings;
    if (prefer_bin_) return !downloads_enabled;

    if (r.peer[0] ? downloads_enabled : !live) {
        if (!deadline_ || r.next_noon_s < deadline_) deadline_ = r.next_noon_s;
        return false;
    }
    return true;
}

}  // namespace aircannect
