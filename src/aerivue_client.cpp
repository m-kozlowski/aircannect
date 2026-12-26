#include "aerivue_client.h"

#include <ArduinoJson.h>
#include <mbedtls/sha256.h>

#include "large_json_allocator.h"

namespace aircannect {

bool AerivueClient::check_account(const char *key, AerivueAccount &account,
                                  const BackgroundOperationControl *operation) {
    account = {};
    if (!key || !*key) {
        http_.set_error("not_configured");
        return false;
    }

    ExportHttpResponse response;
    if (!http_.request("GET", "/api/v1/me", nullptr, nullptr, key, response, operation)) {
        return false;
    }

    LargeJsonAllocator allocator;
    JsonDocument document(&allocator);
    const auto error = deserializeJson(document, response.body.c_str(), response.body.length());
    if (error || response.status != 200) {
        http_.set_error(allocator.allocation_failed() ? "response_alloc_failed" : "invalid_account");
        return false;
    }

    const JsonString email = document["account"]["email"].as<JsonString>();
    if (!email.size()) {
        http_.set_error("invalid_account");
        return false;
    }

    if (mbedtls_sha256(reinterpret_cast<const uint8_t *>(email.c_str()),
                       email.size(), account.fingerprint.data(), 0) != 0) {
        http_.set_error("account_hash_failed");
        return false;
    }
    return true;
}

}  // namespace aircannect
