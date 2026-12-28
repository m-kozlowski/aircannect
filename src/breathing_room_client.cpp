#include "breathing_room_client.h"

#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>

#include "export_json_reply.h"
#include "string_util.h"

namespace aircannect {

bool BreathingRoomClient::error(const char *message) {
    http_.set_error(message);
    return false;
}

bool BreathingRoomClient::check_account(const char *token, ExportAccount &account,
                                        const BackgroundOperationControl *operation) {
    account = {};
    if (!token || !*token) return error("not_configured");

    // This read-only request also works for accounts without Premium access.
    BreathingRoomStatus result;
    if (!status(token, nullptr, 0, result, operation)) return false;

    // The import API provides no stable account identifier.
    if (mbedtls_sha256(reinterpret_cast<const uint8_t *>(token), strlen(token),
                       account.fingerprint.data(), 0) != 0) return error("account_hash_failed");
    return true;
}

bool BreathingRoomClient::status(const char *token, const ExportUuid *ids, size_t count,
                                 BreathingRoomStatus &status,
                                 const BackgroundOperationControl *operation) {
    status = {};
    LargeTextBuffer body;
    body += "{\"sessionIds\":[";
    for (size_t i = 0; i < count; ++i) {
        body += i ? ",\"" : "\"";
        body += ids[i].text;
        body += '"';
    }
    body += "]}";
    if (body.overflowed()) return error("request_alloc_failed");

    ExportJsonReply reply;
    if (!http_.request("POST", "/api/imports/status", body.c_str(), nullptr, token,
                       reply.response, operation) ||
        !reply.parse(http_, 200, "invalid_session_status")) return false;

    const auto &doc = reply.document;
    for (auto key : {"total", "completed", "failed", "pending", "processing"}) {
        if (!doc[key].is<uint32_t>() || doc[key].as<uint32_t>() > count)
            return error("invalid_session_status");
    }

    status.total = doc["total"];
    status.completed = doc["completed"];
    status.failed = doc["failed"];
    status.waiting = doc["pending"].as<uint32_t>() + doc["processing"].as<uint32_t>();
    if (status.total != status.completed + status.failed + status.waiting)
        return error("invalid_session_status");
    return true;
}

bool BreathingRoomClient::precheck(const char *token, const Head *heads, size_t count,
                                   bool *existing, const BackgroundOperationControl &operation) {
    LargeTextBuffer body;
    body += "{\"candidates\":[";
    for (size_t i = 0; i < count; ++i) {
        unsigned char encoded[345];
        size_t length;
        if (mbedtls_base64_encode(encoded, sizeof(encoded), &length,
                                  heads[i].data(), heads[i].size()) != 0)
            return error("head_encode_failed");

        char id[16];
        snprintf(id, sizeof(id), "%u", unsigned(i));
        body += i ? ",{\"id\":\"" : "{\"id\":\"";
        body += id;
        body += "\",\"head\":\"";
        body.append(reinterpret_cast<const char *>(encoded), length);
        body += "\"}";
    }
    body += "]}";
    if (body.overflowed()) return error("request_alloc_failed");

    ExportJsonReply reply;
    if (!http_.request("POST", "/api/imports/precheck", body.c_str(), nullptr, token,
                       reply.response, &operation) ||
        !reply.parse(http_, 200, "invalid_precheck")) return false;

    // The API returns verdicts in input order. A filtered candidate must
    // never move a neighbour's confirmation to another recording.
    const auto rows = reply.document["verdicts"].as<JsonArrayConst>();
    if (!rows || rows.size() != count) return error("invalid_precheck");
    uint32_t found = 0;
    size_t i = 0;
    for (const auto row : rows) {
        uint32_t index;
        const auto id = row["id"].as<const char *>();
        if (!id || !parse_uint32_decimal(id, index) || index != i ||
            (row["verdict"] != "existing" && row["verdict"] != "new"))
            return error("invalid_precheck");
        existing[i] = row["verdict"] == "existing";
        found += existing[i++];
    }

    if (reply.document["existingCount"] != found || reply.document["newCount"] != count - found)
        return error("invalid_precheck");
    return true;
}

bool BreathingRoomClient::upload_refused(ExportText &reason) const {
    if (strcmp(last_error(), "http_413")) return false;
    reason = "file_too_large";
    return true;
}

bool BreathingRoomClient::upload(const char *token, const ExportUploadFiles &files,
                                 BreathingRoomUpload &out,
                                 const BackgroundOperationControl &operation) {
    out = {};
    ExportJsonReply reply;
    // The response contains a date, time and UUID for every new session.
    // Only the bytes received are allocated, including for large nights.
    reply.response.body_limit += 160 * files.count;
    ExportUploadResult sent;
    if (!http_.upload_files("/api/imports/upload", token, files, sent, reply.response, operation))
        return upload_refused(out.refusal);

    if (!reply.parse(http_, 201, "invalid_upload_reply")) return false;

    const auto &doc = reply.document;
    const auto sessions = doc["sessions"].as<JsonArrayConst>();
    if (!sessions || sessions.size() > files.count ||
        !doc["created"].is<uint32_t>() || !doc["skipped"].is<uint32_t>() ||
        !doc["deferred"].is<uint32_t>() || doc["created"] != sessions.size())
        return error("invalid_upload_reply");

    out.bytes = sent.bytes;
    out.skipped = doc["skipped"];
    out.deferred = doc["deferred"];
    out.sessions.reserve(sessions.size());
    for (const auto row : sessions) {
        const auto id = row["id"].as<JsonString>();
        if (!out.sessions.emplace_back().assign(id.c_str(), id.size()))
            return error("invalid_session_id");
    }
    return true;
}

bool BreathingRoomClient::upload_oximetry(const char *token, const ExportUpload &file,
                                          ExportText &rejection,
                                          const BackgroundOperationControl &operation) {
    rejection.clear();
    auto part = file;
    const auto files = ExportUploadFiles::single(part);

    ExportJsonReply reply;
    ExportUploadResult sent;
    if (!http_.upload_files("/api/oximetry/upload", token, files, sent, reply.response, operation))
        return upload_refused(rejection);

    if (!reply.parse(http_, 200, "invalid_oximetry_reply")) return false;

    const auto rows = reply.document["results"].as<JsonArrayConst>();
    if (rows.size() != 1 || rows[0]["filename"] != file.name)
        return error("invalid_oximetry_reply");

    const auto result = rows[0]["status"];
    if (result == "imported" || result == "replaced") return true;
    const auto reason = rows[0]["reason"].as<const char *>();
    if (result != "rejected" || !reason || !*reason) return error("invalid_oximetry_reply");
    if (!strcmp(reason, "storage error")) return error("remote_storage_error");

    rejection = reason;
    return true;
}

}  // namespace aircannect
