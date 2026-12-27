#pragma once

#include <memory>

#include "aerivue_client.h"
#include "storage_export_paths.h"
#include "storage_export_plan.h"
#include "large_byte_buffer.h"

namespace aircannect {

// One selection from the planner. The remote folder follows from the
// source and the local path. A CSV can start after its metadata line.
struct AerivueBatch {
    enum class Outcome { Pending, Stored, Confirmed, Rejected, Deferred, ImportFailed };

    struct File {
        StorageExportPaths::File location;
        uint64_t offset = 0;
        uint64_t size = 0;
        uint64_t modified = 0;
        char hash[33]{};
        bool included = false;  // Selected for this upload or receipt pass only.

        Outcome outcome = Outcome::Pending;
        AerivueText reason;
    };

    char day[9]{};
    char source[33]{};
    StorageExportPaths paths;
    std::vector<File, LargeAllocator<File>> files;

    bool select(const char *date, const char *oximetry_source = "");
    bool add(const char *local_path, const char *upload_name = nullptr, uint64_t offset = 0);
    const char *path(const File &file) const { return paths[file.location.path]; }
    const char *name(const File &file) const { return paths[file.location.name]; }
    bool oximetry() const { return source[0] != 0; }
    uint64_t file_limit() const { return (oximetry() ? 4ULL : 50ULL) * 1024 * 1024; }
    void folder(const File &file, char (&out)[AC_STORAGE_PATH_MAX]) const;
};

struct AerivueImport {
    enum class Phase { Planned, Receiving, Processing, Done, Failed };
    enum class Decode { Valid, Damaged, OutOfMemory };

    AerivueImportId id;
    AerivueBatch batch;
    Phase phase = Phase::Planned;
    AerivueText firmware;

    bool terminal() const { return phase == Phase::Done || phase == Phase::Failed; }
    const char *phase_name() const;
    void finish(const AerivueImportResult &result);

    AerivueText rejection_key(const AerivueBatch::File *file = nullptr) const;
    std::shared_ptr<const LargeByteBuffer> encode(const char *account) const;
    Decode decode(const char *account, const LargeByteBuffer &bytes);
};

}  // namespace aircannect
