#pragma once

#include <optional>

#include "report_oximetry_catalog.h"

namespace aircannect {

struct OximetrySensorDevice;

// Storage receipts are collected before selection, including receipts for a
// different representation of the same ring. No report tiles are needed.
class OximetryExportPlan {
public:
    using DayProvider = std::optional<ReportOximetryExportDay> (*)(
        std::string_view preference, std::string_view day, std::string_view after);
    using SavedSensor = OximetrySensorDevice (*)(const char *ble_source_id);

    struct CsvRange {
        uint64_t size;
        uint64_t modified;
        size_t offset;
        int16_t offset_minutes = 0;
    };
    struct Selection {
        const ReportOximetryRecording *record;
        OximetryArchiveFile kind;
        CsvRange csv;
    };

    void begin(ReportOximetryExportDay day, bool prefer_bin = false);
    const char *sweep_day() const { return sweep_day_; }
    const char *next_source();
    const char *inventory_day() const { return inventory_day_[0] ? inventory_day_ : nullptr; }
    void start_uploads();
    void resume_source_on_upload() { files_[cursor_ - 1].resume_import = true; }

    const ReportOximetryRecording *pending_csv(const char *path, bool include_live);
    bool inspect(const char *path, bool confirmed, const CsvRange *csv = nullptr);
    void skip_rejected(const char *path);
    bool eligible(const char *path, int64_t now, SavedSensor saved,
                  Selection *selection = nullptr);

    bool collecting() const { return collecting_; }
    int64_t next_deadline() const { return deadline_; }

protected:
    struct File {
        std::shared_ptr<const ReportOximetryRecording> record;
        OximetryArchiveFile upload = OximetryArchiveFile::Other;
        bool confirmed = false;
        bool rejected = false;
        bool resume_import = false;
        CsvRange csv{};
    };
    File *find(const char *path, OximetryArchiveFile &kind);

private:
    bool choose(const File &file, int64_t now, SavedSensor saved);

    std::vector<File, LargeAllocator<File>> files_;
    size_t cursor_ = 0;
    bool collecting_ = true;
    char sweep_day_[9]{};
    bool prefer_bin_ = false;
    char inventory_day_[9]{};
    int64_t deadline_ = 0;
};

}  // namespace aircannect
