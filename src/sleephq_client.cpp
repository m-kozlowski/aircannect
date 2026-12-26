#include "sleephq_client.h"

#include <ArduinoJson.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "debug_log.h"
#include "json_util.h"
#include "string_util.h"

namespace aircannect {
namespace {

static constexpr size_t SLEEPHQ_TOKEN_RESERVE = 2048;
static constexpr size_t SLEEPHQ_AUTH_BODY_RESERVE = 384;
static constexpr size_t SLEEPHQ_CREATE_IMPORT_BODY_RESERVE = 96;

const char *json_string_or_empty(JsonVariantConst value) {
    return value.is<const char *>() ? value.as<const char *>() : "";
}

enum class UrlEncodeResult : uint8_t {
    Success,
    Invalid,
    NoMemory,
};

UrlEncodeResult append_url_encoded_component(LargeTextBuffer &out,
                                             const char *value) {
    if (!value) return UrlEncodeResult::Invalid;

    static constexpr char HEX_DIGITS[] = "0123456789ABCDEF";
    for (size_t i = 0; i < AC_STORAGE_PATH_MAX; ++i) {
        const uint8_t ch = static_cast<uint8_t>(value[i]);
        if (ch == 0) return UrlEncodeResult::Success;

        const bool unreserved =
            (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
            ch == '.' || ch == '~';

        if (unreserved) {
            if (!out.append(value + i, 1)) return UrlEncodeResult::NoMemory;
        } else {
            const char encoded[] = {
                '%', HEX_DIGITS[ch >> 4], HEX_DIGITS[ch & 0x0f]};
            if (!out.append(encoded, sizeof(encoded))) {
                return UrlEncodeResult::NoMemory;
            }
        }
    }
    return UrlEncodeResult::Invalid;
}

}  // namespace

bool SleepHqClient::configure(const SleepHqConfig &config) {
    disconnect();
    if (strcmp(config_.client_id, config.client_id) || strcmp(config_.team_id, config.team_id))
        oximetry_device_id_ = 0;
    config_ = config;
    access_token_.clear();
    set_error("");
    return configured();
}

bool SleepHqClient::configured() const {
    return config_.client_id[0] && config_.client_secret[0];
}

template <typename Attempt>
bool SleepHqClient::with_reconnect(bool read_only, Attempt attempt) {
    if (attempt()) return true;
    if (http_.drop() == ExportHttpClient::Drop::None || (!read_only && reply_lost())) return false;

    // The failed transport was closed. A new open checks both the operation
    // deadline and TLS memory admission again. Never replay a submitted POST.
    Log::logf(CAT_EXPORT, LOG_DEBUG, "[SLEEPHQ] reconnecting after %s\n", last_error());
    return attempt();
}

bool SleepHqClient::request(const char *method,
                            const char *path,
                            const char *body,
                            const char *content_type,
                            ExportHttpResponse &out,
                            ExportHttpBodyCallback body_callback,
                            void *body_ctx,
                            const BackgroundOperationControl *operation) {
    if (!access_token_.length() && !authenticate(operation)) return false;

    auto send = [&] {
        return http_.request(method, path, body, content_type, access_token_.c_str(),
                             out, operation, body_callback, body_ctx);
    };
    const bool read_only = !strcmp(method, "GET");
    if (with_reconnect(read_only, send)) return true;
    if (out.status != 401) return false;

    access_token_.clear();
    disconnect();
    return authenticate(operation) && with_reconnect(read_only, send);
}

bool SleepHqClient::form_encode_append(LargeTextBuffer &out,
                                       const char *value) {
    static const char HEX_DIGITS[] = "0123456789ABCDEF";
    for (const unsigned char *p =
             reinterpret_cast<const unsigned char *>(value ? value : "");
         *p; ++p) {
        const unsigned char c = *p;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else if (c == ' ') {
            out += '+';
        } else {
            out += '%';
            out += HEX_DIGITS[(c >> 4) & 0x0F];
            out += HEX_DIGITS[c & 0x0F];
        }
        if (out.overflowed()) return false;
    }
    return true;
}

bool SleepHqClient::authenticate(
    const BackgroundOperationControl *operation) {
    if (!configured()) {
        set_error("not_configured");
        return false;
    }

    LargeTextBuffer body;
    if (!body.reserve(SLEEPHQ_AUTH_BODY_RESERVE)) {
        set_error("request_alloc_failed");
        return false;
    }
    body += "grant_type=password&scope=read+write+delete&client_id=";
    if (!form_encode_append(body, config_.client_id)) return false;
    body += "&client_secret=";
    if (!form_encode_append(body, config_.client_secret)) return false;

    ExportHttpResponse response;
    if (!with_reconnect(false, [&] {
            return http_.request("POST", "/oauth/token", body.c_str(),
                                 "application/x-www-form-urlencoded", nullptr,
                                 response, operation);
        })) {
        // The authorized request has not been submitted.
        http_.clear_drop();
        return false;
    }
    return parse_token(response);
}

bool SleepHqClient::parse_token(const ExportHttpResponse &response) {
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, response.body.c_str());
    if (err) {
        set_error(err == DeserializationError::NoMemory ? "token_alloc_failed" : "token_json_parse");
        return false;
    }

