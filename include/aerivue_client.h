#pragma once

#include <array>
#include <string>
#include <vector>

#include "export_http_client.h"
#include "large_allocator.h"

namespace aircannect {

struct AerivueAccount {
    // Upload API exposes the account email but no stable numeric ID.
    std::array<uint8_t, 32> fingerprint{};
};

struct AerivueImportId {
    char text[37]{};
    bool assign(const char *value, size_t length);
};

using AerivueText = std::basic_string<char, std::char_traits<char>, LargeAllocator<char>>;

struct AerivueImportResult {
    enum class State { Receiving, Importing, Done, Failed, Missing };
    struct Recording {
        AerivueText name;
        bool imported = false;
        AerivueText error;
    };

    State state = State::Receiving;
    bool cpap = false;
    AerivueText error;
    std::vector<Recording, LargeAllocator<Recording>> recordings;

    const Recording *recording(const char *name) const;
};

class AerivueClient {
public:
    bool check_account(const char *key, AerivueAccount &account,
                       const BackgroundOperationControl *operation = nullptr);

    bool create(const char *key, AerivueImportId &id,
                const BackgroundOperationControl &operation);
    bool upload(const char *key, const AerivueImportId &id,
                const ExportUpload &request, AerivueText &rejection);
    bool process(const char *key, const AerivueImportId &id,
                 const BackgroundOperationControl &operation);
    bool status(const char *key, const AerivueImportId &id,
                AerivueImportResult &result, const BackgroundOperationControl &operation);

    void disconnect() { http_.disconnect(); }
    const char *last_error() const { return http_.last_error(); }
    uint32_t retry_after_ms() const { return http_.retry_after_ms(); }
    bool dropped() const { return http_.drop() != ExportHttpClient::Drop::None; }

private:
    ExportHttpClient http_{"aerivue.app", "AERIVUE"};
};

}  // namespace aircannect
