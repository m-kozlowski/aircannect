#include "aerivue_client.h"

#include <ArduinoJson.h>
#include <mbedtls/sha256.h>
#include <string_view>

#include "hex_util.h"
#include "large_json_allocator.h"

namespace aircannect {
namespace {

struct Reply {
    ExportHttpResponse response;
    LargeJsonAllocator allocator;
    JsonDocument document{&allocator};

    bool parse(ExportHttpClient &http, int expected, const char *error) {
        if (response.status == expected &&
            !deserializeJson(document, response.body.c_str(), response.body.length())) {
            return true;
        }

        http.set_error(allocator.allocation_failed() ? "response_alloc_failed" : error);
        return false;
    }
};

bool matches_path(const ExportUpload &file, JsonString path) {
    if (!path) return false;
    std::string_view expected(file.path);
    std::string_view actual(path.c_str(), path.size());

    if (!expected.empty()) {
        if (actual.size() <= expected.size() || actual.substr(0, expected.size()) != expected ||
            actual[expected.size()] != '/') return false;
        actual.remove_prefix(expected.size() + 1);
    }
    return actual == file.name;
}

}  // namespace

bool AerivueImportId::assign(const char *value, size_t length) {
    if (!value || length != sizeof(text) - 1) return false;
    for (size_t i = 0; i < length; ++i) {
        const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? value[i] != '-' : hex_nibble(value[i]) < 0) return false;
    }

    memcpy(text, value, length);
    text[length] = 0;
    return true;
}

const AerivueImportResult::Recording *AerivueImportResult::recording(const char *name) const {
    const Recording *match = nullptr;
    for (const auto &item : recordings) {
        if (item.name != name) continue;
        if (match) return nullptr;
        match = &item;
    }
    return match;
}

bool AerivueClient::check_account(const char *key, AerivueAccount &account,
                                  const BackgroundOperationControl *operation) {
    account = {};
    if (!key || !*key) {
        http_.set_error("not_configured");
        return false;
    }

    Reply reply;
    if (!http_.request("GET", "/api/v1/me", nullptr, nullptr, key, reply.response, operation) ||
        !reply.parse(http_, 200, "invalid_account")) return false;

    const JsonString email = reply.document["account"]["email"].as<JsonString>();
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

bool AerivueClient::create(const char *key, AerivueImportId &id,
                           const BackgroundOperationControl &operation) {
    Reply reply;
    if (!http_.request("POST", "/api/v1/imports", nullptr, nullptr, key, reply.response, &operation) ||
        !reply.parse(http_, 201, "invalid_import_id")) return false;

    const auto value = reply.document["id"].as<JsonString>();
    if (id.assign(value.c_str(), value.size())) return true;

    http_.set_error("invalid_import_id");
    return false;
}

bool AerivueClient::upload(const char *key, const AerivueImportId &id,
                           const ExportUpload &request, AerivueText &rejection) {
    char path[64];
    snprintf(path, sizeof(path), "/api/v1/imports/%s/files", id.text);
    Reply reply;
    ExportUploadResult upload;
    rejection.clear();

    if (!http_.upload_file(path, key, request, upload, reply.response)) {
        if (strcmp(http_.last_error(), "http_413")) return false;
        rejection = "http_413";
        return true;
    }

    if (!reply.parse(http_, 201, "invalid_file_reply")) return false;
    const auto &doc = reply.document;
    if (!doc["stored"].is<bool>() || !doc["bytes"].is<uint64_t>() ||
        doc["bytes"].as<uint64_t>() != upload.bytes ||
        !matches_path(request, doc["path"].as<JsonString>())) {
        http_.set_error("invalid_file_reply");
        return false;
    }

    if (!doc["stored"].as<bool>()) rejection = "not_stored";
    return true;
}

bool AerivueClient::process(const char *key, const AerivueImportId &id,
                            const BackgroundOperationControl &operation) {
    char path[64];
    snprintf(path, sizeof(path), "/api/v1/imports/%s/process", id.text);
    ExportHttpResponse response;
    if (!http_.request("POST", path, nullptr, nullptr, key, response, &operation)) return false;
    if (response.status == 202) return true;

    http_.set_error("invalid_process_reply");
    return false;
}

bool AerivueClient::status(const char *key, const AerivueImportId &id,
                           AerivueImportResult &result, const BackgroundOperationControl &operation) {
    char path[64];
    snprintf(path, sizeof(path), "/api/v1/imports/%s", id.text);
    Reply reply;
    using State = AerivueImportResult::State;
    result = {};

    if (!http_.request("GET", path, nullptr, nullptr, key, reply.response, &operation)) {
        if (strcmp(http_.last_error(), "http_404")) return false;
        result.state = State::Missing;
        return true;
    }

    if (!reply.parse(http_, 200, "invalid_import_reply")) return false;
    const auto &doc = reply.document;
    if (doc["status"] == "receiving") return true;
    if (doc["status"] == "importing") {
        result.state = State::Importing;
        return true;
    }
    if (doc["status"] == "failed") {
        result.state = State::Failed;
        result.error = doc["error"] | "import_failed";
        if (result.error.empty()) result.error = "import_failed";
        return true;
    }
    if (doc["status"] != "done") {
        http_.set_error("unknown_import_status");
        return false;
    }

    result.state = State::Done;
    const auto cpap = doc["result"]["cpap"];
    result.cpap = cpap["sessionsImported"].is<uint32_t>() &&
                  cpap["sessionsSkipped"].is<uint32_t>();

    for (const auto recording : doc["result"]["oximetry"].as<JsonArrayConst>()) {
        const auto name = recording["name"].as<JsonString>();
        if (!name.size()) continue;

        auto &item = result.recordings.emplace_back();
        item.name.assign(name.c_str(), name.size());
        item.imported = recording["status"] == "imported";
        if (recording["status"] == "refused") {
            item.error = recording["error"] | "refused";
            if (item.error.empty()) item.error = "refused";
        }
    }

    return true;
}

}  // namespace aircannect