    const char *token = doc["access_token"] | "";
    if (!token[0]) {
        set_error("token_missing");
        return false;
    }
    access_token_.clear();
    if (!access_token_.reserve(SLEEPHQ_TOKEN_RESERVE) ||
        !access_token_.append(token)) {
        set_error("token_alloc_failed");
        return false;
    }
    return true;
}

bool SleepHqClient::parse_uint32_field(const char *text, uint32_t &out) {
    return parse_uint32_decimal(text, out);
}

bool SleepHqClient::resolve_team_id(
    uint32_t &team_id,
    const BackgroundOperationControl *operation) {
    if (config_.team_id[0]) {
        uint32_t selected = 0;
        if (!parse_uint32_field(config_.team_id, selected) || !selected) {
            set_error("team_id_invalid");
            return false;
        }

        // A configured ID says nothing about account access. A successful
        // team-scoped request is sufficient even for an empty account.
        size_t count = 0;
        bool more = false;
        if (!list_team_machines(selected, 1, 1,
                                [](void *, const SleepHqMachine &) { return true; },
                                nullptr, count, more, operation)) {
            return false;
        }

        team_id = selected;
        return true;
    }

    ExportHttpResponse response;
    if (!request("GET", "/api/v1/me", nullptr, nullptr, response,
                 nullptr, nullptr, operation)) {
        return false;
    }
    return parse_team_id(response, team_id);
}

bool SleepHqClient::parse_team_id(const ExportHttpResponse &response,
                                  uint32_t &team_id) {
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, response.body.c_str());
    if (err) {
        set_error("team_json_parse");
        return false;
    }

    JsonVariantConst v =
        doc["data"]["relationships"]["current_team"]["data"]["id"];
    if (json_variant_to_uint32(v, team_id)) return true;
    v = doc["data"]["attributes"]["current_team_id"];
    if (json_variant_to_uint32(v, team_id)) return true;
    v = doc["data"]["current_team_id"];
    if (json_variant_to_uint32(v, team_id)) return true;
    v = doc["current_team_id"];
    if (json_variant_to_uint32(v, team_id)) return true;

    set_error("team_id_missing");
    return false;
}

bool SleepHqClient::resolve_oximetry_device(const BackgroundOperationControl *operation) {
    if (oximetry_device_id_) return true;

    constexpr unsigned page_size = 20;
    uint32_t ring_id = 0;
    for (unsigned page = 1; ; ++page) {
        char path[72];
        snprintf(path, sizeof(path), "/api/v1/devices?page=%u&per_page=%u", page, page_size);

        ExportHttpResponse response;
        if (!request("GET", path, nullptr, nullptr, response,
                     nullptr, nullptr, operation)) return false;

        size_t count = 0;
        char error[AC_SLEEPHQ_ERROR_MAX] = {};
        if (!sleephq_parse_devices_page(response.body.c_str(), ring_id, count,
                                        error, sizeof(error))) {
            set_error(error);
            return false;
        }

        if (count < page_size) break;
    }

    if (!ring_id) {
        set_error("oximetry_device_missing");
        return false;
    }
    oximetry_device_id_ = ring_id;
    return true;
}

