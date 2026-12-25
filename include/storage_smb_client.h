#pragma once

#include <atomic>
#include <stddef.h>
#include <stdint.h>

#include "export_endpoint_config.h"
#include "storage_remote_client.h"
#include "storage_path.h"

struct smb2_context;
struct smb2fh;

namespace aircannect {

struct StorageSmbPendingOperation;

static constexpr size_t AC_STORAGE_SMB_ENDPOINT_HOST_MAX = 96;
static constexpr size_t AC_STORAGE_SMB_SHARE_MAX = 64;
static constexpr size_t AC_STORAGE_SMB_BASE_PATH_MAX = 128;

class StorageSmbClient final : public StorageRemoteClient {
public:
    StorageSmbClient() : StorageRemoteClient("SMB", "smb") {}
    ~StorageSmbClient() override;

    bool update_config(const ExportEndpointConfig &config, StorageRemoteTarget &target) override;
    bool prepare(const ExportEndpointConfig *draft, char *error, size_t size) override;

    StorageRemoteResult resolve_host(char *error_out = nullptr,
                                     size_t error_out_size = 0) override;
    StorageRemoteResult step_connect(
        char *error_out = nullptr,
        size_t error_out_size = 0,
        const BackgroundOperationControl *operation = nullptr) override;
    StorageRemoteResult step_disconnect(
        const BackgroundOperationControl *operation = nullptr) override;
    StorageRemoteResult step_test_write(char *error, size_t error_size) override;

    bool make_remote_path(const char *absolute_path,
                          char *out,
                          size_t out_size) const override;

    StorageRemoteResult step_stat(
        const char *remote_path,
        StorageRemoteStat &out,
        char *error_out = nullptr,
        size_t error_out_size = 0,
        const BackgroundOperationControl *operation = nullptr) override;
    StorageRemoteResult step_ensure_directory(
        const char *remote_path,
        char *error_out = nullptr,
        size_t error_out_size = 0,
        const BackgroundOperationControl *operation = nullptr) override;

    StorageRemoteResult step_open_writer(
        const char *remote_path,
        char *error_out = nullptr,
        size_t error_out_size = 0,
        const BackgroundOperationControl *operation = nullptr) override;
    StorageRemoteResult step_write(
        const uint8_t *data,
        size_t len,
        size_t &written_out,
        char *error_out = nullptr,
        size_t error_out_size = 0,
        const BackgroundOperationControl *operation = nullptr) override;
    StorageRemoteResult step_close_writer(
        char *error_out = nullptr,
        size_t error_out_size = 0,
        const BackgroundOperationControl *operation = nullptr) override;
    void abort_connection() override;

private:
    friend struct StorageSmbDnsCallback;

    enum class HostResolutionState : uint8_t {
        Idle,
        Pending,
        Ready,
        Error,
    };

    enum class OperationKind : uint8_t {
        None,
        Connect,
        Stat,
        Mkdir,
        TestWrite,
        Open,
        Write,
        Close,
        Disconnect,
    };

    enum class EnsureDirectoryPhase : uint8_t {
        Idle,
        Stat,
        Mkdir,
        Verify,
    };

    bool parse_endpoint(const char *endpoint,
                        char *error_out,
                        size_t error_out_size);
    void publish_host_resolution(const void *address, int error);
    void reset_host_resolution();
    bool begin_operation(OperationKind kind,
                         char *error_out,
                         size_t error_out_size);
    StorageRemoteResult poll_operation(
        OperationKind kind,
        int &status_out,
        const BackgroundOperationControl *operation,
        char *error_out,
        size_t error_out_size);
    void clear_operation();
    StorageRemoteResult step_mkdir(
        const char *remote_path,
        char *error_out,
        size_t error_out_size,
        const BackgroundOperationControl *operation);
    bool begin_ensure_directory(const char *remote_path,
                                char *error_out,
                                size_t error_out_size);
    bool advance_ensure_directory(char *error_out,
                                  size_t error_out_size);
    void reset_ensure_directory();
    void set_error(char *error_out,
                   size_t error_out_size,
                   const char *error) const;
    const char *last_error() const;
    uint32_t last_status(int status_hint = 0) const;
    void set_smb_error(char *error_out,
                       size_t error_out_size,
                       const char *operation,
                       int status_hint = 0) const;
    bool configure_socket_options(int fd, char *error_out, size_t error_out_size);

    SmbExportConfig config_;

    char server_[AC_STORAGE_SMB_ENDPOINT_HOST_MAX] = {};
    char share_[AC_STORAGE_SMB_SHARE_MAX] = {};
    char base_path_[AC_STORAGE_SMB_BASE_PATH_MAX] = {};
    char user_[AC_SMB_EXPORT_USER_MAX] = {};
    char password_[AC_SMB_EXPORT_PASSWORD_MAX] = {};

    std::atomic<uint8_t> host_resolution_state_{
        static_cast<uint8_t>(HostResolutionState::Idle)};
    char resolving_server_[AC_STORAGE_SMB_ENDPOINT_HOST_MAX] = {};
    char resolved_address_[AC_STORAGE_SMB_ENDPOINT_HOST_MAX] = {};
    char resolved_server_[AC_STORAGE_SMB_ENDPOINT_HOST_MAX] = {};
    uint32_t host_resolution_started_ms_ = 0;
    int host_resolution_error_ = 0;

    smb2_context *ctx_ = nullptr;
    struct smb2fh *writer_ = nullptr;
    struct smb2fh *closing_writer_ = nullptr;
    StorageSmbPendingOperation *operation_ = nullptr;
    OperationKind operation_kind_ = OperationKind::None;
    int configured_socket_ = -1;
    bool connected_ = false;

    char ensure_target_[AC_STORAGE_REMOTE_PATH_MAX] = {};
    char ensure_current_[AC_STORAGE_REMOTE_PATH_MAX] = {};
    char ensure_mkdir_error_[AC_STORAGE_ERROR_MAX] = {};
    size_t ensure_cursor_ = 0;
    EnsureDirectoryPhase ensure_phase_ = EnsureDirectoryPhase::Idle;

    const uint8_t *write_data_ = nullptr;
    size_t write_size_ = 0;
    size_t write_offset_ = 0;
    size_t write_chunk_size_ = 0;
};

}  // namespace aircannect
