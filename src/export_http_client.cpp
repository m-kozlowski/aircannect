#include "export_http_client.h"

#include <algorithm>
#include <errno.h>
#include <esp_rom_md5.h>
#include <esp_tls_errors.h>
#include <limits.h>
#include <memory>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "calendar_utils.h"
#include "debug_log.h"
#include "hex_util.h"
#include "log_field.h"
#include "memory_manager.h"
#include "string_util.h"
#include "tls_memory.h"

namespace aircannect {
namespace {

static constexpr uint32_t CONNECT_TIMEOUT_MS = 10000;
static constexpr uint32_t READ_WAIT_MS = 500;
static constexpr uint32_t HTTP_TIMEOUT_MS = 15000;
static constexpr size_t READ_CHUNK = 384;
static constexpr size_t WRITE_CHUNK = 4096;
static constexpr size_t UPLOAD_CHUNK = WRITE_CHUNK;
static constexpr uint32_t UPLOAD_PROGRESS_INTERVAL_MS = 60000;
static constexpr size_t RESPONSE_BODY_INITIAL_RESERVE = 512;

// The cloud exporters currently chain to GTS Root R4. Fail closed if that changes.
static const char *GTS_ROOT_R4_CA =
    "-----BEGIN CERTIFICATE-----\n"
    "MIICCTCCAY6gAwIBAgINAgPlwGjvYxqccpBQUjAKBggqhkjOPQQDAzBHMQswCQYD\n"
    "VQQGEwJVUzEiMCAGA1UEChMZR29vZ2xlIFRydXN0IFNlcnZpY2VzIExMQzEUMBIG\n"
    "A1UEAxMLR1RTIFJvb3QgUjQwHhcNMTYwNjIyMDAwMDAwWhcNMzYwNjIyMDAwMDAw\n"
    "WjBHMQswCQYDVQQGEwJVUzEiMCAGA1UEChMZR29vZ2xlIFRydXN0IFNlcnZpY2Vz\n"
    "IExMQzEUMBIGA1UEAxMLR1RTIFJvb3QgUjQwdjAQBgcqhkjOPQIBBgUrgQQAIgNi\n"
    "AATzdHOnaItgrkO4NcWBMHtLSZ37wWHO5t5GvWvVYRg1rkDdc/eJkTBa6zzuhXyi\n"
    "QHY7qca4R9gq55KRanPpsXI5nymfopjTX15YhmUPoYRlBtHci8nHc8iMai/lxKvR\n"
    "HYqjQjBAMA4GA1UdDwEB/wQEAwIBhjAPBgNVHRMBAf8EBTADAQH/MB0GA1UdDgQW\n"
    "BBSATNbrdP9JNqPV2Py1PsVq8JQdjDAKBggqhkjOPQQDAwNpADBmAjEA6ED/g94D\n"
    "9J+uHXqnLrmvT/aDHQ4thQEd0dlq7A/Cr8deVl5c1RxYIigL9zC2L7F8AjEA8GE8\n"
    "p/SgguMh1YQdc4acLa/KNJvxn7kjNuK8YAOdgLOaVsjh4rsUecrNIdSUtUlD\n"
    "-----END CERTIFICATE-----\n";

uint64_t parse_retry_after(const char *header) {
    header += strspn(header, " \t");
    size_t size = strlen(header);
    while (size && (header[size - 1] == ' ' || header[size - 1] == '\t')) --size;
    char value[32];
    if (!size || size >= sizeof(value)) return 0;
    memcpy(value, header, size);
    value[size] = 0;

    uint32_t delay;
    int64_t seconds;
    if (parse_uint32_decimal(value, delay)) {
        seconds = delay;
    } else {
        struct tm date{};
        const char *end = strptime(value, "%a, %d %b %Y %H:%M:%S GMT", &date);
        if (!end || *end) return 0;

        const int year = date.tm_year + 1900, month = date.tm_mon + 1;
        if (date.tm_mday > calendar_days_in_month(year, month)) return 0;
        const int64_t due = calendar_days_from_civil(year, month, date.tm_mday) * 86400 +
                            date.tm_hour * 3600 + date.tm_min * 60 + date.tm_sec;
        seconds = due - time(nullptr);
    }

    return seconds > 0 ? uint64_t(seconds) * 1000 : 1000;
}

}  // namespace

ExportHttpClient::~ExportHttpClient() {
    disconnect();
}

void ExportHttpClient::set_error(const char *error) {
    drop_ = Drop::None;
    retry_after_ms_ = 0;
    copy_cstr(last_error_, sizeof(last_error_), error ? error : "");
}

void ExportHttpClient::disconnect() {
    operation_ = nullptr;
    if (client_) {
        esp_http_client_cleanup(client_);
        client_ = nullptr;
    }
    header_capacity_ = 0;
#if AC_STACK_PROFILE_ENABLED
    tls_measurement_.stop();
#endif
}

bool ExportHttpClient::tls_heap_available() {
    const TlsMemoryAdmission admission = TlsMemory::admission();
    if (admission.available) return true;

    set_error("tls_heap_guard");
    Log::logf(CAT_EXPORT, LOG_WARN,
              "[%s] TLS heap guard free=%u max_alloc=%u min_free=%u "
              "min_max_alloc=%u psram_tls=%u\n", tag_,
              static_cast<unsigned>(admission.internal_free),
              static_cast<unsigned>(admission.internal_largest),
              static_cast<unsigned>(admission.minimum_free),
              static_cast<unsigned>(admission.minimum_largest),
              admission.psram_allocator ? 1u : 0u);
    return false;
}

bool ExportHttpClient::operation_allows(
    const BackgroundOperationControl *operation, const char *stage) {
    if (!operation) return true;

    const uint32_t now_ms = millis();
    const BackgroundOperationStop reason = operation->stop_reason(now_ms);
    if (reason == BackgroundOperationStop::None) return true;

    if (reason == BackgroundOperationStop::Deadline &&
        strcmp(last_error_, "operation_timeout") != 0) {
        Log::logf(CAT_EXPORT, LOG_WARN,
                  "[%s] timeout stage=%s operation_ms=%lu limit_ms=%lu\n", tag_,
                  stage, static_cast<unsigned long>(now_ms - operation->started_ms),
                  static_cast<unsigned long>(operation->timeout_ms));
    }

    set_error(background_operation_stop_error(reason));
    return false;
}

#if AC_STACK_PROFILE_ENABLED
void ExportHttpClient::trace_http(const char *stage) const {
    Log::logf(CAT_EXPORT, LOG_INFO,
              "[%s] HTTP stage=%s elapsed_ms=%lu\n", tag_, stage,
              static_cast<unsigned long>(millis() - request_started_ms_));
}
#endif

esp_err_t ExportHttpClient::http_event(esp_http_client_event_t *event) {
    auto *self = static_cast<ExportHttpClient *>(event->user_data);
    if (!self) return ESP_OK;

    // IDF can establish a new connection on an existing handle.
    if (event->event_id == HTTP_EVENT_ON_CONNECTED) self->reused_transport_ = false;

    if (event->event_id == HTTP_EVENT_ON_HEADER && event->header_key && event->header_value) {
        const char *value = event->header_value;
        if (!strcasecmp(event->header_key, "Retry-After")) {
            self->retry_after_ms_ = parse_retry_after(value);
        } else if (!strcasecmp(event->header_key, "Content-Type")) {
            // Exclude parameters and control characters from the log.
            value += strspn(value, " \t");
            const size_t size = std::min(sizeof(self->media_type_) - 1,
                strspn(value, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$&^_.+-/"));
            memcpy(self->media_type_, value, size);
            self->media_type_[size] = 0;
        }
    }

    // IDF may receive part of the body while fetching headers, before read().
    if (event->event_id == HTTP_EVENT_ON_DATA && event->data_len > 0) {
        self->received_ += event->data_len;
    }

#if AC_STACK_PROFILE_ENABLED
    switch (event->event_id) {
        case HTTP_EVENT_ON_CONNECTED: self->trace_http("connected"); break;
        case HTTP_EVENT_HEADERS_SENT: self->trace_http("headers_sent"); break;
        case HTTP_EVENT_ON_HEADER:
            if (!self->header_seen_) self->trace_http("first_header");
            self->header_seen_ = true;
            break;
        case HTTP_EVENT_ON_DATA:
            if (!self->data_seen_ && event->data_len > 0) {
                self->trace_http("first_data");
                self->data_seen_ = true;
            }
            break;
        default: break;
    }
#endif

    if (event->event_id == HTTP_EVENT_ON_CONNECTED ||
        event->event_id == HTTP_EVENT_ON_HEADER ||
        event->event_id == HTTP_EVENT_ON_DATA) {
        const char *stage = event->event_id == HTTP_EVENT_ON_CONNECTED
            ? "connected" : event->event_id == HTTP_EVENT_ON_HEADER
            ? "headers" : "body";

        if (!self->operation_allows(self->operation_, stage)) {
            // IDF ignores callback errors during synchronous reads.
            esp_http_client_close(event->client);
            return ESP_FAIL;
        }
    }

    return ESP_OK;
}

bool ExportHttpClient::open_request(
    const char *method,
    const char *path,
    const char *content_type,
    const char *bearer,
    uint64_t content_length,
    const BackgroundOperationControl *operation) {
    received_ = 0;
    media_type_[0] = 0;

    // The client builds these paths, including the day filter and page number.
    // Credentials travel only in headers and bodies.
    if (!path) path = "/";
    snprintf(last_request_, sizeof(last_request_), "%s %s", method, path);

    if (!operation_allows(operation, "prepare")) {
        disconnect();
        return false;
    }
    if (bearer && strpbrk(bearer, "\r\n")) {
        set_error("invalid_bearer");
        return false;
    }
    if (content_length > INT_MAX) {
        set_error("request_too_large");
        return false;
    }

    char url[192];
    const int length = snprintf(url, sizeof(url), "https://%s%s",
                                host_, path);
    if (length < 0 || static_cast<size_t>(length) >= sizeof(url)) {
        set_error("request_url_too_long");
        return false;
    }

#if AC_STACK_PROFILE_ENABLED
    request_started_ms_ = millis();
    header_seen_ = data_seen_ = false;
    Log::logf(CAT_EXPORT, LOG_INFO, "[%s] HTTP begin request=%s\n", tag_, last_request_);
#endif

    // IDF must fit each complete header in its transmit buffer.
    const size_t header_capacity = std::max<size_t>(
        512, bearer ? strlen(bearer) + 32 : 0);
    if (client_ && header_capacity > header_capacity_) disconnect();

    reused_transport_ = client_ != nullptr;
    if (!client_) {
        if (!tls_heap_available()) return false;

#if AC_STACK_PROFILE_ENABLED
        tls_measurement_.start(tag_);
#endif

        esp_http_client_config_t config = {};
        config.url = url;
        config.cert_pem = GTS_ROOT_R4_CA;
        config.user_agent = "AirCANnect";
        config.timeout_ms = CONNECT_TIMEOUT_MS;
        config.buffer_size = 512;
        config.buffer_size_tx = header_capacity;
        config.disable_auto_redirect = true;
        config.max_authorization_retries = -1;
        config.event_handler = http_event;
        config.user_data = this;
        client_ = esp_http_client_init(&config);
        if (!client_) {
            set_error("http_client_alloc_failed");
            disconnect();
            return false;
        }
        header_capacity_ = header_capacity;
    }

    operation_ = operation;
    LargeTextBuffer authorization;
    if (bearer && *bearer) {
        if (!authorization.append("Bearer ") ||
            !authorization.append(bearer)) {
            set_error("request_header_alloc_failed");
            disconnect();
            return false;
        }
    }

    const esp_http_client_method_t http_method =
        method && strcmp(method, "POST") == 0 ? HTTP_METHOD_POST
                                             : HTTP_METHOD_GET;

    const esp_err_t auth_header = authorization.length()
        ? esp_http_client_set_header(client_, "Authorization",
                                     authorization.c_str())
        : esp_http_client_delete_header(client_, "Authorization");

    const bool prepared =
        esp_http_client_set_url(client_, url) == ESP_OK &&
        esp_http_client_set_method(client_, http_method) == ESP_OK &&
        esp_http_client_set_timeout_ms(client_, CONNECT_TIMEOUT_MS) == ESP_OK &&
        esp_http_client_set_header(client_, "Accept",
            "application/vnd.api+json, application/json") == ESP_OK &&
        esp_http_client_set_header(client_, "Accept-Encoding", "identity") == ESP_OK &&
        esp_http_client_set_header(client_, "Connection",
            "keep-alive") == ESP_OK &&
        esp_http_client_set_header(client_, "Content-Type",
            content_type ? content_type : "application/json") == ESP_OK &&
        (!version_header_ ||
         esp_http_client_set_header(client_, version_header_, version_) == ESP_OK) &&
        (auth_header == ESP_OK ||
         (!authorization.length() && auth_header == ESP_ERR_NOT_FOUND));

    if (!prepared) {
        set_error("request_header_failed");
        disconnect();
        return false;
    }

    const uint32_t connect_started_ms = millis();
    const esp_err_t opened =
        esp_http_client_open(client_, static_cast<int>(content_length));
    if (!operation_allows(operation, "open") || opened != ESP_OK || last_error_[0]) {
        if (!last_error_[0]) set_error("connect_failed");

        if (strcmp(last_error_, "preempted") != 0) {
            const int socket_error = esp_http_client_get_errno(client_);
            int tls_error = 0;
            int tls_flags = 0;
            const esp_err_t tls_result =
                esp_http_client_get_and_clear_last_tls_error(
                    client_, &tls_error, &tls_flags);

            // open() sends headers only. A bodyless POST may already
            // have reached the server when a header write fails.
            if (reused_transport_ && !strcmp(last_error_, "connect_failed")) {
                if (opened == ESP_ERR_HTTP_WRITE_DATA) {
                    drop_ = content_length ? Drop::BeforeBody : Drop::IncompleteReply;
                } else if (http_method == HTTP_METHOD_GET && opened == ESP_ERR_HTTP_CONNECT &&
                           socket_error == ECONNRESET && !tls_error && !tls_flags) {
                    drop_ = Drop::IncompleteReply;
                }
            }

            Log::logf(CAT_EXPORT, LOG_WARN,
                      "[%s] HTTP open failed method=%s path=%.*s error=%s\n", tag_,
                      method, int(strcspn(path, "?")), path, last_error_);
            Log::logf(CAT_EXPORT, LOG_WARN,
                      "[%s] connect failed esp=%s(0x%x) "
                      "errno=%d/%.32s tls=%s(0x%x) code=%d "
                      "verify=0x%x elapsed_ms=%u\n", tag_,
                      esp_err_to_name(opened), static_cast<unsigned>(opened),
                      socket_error,
                      socket_error ? strerror(socket_error) : "none",
                      esp_err_to_name(tls_result),
                      static_cast<unsigned>(tls_result), tls_error,
                      static_cast<unsigned>(tls_flags),
                      static_cast<unsigned>(millis() - connect_started_ms));
        }
        disconnect();
        return false;
    }

    esp_http_client_set_timeout_ms(client_, HTTP_TIMEOUT_MS);
    return true;
}

bool ExportHttpClient::write_all(
    const char *data,
    size_t len,
    const BackgroundOperationControl *operation) {
    return write_bytes(reinterpret_cast<const uint8_t *>(data), len,
                       operation);
}

bool ExportHttpClient::write_bytes(
    const uint8_t *data,
    size_t len,
    const BackgroundOperationControl *operation) {
    size_t offset = 0;
    while (offset < len) {
        if (!operation_allows(operation, "write")) return false;

        const size_t chunk = std::min(len - offset, WRITE_CHUNK);
        const int written = esp_http_client_write(
            client_, reinterpret_cast<const char *>(data + offset), chunk);
        if (!operation_allows(operation, "write")) return false;
        if (written <= 0) {
            // A failed IDF write may already have sent part of this chunk.
            set_error("write_failed");
            return false;
        }

        offset += static_cast<size_t>(written);
    }

    return true;
}

bool ExportHttpClient::request(
    const char *method, const char *path, const char *body,
    const char *content_type, const char *bearer, ExportHttpResponse &out,
    const BackgroundOperationControl *operation,
    ExportHttpBodyCallback body_callback, void *body_ctx) {
    out.status = 0;
    out.body.clear();
    set_error("");

    const size_t body_len = body ? strlen(body) : 0;
    if (!open_request(method, path, content_type, bearer, body_len, operation)) {
        return false;
    }
    if (body_len && !write_all(body, body_len, operation)) {
        disconnect();
        return false;
    }

#if AC_STACK_PROFILE_ENABLED
    trace_http("request_sent");
#endif

    return read_response(out, body_callback, body_ctx, operation);
}

bool ExportHttpClient::read_response(
    ExportHttpResponse &out, ExportHttpBodyCallback body_callback, void *body_ctx,
    const BackgroundOperationControl *operation) {
    esp_http_client_set_timeout_ms(client_, READ_WAIT_MS);
    uint32_t progress_ms = millis();
    int64_t content_length = -1;
    while (true) {
        if (!operation_allows(operation, "headers")) {
            disconnect();
            return false;
        }

        content_length = esp_http_client_fetch_headers(client_);
        if (!operation_allows(operation, "headers") || last_error_[0]) {
            disconnect();
            return false;
        }
        if (content_length >= 0) break;
        if (content_length != -ESP_ERR_HTTP_EAGAIN ||
            static_cast<uint32_t>(millis() - progress_ms) >=
                HTTP_TIMEOUT_MS) {
            set_error("response_header_failed");
            // Until headers are complete no body has reached the GET consumer.
            if (reused_transport_ && content_length == ESP_FAIL) {
                const int error = esp_http_client_get_errno(client_);
                const esp_err_t tls = esp_http_client_get_and_clear_last_tls_error(
                    client_, nullptr, nullptr);

                if (tls == ESP_ERR_ESP_TLS_TCP_CLOSED_FIN || error == ECONNRESET ||
                    error == ECONNABORTED || error == ENOTCONN)
                    drop_ = Drop::IncompleteReply;
            }

            disconnect();
            return false;
        }

        vTaskDelay(1);
    }

    out.status = esp_http_client_get_status_code(client_);
    const bool successful_status = out.status >= 200 && out.status < 300;
    const bool reject_after_headers = out.status == 413 || out.status == 429;

    // Only 413 can outlive a single millis() deadline. For 429 retain
    // the existing fallback to local backoff for unrepresentable delays.
    if (!reject_after_headers || (out.status == 429 && retry_after_ms_ > INT32_MAX)) {
        retry_after_ms_ = 0;
    }

    const auto http_error = [&] {
        snprintf(last_error_, sizeof(last_error_), "http_%d", out.status);
        disconnect();
        return false;
    };
    const auto reject = [&](const char *reason) {
        set_error(reason);
        disconnect();
        return false;
    };
    const auto oversized = [&] {
        // IDF returns zero for a chunked response or an unknown length.
        Log::logf(CAT_EXPORT, LOG_WARN,
                  "[%s] response_too_large status=%d type=%s length=%lld received=%lu limit=%u reused=%u\n",
                  tag_, out.status, media_type_[0] ? media_type_ : "-",
                  content_length ? static_cast<long long>(content_length) : -1LL,
                  static_cast<unsigned long>(received_), static_cast<unsigned>(out.body_limit),
                  static_cast<unsigned>(reused_transport_));

        return reject_after_headers ? http_error() : reject("response_too_large");
    };

    if (!body_callback && static_cast<uint64_t>(content_length) > out.body_limit) return oversized();
    if (reject_after_headers) return http_error();
    if (!body_callback && !out.body.reserve(RESPONSE_BODY_INITIAL_RESERVE)) {
        return reject("response_alloc_failed");
    }

    progress_ms = millis();
    uint8_t buf[READ_CHUNK];
    while (true) {
        if (!operation_allows(operation, "body")) {
            disconnect();
            return false;
        }

        // Drain bytes cached while fetching headers even if IDF reports
        // the message complete already.
        const int count = esp_http_client_read(
            client_, reinterpret_cast<char *>(buf), sizeof(buf));
        if (!operation_allows(operation, "body") || last_error_[0]) {
            disconnect();
            return false;
        }
        if (count > 0) {
            const size_t size = static_cast<size_t>(count);
            if (!body_callback) {
                if (size > out.body_limit - out.body.length()) return oversized();
                if (!out.body.append(reinterpret_cast<const char *>(buf), size)) {
                    return reject("response_alloc_failed");
                }
            } else if (successful_status && !body_callback(body_ctx, buf, size)) {
                return reject("response_body_callback_failed");
            }

            progress_ms = millis();
            continue;
        }
        if (count == 0 && esp_http_client_is_complete_data_received(client_)) {
            break;
        }
        if ((count < 0 && count != -ESP_ERR_HTTP_EAGAIN) ||
            static_cast<uint32_t>(millis() - progress_ms) >=
                HTTP_TIMEOUT_MS) {
            set_error("response_incomplete");
            disconnect();
            return false;
        }

        vTaskDelay(1);
    }

    operation_ = nullptr;
#if AC_STACK_PROFILE_ENABLED
    trace_http("response_complete");
#endif

    if (!successful_status) return http_error();
    if (!esp_http_client_is_persistent_connection(client_)) disconnect();

    return true;
}

bool ExportHttpClient::write_file(
    const char *api_path, const ExportUpload &request, uint8_t *buffer,
    bool include_hash, ExportUploadResult &out) {
    const bool hash_precomputed =
        request.content_hash && strlen(request.content_hash) == 32;
    md5_context_t md5;
    if (include_hash && !hash_precomputed) esp_rom_md5_init(&md5);
    uint64_t sent = 0;
    char file_label[24];
    snprintf(file_label, sizeof(file_label), "[%s] file", tag_);
    const uint32_t upload_started_ms = millis();
    uint32_t next_progress_ms =
        upload_started_ms + UPLOAD_PROGRESS_INTERVAL_MS;
    while (sent < request.size) {
        if (!operation_allows(request.operation, "upload_read")) {
            return false;
        }
        const uint64_t remaining = request.size - sent;
        const size_t wanted =
            remaining > UPLOAD_CHUNK
                ? UPLOAD_CHUNK
                : static_cast<size_t>(remaining);
        size_t read = 0;
        if (!request.read(request.ctx, buffer, wanted, read) ||
            read != wanted) {
            set_error("local_read_short");
            return false;
        }
        if (include_hash && !hash_precomputed) esp_rom_md5_update(&md5, buffer, read);
        if (!write_bytes(buffer, read, request.operation)) {
            return false;
        }
        sent += read;
        out.bytes += read;

        const uint32_t now_ms = millis();
        if (static_cast<int32_t>(now_ms - next_progress_ms) >= 0) {
            Log::logf(CAT_EXPORT, LOG_INFO,
                      "[%s] upload progress request=%s bytes=%llu/%llu "
                      "elapsed_ms=%lu\n", tag_,
                      api_path,
                      static_cast<unsigned long long>(sent),
                      static_cast<unsigned long long>(request.size),
                      static_cast<unsigned long>(now_ms - upload_started_ms));
            Log::field(CAT_EXPORT, LOG_INFO, file_label, request.name);
            next_progress_ms = now_ms + UPLOAD_PROGRESS_INTERVAL_MS;
        }
        taskYIELD();
    }
    if (!include_hash) return true;

    if (hash_precomputed) {
        copy_cstr(out.content_hash, sizeof(out.content_hash),
                  request.content_hash);
    } else {
        esp_rom_md5_update(&md5,
                           reinterpret_cast<const uint8_t *>(request.name),
                           strlen(request.name));
        uint8_t digest[16];
        esp_rom_md5_final(digest, &md5);
        (void)hex_encode(digest, sizeof(digest), out.content_hash,
                         sizeof(out.content_hash), HexCase::Lower);
    }

    return true;
}

bool ExportHttpClient::upload_file(
    const char *api_path, const char *bearer, const ExportUpload &request,
    ExportUploadResult &out, ExportHttpResponse &response) {
    auto part = request;
    const auto files = ExportUploadFiles::single(part);
    return multipart(api_path, bearer, files, true, request.operation, out, response);
}

bool ExportHttpClient::upload_files(
    const char *api_path, const char *bearer, const ExportUploadFiles &files,
    ExportUploadResult &out, ExportHttpResponse &response,
    const BackgroundOperationControl &operation) {
    return multipart(api_path, bearer, files, false, &operation, out, response);
}

bool ExportHttpClient::multipart(
    const char *api_path, const char *bearer, const ExportUploadFiles &files,
    bool include_metadata, const BackgroundOperationControl *operation,
    ExportUploadResult &out, ExportHttpResponse &response) {
    out = {};
    response.status = 0;
    response.body.clear();
    set_error("");
    if (!files.count || !files.describe) {
        set_error("bad_upload_request");
        return false;
    }

    char boundary[40];
    snprintf(boundary, sizeof(boundary), "----AirCANnect%08lx",
             static_cast<unsigned long>(millis()));
    uint64_t length = 0;

    // Use the same framing to compute Content-Length and to send the request.
    auto body = [&](uint8_t *buffer) {
        auto emit = [&](const char *format, auto... args) {
            char header[384];
            const int n = snprintf(header, sizeof(header), format, args...);
            if (n < 0 || size_t(n) >= sizeof(header)) {
                set_error("multipart_size_failed");
                return false;
            }
            if (buffer) return write_all(header, n, operation);
            length += n;
            return true;
        };

        for (size_t i = 0; i < files.count; ++i) {
            ExportUpload file;
            if (!files.describe(files.ctx, i, file) || !file.name || !*file.name ||
                !file.read || strpbrk(file.name, "\r\n\"") || (include_metadata && !file.path)) {
                set_error("bad_upload_request");
                return false;
            }
            file.operation = operation;
            if (file.size > INT_MAX) {
                set_error("request_too_large");
                return false;
            }

            static constexpr char field[] =
                "--%s\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n%s\r\n";
            if (include_metadata && (!emit(field, boundary, "name", file.name) ||
                                     !emit(field, boundary, "path", file.path))) return false;

            if (!emit("--%s\r\nContent-Disposition: form-data; name=\"%s\"; filename=\"%s\"\r\n"
                      "Content-Type: application/octet-stream\r\n\r\n",
                      boundary, include_metadata ? "file" : "files", file.name)) return false;

            if (!buffer) length += file.size;
            else if (!write_file(api_path, file, buffer, include_metadata, out)) return false;
            if (!emit("%s", "\r\n")) return false;

            if (include_metadata &&
                !emit(field, boundary, "content_hash",
                      buffer ? out.content_hash : "00000000000000000000000000000000")) return false;
        }
        return emit("--%s--\r\n", boundary);
    };

    if (!body(nullptr)) return false;

    std::unique_ptr<uint8_t, decltype(&Memory::free)> buffer(
        static_cast<uint8_t *>(Memory::alloc_large(UPLOAD_CHUNK, false)), Memory::free);
    if (!buffer) {
        set_error("upload_buffer_alloc");
        return false;
    }

    char content_type[96];
    snprintf(content_type, sizeof(content_type), "multipart/form-data; boundary=%s", boundary);
    if (!open_request("POST", api_path, content_type, bearer, length, operation)) return false;

    const uint32_t started = millis();
    if (!body(buffer.get())) {
        disconnect();
        return false;
    }
    buffer.reset();

    const bool ok = read_response(response, nullptr, nullptr, operation);
    const uint32_t elapsed = millis() - started;
    if (ok && elapsed >= UPLOAD_PROGRESS_INTERVAL_MS) {
        Log::logf(CAT_EXPORT, LOG_INFO,
                  "[%s] upload complete request=%s bytes=%llu elapsed_ms=%lu\n",
                  tag_, api_path, static_cast<unsigned long long>(out.bytes),
                  static_cast<unsigned long>(elapsed));
    }
    return ok;
}

}  // namespace aircannect