bool SleepHqClient::create_import(
    uint32_t team_id,
    const char *mask_id,
    SleepHqImportInfo &out,
    const BackgroundOperationControl *operation, bool oximetry) {
    char ring_id[16];
    const char *device = config_.device_id;
    if (oximetry) {
        if (!resolve_oximetry_device(operation)) return false;
        snprintf(ring_id, sizeof(ring_id), "%lu", static_cast<unsigned long>(oximetry_device_id_));
        device = ring_id;
    }

    char path[64];
    snprintf(path, sizeof(path), "/api/v1/teams/%lu/imports",
             static_cast<unsigned long>(team_id));

    LargeTextBuffer body;
    if (!body.reserve(SLEEPHQ_CREATE_IMPORT_BODY_RESERVE)) {
        set_error("request_alloc_failed");
        return false;
    }
    body += "programatic=true";
    if (device[0]) {
        body += "&device_id=";
        if (!form_encode_append(body, device)) return false;
    }
    if (mask_id && mask_id[0]) {
        body += "&mask_id=";
        if (!form_encode_append(body, mask_id)) return false;
    }

    ExportHttpResponse response;
    if (!request("POST", path, body.c_str(),
                 "application/x-www-form-urlencoded", response,
                 nullptr, nullptr, operation)) {
        return false;
    }
    return parse_import(response, out);
}

bool SleepHqClient::list_masks(
    uint32_t team_id, SleepHqMaskList &masks,
    const BackgroundOperationControl *operation) {
    masks.clear();
    for (uint32_t page = 1; ; ++page) {
        char path[96];
        snprintf(path, sizeof(path),
                 "/api/v1/teams/%lu/masks?page=%lu&per_page=20",
                 static_cast<unsigned long>(team_id),
                 static_cast<unsigned long>(page));

        ExportHttpResponse response;
        if (!request("GET", path, nullptr, nullptr, response,
                     nullptr, nullptr, operation)) {
            return false;
        }

        const size_t before = masks.size();
        char error[AC_SLEEPHQ_ERROR_MAX] = {};
        if (!sleephq_parse_mask_list_json(response.body.c_str(), masks,
                                         error, sizeof(error))) {
            set_error(error);
            return false;
        }
        if (masks.size() - before < 20) return true;
    }
}

bool SleepHqClient::attach_file(const SleepHqAttachRequest &attach,
                                SleepHqUploadResult &out,
                                const BackgroundOperationControl *operation) {
    out = SleepHqUploadResult{};
    if (!attach.import_id || !attach.name || !attach.name[0] ||
        !attach.path || !attach.path[0] || !attach.content_hash ||
        strlen(attach.content_hash) != 32) {
        set_error("bad_attach_request");
        return false;
    }

    char api_path[64];
    snprintf(api_path, sizeof(api_path), "/api/v1/imports/%lu/files",
             static_cast<unsigned long>(attach.import_id));
    char boundary[40];
    snprintf(boundary, sizeof(boundary), "----AirCANnect%08lx",
             static_cast<unsigned long>(millis()));

    LargeTextBuffer body;
    if (!body.reserve(512)) {
        set_error("request_alloc_failed");
        return false;
    }
    char part[256];
    int len = snprintf(part, sizeof(part),
                       "--%s\r\n"
                       "Content-Disposition: form-data; name=\"name\"\r\n\r\n"
                       "%s\r\n",
                       boundary, attach.name);
    if (len <= 0 || static_cast<size_t>(len) >= sizeof(part)) {
        set_error("multipart_size_failed");
        return false;
    }
    body += part;
    len = snprintf(part, sizeof(part),
                   "--%s\r\n"
                   "Content-Disposition: form-data; name=\"path\"\r\n\r\n"
                   "%s\r\n",
                   boundary, attach.path);
    if (len <= 0 || static_cast<size_t>(len) >= sizeof(part)) {
        set_error("multipart_size_failed");
        return false;
    }
    body += part;
    len = snprintf(part, sizeof(part),
                   "--%s\r\n"
                   "Content-Disposition: form-data; name=\"content_hash\"\r\n"
                   "\r\n%s\r\n--%s--\r\n",
                   boundary, attach.content_hash, boundary);
    if (len <= 0 || static_cast<size_t>(len) >= sizeof(part)) {
        set_error("multipart_size_failed");
        return false;
    }
    body += part;

    char content_type[96];
    len = snprintf(content_type, sizeof(content_type),
                   "multipart/form-data; boundary=%s", boundary);
    if (len <= 0 || static_cast<size_t>(len) >= sizeof(content_type)) {
        set_error("multipart_size_failed");
        return false;
    }
    ExportHttpResponse response;
    const bool request_ok = request("POST", api_path, body.c_str(),
                                    content_type, response,
                                    nullptr, nullptr, operation);
    if (!request_ok) {
        disconnect();
        return false;
    }
    copy_cstr(out.content_hash, sizeof(out.content_hash),
              attach.content_hash);
    out.bytes = 0;
    out.attached = true;
    return true;
}

