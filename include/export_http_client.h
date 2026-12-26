#pragma once

#include <Arduino.h>
#include <esp_http_client.h>

#include "background_operation_control.h"
#include "large_text_buffer.h"
#if AC_STACK_PROFILE_ENABLED
#include "tls_memory.h"
#endif

namespace aircannect {

using ExportUploadReadCallback =
    bool (*)(void *ctx, uint8_t *out, size_t len, size_t &read);
using ExportHttpBodyCallback =
    bool (*)(void *ctx, const uint8_t *data, size_t size);

struct ExportUpload {
    const char *name = nullptr;
    const char *path = nullptr;
    const char *content_hash = nullptr;
    uint64_t size = 0;
    ExportUploadReadCallback read = nullptr;
    void *ctx = nullptr;
    const BackgroundOperationControl *operation = nullptr;
};

struct ExportUploadResult {
    uint64_t bytes = 0;
    char content_hash[33] = {};
};

struct ExportHttpResponse {
    int status = 0;
    LargeTextBuffer body;
};

// One HTTPS connection per service. The protocol owner decides whether
// a request can be repeated after a dropped connection.
class ExportHttpClient {
public:
    enum class Drop : uint8_t { None, BeforeBody, IncompleteReply };

    ExportHttpClient(const char *host, const char *tag) : host_(host), tag_(tag) {}
    ~ExportHttpClient();
    ExportHttpClient(const ExportHttpClient &) = delete;
    ExportHttpClient &operator=(const ExportHttpClient &) = delete;

    void disconnect();
    bool request(const char *method, const char *path, const char *body,
                 const char *content_type, const char *bearer,
                 ExportHttpResponse &out,
                 const BackgroundOperationControl *operation,
                 ExportHttpBodyCallback body_callback = nullptr,
                 void *body_ctx = nullptr);
    bool upload_file(const char *api_path, const char *bearer,
                     const ExportUpload &request, ExportUploadResult &out,
                     ExportHttpResponse &response);

    Drop drop() const { return drop_; }
    void clear_drop() { drop_ = Drop::None; }
    void set_error(const char *error);
    const char *last_error() const { return last_error_; }
    const char *last_request() const { return last_request_; }
    void clear_last_request() { last_request_[0] = 0; }
    uint32_t retry_after_ms() const { return retry_after_ms_; }

private:
    bool read_response(ExportHttpResponse &out,
                       ExportHttpBodyCallback body_callback = nullptr,
                       void *body_ctx = nullptr,
                       const BackgroundOperationControl *operation = nullptr);

    bool open_request(const char *method, const char *path,
                      const char *content_type, const char *bearer,
                      uint64_t content_length,
                      const BackgroundOperationControl *operation);
    static esp_err_t http_event(esp_http_client_event_t *event);
    bool tls_heap_available();
    bool operation_allows(const BackgroundOperationControl *operation,
                          const char *stage);
#if AC_STACK_PROFILE_ENABLED
    void trace_http(const char *stage) const;
#endif
    bool write_all(const char *data, size_t len,
                   const BackgroundOperationControl *operation);
    bool write_bytes(const uint8_t *data, size_t len,
                     const BackgroundOperationControl *operation);
    bool consume_body(ExportHttpResponse &out, const uint8_t *data,
                      size_t len, ExportHttpBodyCallback body_callback,
                      void *body_ctx, bool buffer_body);
    bool append_body(ExportHttpResponse &out, const char *data, size_t len);

    const char *host_;
    const char *tag_;
    esp_http_client_handle_t client_ = nullptr;
    size_t header_capacity_ = 0;
    Drop drop_ = Drop::None;
    bool reused_transport_ = false;
#if AC_STACK_PROFILE_ENABLED
    TlsMemory::Measurement tls_measurement_;
    uint32_t request_started_ms_ = 0;
    bool header_seen_ = false;
    bool data_seen_ = false;
#endif
    const BackgroundOperationControl *operation_ = nullptr;
    uint32_t retry_after_ms_ = 0;
    char last_error_[96] = {};
    char last_request_[128] = {};
};

}  // namespace aircannect
