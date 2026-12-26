#pragma once

#include <string>

#include "export_http_client.h"
#include "large_allocator.h"
#include "sleephq_protocol.h"

namespace aircannect {

using SleepHqUploadResetCallback = bool (*)(void *ctx);

struct SleepHqConfig {
    char client_id[AC_SLEEPHQ_SECRET_MAX] = {};
    char client_secret[AC_SLEEPHQ_SECRET_MAX] = {};
    char team_id[AC_SLEEPHQ_ID_MAX] = {};
    char device_id[AC_SLEEPHQ_ID_MAX] = {};
};

struct SleepHqImportInfo {
    using Text = std::basic_string<char, std::char_traits<char>, LargeAllocator<char>>;

    uint32_t id = 0;
    char status[AC_SLEEPHQ_STATUS_MAX] = {};
    Text failed_reason;
    bool idle = false;
    bool accepts_files = false;
};

struct SleepHqUploadRequest : ExportUpload {
    uint32_t import_id = 0;
    SleepHqUploadResetCallback reset = nullptr;
};

struct SleepHqAttachRequest {
    uint32_t import_id = 0;
    const char *name = nullptr;
    const char *path = nullptr;
    const char *content_hash = nullptr;
};

struct SleepHqUploadResult : ExportUploadResult {
    bool attached = false;
};

class SleepHqClient {
public:
    bool configure(const SleepHqConfig &config);
    bool configured() const;

    void disconnect() { http_.disconnect(); }
    const char *last_error() const { return http_.last_error(); }
    const char *last_request() const { return http_.last_request(); }
    void clear_last_request() { http_.clear_last_request(); }
    uint32_t retry_after_ms() const { return http_.retry_after_ms(); }
    bool reply_lost() const { return http_.drop() == ExportHttpClient::Drop::IncompleteReply; }

    bool authenticate(const BackgroundOperationControl *operation = nullptr);
    bool resolve_team_id(
        uint32_t &team_id,
        const BackgroundOperationControl *operation = nullptr);
    bool create_import(
        uint32_t team_id,
        const char *mask_id,
        SleepHqImportInfo &out,
        const BackgroundOperationControl *operation = nullptr,
        bool oximetry = false);
    bool list_masks(uint32_t team_id, SleepHqMaskList &masks,
                    const BackgroundOperationControl *operation = nullptr);
    bool attach_file(const SleepHqAttachRequest &request,
                     SleepHqUploadResult &out,
                     const BackgroundOperationControl *operation = nullptr);
    bool upload_file(const SleepHqUploadRequest &request,
                     SleepHqUploadResult &out);
    bool list_processed_day_files(uint32_t team_id,
                                  const char *day_path,
                                  uint32_t page,
                                  uint32_t per_page,
                                  SleepHqRemoteFileCallback callback,
                                  void *ctx,
                                  size_t &count,
                                  bool &has_more,
                                  const BackgroundOperationControl *operation = nullptr);
    bool list_import_files(uint32_t import_id,
                           uint32_t page,
                           uint32_t per_page,
                           SleepHqRemoteFileCallback callback,
                           void *ctx,
                           size_t &count,
                           bool &has_more,
                           const BackgroundOperationControl *operation = nullptr);
    bool list_team_machines(uint32_t team_id,
                            uint32_t page,
                            uint32_t per_page,
                            SleepHqMachineCallback callback,
                            void *ctx,
                            size_t &count,
                            bool &has_more,
                            const BackgroundOperationControl *operation = nullptr);
    bool get_machine_date(uint32_t machine_id,
                          const char *date,
                          SleepHqMachineDate &out,
                          const BackgroundOperationControl *operation = nullptr);
    bool process_import(
        uint32_t import_id,
        SleepHqImportInfo *out = nullptr,
        const BackgroundOperationControl *operation = nullptr);
    bool get_import(
        uint32_t import_id,
        SleepHqImportInfo &out,
        const BackgroundOperationControl *operation = nullptr);

private:
    template <typename Attempt>
    bool with_reconnect(bool read_only, Attempt attempt);
    bool request(const char *method,
                 const char *path,
                 const char *body,
                 const char *content_type,
                 ExportHttpResponse &out,
                 ExportHttpBodyCallback body_callback = nullptr,
                 void *body_ctx = nullptr,
                 const BackgroundOperationControl *operation = nullptr);

    bool parse_token(const ExportHttpResponse &response);
    bool resolve_oximetry_device(const BackgroundOperationControl *operation);
    bool parse_team_id(const ExportHttpResponse &response,
                       uint32_t &team_id);
    bool parse_import(const ExportHttpResponse &response,
                      SleepHqImportInfo &out);
    bool list_files(const char *path,
                    uint32_t per_page,
                    SleepHqRemoteFileCallback callback,
                    void *ctx,
                    size_t &count,
                    bool &has_more,
                    const BackgroundOperationControl *operation);
    bool parse_machine_list(const ExportHttpResponse &response,
                            uint32_t per_page,
                            SleepHqMachineCallback callback,
                            void *ctx,
                            size_t &count,
                            bool &has_more);
    bool parse_machine_date(const ExportHttpResponse &response,
                            SleepHqMachineDate &out);

    static bool form_encode_append(LargeTextBuffer &out, const char *value);
    static bool parse_uint32_field(const char *text, uint32_t &out);

    void set_error(const char *error) { http_.set_error(error); }

    SleepHqConfig config_;
    uint32_t oximetry_device_id_ = 0;
    ExportHttpClient http_{"sleephq.com", "SLEEPHQ"};
    LargeTextBuffer access_token_;
};

}  // namespace aircannect