bool SleepHqClient::upload_file(const SleepHqUploadRequest &request,
                                SleepHqUploadResult &out) {
    if (access_token_.length() == 0 && !authenticate(request.operation)) {
        return false;
    }

    out = {};
    if (!request.import_id || !request.path || !request.path[0]) {
        set_error("bad_upload_request");
        return false;
    }

    char api_path[64];
    snprintf(api_path, sizeof(api_path), "/api/v1/imports/%lu/files",
             static_cast<unsigned long>(request.import_id));

    ExportHttpResponse response;
    auto upload = [&] {
        return http_.upload_file(api_path, access_token_.c_str(), request, out, response);
    };
    if (with_reconnect(false, upload)) return true;
    if (response.status != 401) return false;

    access_token_.clear();
    disconnect();
    if (!request.reset || !request.reset(request.ctx) ||
        !authenticate(request.operation)) {
        return false;
    }
    return with_reconnect(false, upload);
}

bool SleepHqClient::list_processed_day_files(uint32_t team_id,
                                             const char *day_path,
                                             uint32_t page,
                                             uint32_t per_page,
                                             SleepHqRemoteFileCallback callback,
                                             void *ctx,
                                             size_t &count,
                                             bool &has_more,
                                             const BackgroundOperationControl *operation) {
    count = 0;
    has_more = false;
    if (!team_id || !day_path || !*day_path) {
        set_error("bad_file_list_request");
        return false;
    }

    LargeTextBuffer path;
    if (!path.reserve(AC_STORAGE_PATH_MAX * 3 + 128)) {
        set_error("file_list_path_alloc");
        return false;
    }

    char prefix[64];
    const int prefix_size = snprintf(
        prefix, sizeof(prefix), "/api/v1/teams/%lu/files?processed=true&path=",
        static_cast<unsigned long>(team_id));
    if (prefix_size <= 0 || static_cast<size_t>(prefix_size) >= sizeof(prefix)) {
        set_error("bad_file_list_request");
        return false;
    }
    if (!path.append(prefix, static_cast<size_t>(prefix_size))) {
        set_error("file_list_path_alloc");
        return false;
    }

    const UrlEncodeResult encoded =
        append_url_encoded_component(path, day_path);
    if (encoded != UrlEncodeResult::Success) {
        set_error(encoded == UrlEncodeResult::Invalid
                      ? "bad_file_list_request"
                      : "file_list_path_alloc");
        return false;
    }

    char pagination[48];
    const int pagination_size = snprintf(
        pagination, sizeof(pagination), "&page=%lu&per_page=%lu",
        static_cast<unsigned long>(page ? page : 1),
        static_cast<unsigned long>(per_page));
    if (pagination_size <= 0 ||
        static_cast<size_t>(pagination_size) >= sizeof(pagination)) {
        set_error("bad_file_list_request");
        return false;
    }
    if (!path.append(pagination, static_cast<size_t>(pagination_size))) {
        set_error("file_list_path_alloc");
        return false;
    }

    return list_files(path.c_str(), per_page, callback, ctx, count, has_more,
                      operation);
}

