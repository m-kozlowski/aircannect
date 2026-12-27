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
    uint32_t retry_after_ms() const { return http_.retry_after_ms(); }
    bool dropped() const { return http_.drop() != ExportHttpClient::Drop::None; }

protected:
    CloudImportClient(const char *host, const char *tag,
                      const char *version_header = nullptr, const char *version = nullptr)
        : http_(host, tag, version_header, version) {}
    ~CloudImportClient() = default;

    ExportHttpClient http_;
};

}  // namespace aircannect
