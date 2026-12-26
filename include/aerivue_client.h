#pragma once

#include <array>
#include "export_http_client.h"

namespace aircannect {

struct AerivueAccount {
    // Upload API exposes the account email but no stable numeric ID.
    std::array<uint8_t, 32> fingerprint{};
};

class AerivueClient {
public:
    bool check_account(const char *key, AerivueAccount &account,
                       const BackgroundOperationControl *operation = nullptr);

    const char *last_error() const { return http_.last_error(); }
    uint32_t retry_after_ms() const { return http_.retry_after_ms(); }

private:
    ExportHttpClient http_{"aerivue.app", "AERIVUE"};
};

}  // namespace aircannect