bool SleepHqClient::list_import_files(
    uint32_t import_id,
    uint32_t page,
    uint32_t per_page,
    SleepHqRemoteFileCallback callback,
    void *ctx,
    size_t &count,
    bool &has_more,
    const BackgroundOperationControl *operation) {
    count = 0;
    has_more = false;
    if (!import_id) {
        set_error("bad_file_list_request");
        return false;
    }

    char path[80];
    const int path_size = snprintf(
        path, sizeof(path), "/api/v1/imports/%lu/files?page=%lu&per_page=%lu",
        static_cast<unsigned long>(import_id),
        static_cast<unsigned long>(page ? page : 1),
        static_cast<unsigned long>(per_page));
    if (path_size <= 0 || static_cast<size_t>(path_size) >= sizeof(path)) {
        set_error("bad_file_list_request");
        return false;
    }
    return list_files(path, per_page, callback, ctx, count, has_more,
                      operation);
}

bool SleepHqClient::list_files(
    const char *path,
    uint32_t per_page,
    SleepHqRemoteFileCallback callback,
    void *ctx,
    size_t &count,
    bool &has_more,
    const BackgroundOperationControl *operation) {
    count = 0;
    has_more = false;
    if (!path || !callback || per_page == 0 || per_page > 100) {
        set_error("bad_file_list_request");
        return false;
    }

    SleepHqRemoteFileListStreamParser parser;
    if (!parser.begin(per_page, callback, ctx)) {
        set_error("bad_file_list_request");
        return false;
    }
    auto feed_parser = [](void *parser_ctx, const uint8_t *data,
                          size_t size) -> bool {
        SleepHqRemoteFileListStreamParser *stream_parser =
            static_cast<SleepHqRemoteFileListStreamParser *>(parser_ctx);
        return stream_parser && stream_parser->feed(data, size);
    };

    ExportHttpResponse response;
    if (!request("GET", path, nullptr, nullptr, response,
                 feed_parser, &parser, operation)) {
        char parser_error[AC_SLEEPHQ_ERROR_MAX] = {};
        size_t ignored_count = 0;
        bool ignored_has_more = false;
        if (!parser.finish(ignored_count, ignored_has_more,
                           parser_error, sizeof(parser_error)) &&
            parser_error[0] &&
            strcmp(last_error(), "response_body_callback_failed") == 0) {
            set_error(parser_error);
        }
        return false;
    }
    char error[AC_SLEEPHQ_ERROR_MAX] = {};
    if (!parser.finish(count, has_more, error, sizeof(error))) {
        set_error(error);
        return false;
    }
    return true;
}

bool SleepHqClient::list_team_machines(uint32_t team_id,
                                       uint32_t page,
                                       uint32_t per_page,
                                       SleepHqMachineCallback callback,
                                       void *ctx,
                                       size_t &count,
                                       bool &has_more,
                                       const BackgroundOperationControl *operation) {
    count = 0;
    has_more = false;
    if (!team_id || !callback || per_page == 0 || per_page > 100) {
        set_error("bad_machine_list_request");
        return false;
    }
    char path[104];
    snprintf(path, sizeof(path),
             "/api/v1/teams/%lu/machines?page=%lu&per_page=%lu",
             static_cast<unsigned long>(team_id),
             static_cast<unsigned long>(page ? page : 1),
             static_cast<unsigned long>(per_page));
    ExportHttpResponse response;
    if (!request("GET", path, nullptr, nullptr, response,
                 nullptr, nullptr, operation)) {
        return false;
    }
    return parse_machine_list(response, per_page, callback, ctx,
                              count, has_more);
}

