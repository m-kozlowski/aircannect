#pragma once

#include <memory>
#include <vector>

#include "export_import_types.h"
#include "storage_export_paths.h"
#include "storage_export_plan.h"
#include "large_byte_buffer.h"

namespace aircannect {

// One selection from the planner. The remote folder follows from the
// source and the local path. A CSV can start after its metadata line.
struct CloudBatch {
    enum class Outcome { Pending, Stored, Confirmed, Rejected, Deferred, ImportFailed };
    enum class Directory : uint8_t { Common, Day, PreviousDay };
    static constexpr uint64_t BreathingRoomRecordingLimit = 8ULL * 1024 * 1024;

    struct File {
        StorageExportPaths::File location;
        uint64_t offset = 0;
        uint64_t size = 0;
        uint64_t modified = 0;
        char hash[33]{};
        bool included = false;  // Selected for this upload or receipt pass only.
        Directory directory = Directory::Common;

        bool primary = false;  // EDF used for session precheck.
        int16_t offset_minutes = 0;
        Outcome outcome = Outcome::Pending;
        ExportText reason;
    };

    char day[9]{};
    char previous_day[9]{};
    char source[33]{};
    StorageExportPaths paths;
    std::vector<File, LargeAllocator<File>> files;

    bool select(const char *date, const char *oximetry_source = "");
    bool include_previous_day();
    bool add(const char *local_path, const char *upload_name = nullptr, uint64_t offset = 0);
    const char *path(const File &file) const { return paths[file.location.path]; }
    const char *name(const File &file) const { return paths[file.location.name]; }
    bool oximetry() const { return source[0] != 0; }
    uint64_t file_limit(const File &file, bool breathing_room) const {
        if (!oximetry()) return 50ULL * 1024 * 1024;
        if (!breathing_room) return 4ULL * 1024 * 1024;

        // Check a converted CSV against the limit once its wire size is known.
        return file.offset ? UINT64_MAX : BreathingRoomRecordingLimit;
    }
    void folder(const File &file, char (&out)[AC_STORAGE_PATH_MAX]) const;
};

struct CloudImport {
    enum class Phase { Planned, Receiving, Processing, Verifying, Done, Failed };
    enum class Decode { Valid, Damaged, OutOfMemory };

    // Aerivue assigns one ID to the import. Breathing Room assigns an
    // ID to each newly accepted CPAP session, none to skipped sessions.
    ExportUuid id;
    std::vector<ExportUuid, LargeAllocator<ExportUuid>> sessions;
    bool deferred = false;
    CloudBatch batch;
    Phase phase = Phase::Planned;
    ExportText firmware;
    uint64_t retry_413_epoch = 0;

    bool terminal() const { return phase == Phase::Done || phase == Phase::Failed; }
    const char *phase_name() const;

    ExportText rejection_key(const CloudBatch::File *file = nullptr) const;
    std::shared_ptr<const LargeByteBuffer> encode(const char *account) const;
    Decode decode(const char *account, const LargeByteBuffer &bytes, bool per_session = false);
};

}  // namespace aircannect
