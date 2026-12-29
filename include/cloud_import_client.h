#pragma once

#include "export_http_client.h"
#include "export_import_types.h"

namespace aircannect {

class CloudImportClient {
public:
    virtual bool check_account(const char *token, ExportAccount &account,
                               const BackgroundOperationControl *operation) = 0;
    void disconnect() { http_.disconnect(); }
    const char *last_error() const { return http_.last_error(); }
    uint64_t retry_after_ms() const { return http_.retry_after_ms(); }
    bool dropped() const { return http_.drop() != ExportHttpClient::Drop::None; }

protected:
    CloudImportClient(const char *host, const char *tag,
                      const char *version_header = nullptr, const char *version = nullptr)
        : http_(host, tag, version_header, version) {}
    ~CloudImportClient() = default;

    // Only the upload endpoint can reject the submitted data. Retry-After
    // makes the size limit temporary (RFC 9110 section 15.5.14).
    bool upload_refused(const ExportHttpResponse &response, ExportText &reason, const char *code) const {
        if (response.status != 413 || retry_after_ms()) return false;
        reason = code;
        return true;
    }

    ExportHttpClient http_;
};

}  // namespace aircannect