bool SleepHqClient::get_machine_date(uint32_t machine_id,
                                     const char *date,
                                     SleepHqMachineDate &out,
                                     const BackgroundOperationControl *operation) {
    out = SleepHqMachineDate();
    if (!machine_id || !date || strlen(date) != 10) {
        set_error("bad_machine_date_request");
        return false;
    }
    char path[80];
    snprintf(path, sizeof(path),
             "/api/v1/machines/%lu/machine_dates/%s",
             static_cast<unsigned long>(machine_id),
             date);
    ExportHttpResponse response;
    if (!request("GET", path, nullptr, nullptr, response,
                 nullptr, nullptr, operation)) {
        return false;
    }
    return parse_machine_date(response, out);
}

bool SleepHqClient::process_import(uint32_t import_id,
                                   SleepHqImportInfo *out,
                                   const BackgroundOperationControl *operation) {
    char path[64];
    snprintf(path, sizeof(path), "/api/v1/imports/%lu/process_files",
             static_cast<unsigned long>(import_id));
    ExportHttpResponse response;
    if (!request("POST", path, nullptr, nullptr, response,
                 nullptr, nullptr, operation)) {
        return false;
    }
    if (!out) return true;
    return parse_import(response, *out);
}

bool SleepHqClient::get_import(
    uint32_t import_id,
    SleepHqImportInfo &out,
    const BackgroundOperationControl *operation) {
    char path[48];
    snprintf(path, sizeof(path), "/api/v1/imports/%lu",
             static_cast<unsigned long>(import_id));
    ExportHttpResponse response;
    if (!request("GET", path, nullptr, nullptr, response,
                 nullptr, nullptr, operation)) {
        return false;
    }
    if (!parse_import(response, out)) return false;
    if (out.id == import_id) return true;
    set_error("import_id_mismatch");
    return false;
}

bool SleepHqClient::parse_machine_list(const ExportHttpResponse &response,
                                       uint32_t per_page,
                                       SleepHqMachineCallback callback,
                                       void *ctx,
                                       size_t &count,
                                       bool &has_more) {
    char error[AC_SLEEPHQ_ERROR_MAX] = {};
    const bool ok = sleephq_parse_machine_list_json(response.body.c_str(),
                                                    per_page,
                                                    callback,
                                                    ctx,
                                                    count,
                                                    has_more,
                                                    error,
                                                    sizeof(error));
    if (!ok) set_error(error);
    return ok;
}

bool SleepHqClient::parse_machine_date(const ExportHttpResponse &response,
                                       SleepHqMachineDate &out) {
    char error[AC_SLEEPHQ_ERROR_MAX] = {};
    const bool ok = sleephq_parse_machine_date_json(response.body.c_str(),
                                                   out,
                                                   error,
                                                   sizeof(error));
    if (!ok) set_error(error);
    return ok;
}

bool SleepHqClient::parse_import(const ExportHttpResponse &response,
                                 SleepHqImportInfo &out) {
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, response.body.c_str());
    if (err) {
        set_error("import_json_parse");
        return false;
    }

    out = SleepHqImportInfo{};
    JsonVariantConst id = doc["data"]["id"];
    if (!json_variant_to_uint32(id, out.id)) {
        set_error("import_id_missing");
        return false;
    }
    copy_cstr(out.status, sizeof(out.status),
              json_string_or_empty(doc["data"]["attributes"]["status"]));
    try {
        out.failed_reason = json_string_or_empty(doc["data"]["attributes"]["failed_reason"]);
    } catch (const std::bad_alloc &) {
        set_error("import_reason_alloc_failed");
        return false;
    }

    JsonObjectConst attributes =
        doc["data"]["attributes"].as<JsonObjectConst>();
    JsonVariantConst processed_at = attributes["processed_at"];
    const bool unprocessed = processed_at.is<JsonVariantConst>() && processed_at.isNull();
    out.accepts_files = unprocessed && !strcasecmp(out.status, "uploading");
    out.idle = out.accepts_files || (unprocessed &&
        (!strcasecmp(out.status, "created") || !strcasecmp(out.status, "new") ||
         !strcasecmp(out.status, "ready") || !strcasecmp(out.status, "uploaded")));

    set_error("");
    return true;
}

}  // namespace aircannect
