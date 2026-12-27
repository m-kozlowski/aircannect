#pragma once

#include <vector>

#include "export_http_client.h"
#include "export_import_types.h"

namespace aircannect {

struct BreathingRoomUpload {
    std::vector<ExportUuid, LargeAllocator<ExportUuid>> sessions;
    uint32_t skipped = 0;
    uint32_t deferred = 0;
    uint64_t bytes = 0;
};

struct BreathingRoomStatus {
    uint32_t total = 0;
    uint32_t completed = 0;
    uint32_t failed = 0;
    uint32_t waiting = 0;
};

class BreathingRoomClient {
public:
    bool check_account(const char *token, ExportAccount &account,
                       const BackgroundOperationControl *operation = nullptr);
    bool status(const char *token, const ExportUuid *ids, size_t count,
                BreathingRoomStatus &status, const BackgroundOperationControl *operation);
    bool upload(const char *token, const ExportUploadFiles &files, BreathingRoomUpload &out,
                const BackgroundOperationControl &operation);

    // Precheck identifies a session by the first 256 bytes of its primary EDF.
    using Head = std::array<uint8_t, 256>;
    bool precheck(const char *token, const Head *heads, size_t count, bool *existing,
                  const BackgroundOperationControl &operation);

    bool upload_oximetry(const char *token, const ExportUpload &file, ExportText &rejection,
                         const BackgroundOperationControl &operation);

    void disconnect() { http_.disconnect(); }
    const char *last_error() const { return http_.last_error(); }
    uint32_t retry_after_ms() const { return http_.retry_after_ms(); }

private:
    bool error(const char *message);
    ExportHttpClient http_{"breathingroom.io", "BR", "Breathing-Room-Version", "2026-09-28"};
};

}  // namespace aircannect
