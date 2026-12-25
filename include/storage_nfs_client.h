#pragma once

#include "export_endpoint_config.h"
#include "storage_remote_client.h"

namespace aircannect {

class StorageNfsClient final : public StorageRemoteClient {
public:
    StorageNfsClient() : StorageRemoteClient("NFS", "nfs") {}
    ~StorageNfsClient() override;

    bool update_config(const ExportEndpointConfig &config, StorageRemoteTarget &target) override;
    bool prepare(const ExportEndpointConfig *draft, char *error, size_t size) override;

    StorageRemoteResult resolve_host(char *error, size_t size) override;
    StorageRemoteResult step_connect(char *error, size_t size,
                                     const BackgroundOperationControl *control) override;
    StorageRemoteResult step_test_write(char *error, size_t size) override;
    StorageRemoteResult step_disconnect(const BackgroundOperationControl *control) override;
    void abort_connection() override;

    bool make_remote_path(const char *path, char *out, size_t size) const override;
    StorageRemoteResult step_stat(const char *path, StorageRemoteStat &stat,
                                  char *error, size_t size,
                                  const BackgroundOperationControl *control) override;
    StorageRemoteResult step_ensure_directory(const char *path, char *error, size_t size,
                                              const BackgroundOperationControl *control) override;

    StorageRemoteResult step_open_writer(const char *path, char *error, size_t size,
                                         const BackgroundOperationControl *control) override;
    StorageRemoteResult step_write(const uint8_t *data, size_t length, size_t &written,
                                   char *error, size_t size,
                                   const BackgroundOperationControl *control) override;
    StorageRemoteResult step_close_writer(char *error, size_t size,
                                          const BackgroundOperationControl *control) override;

private:
    struct Session;

    NfsExportConfig config_;
    char endpoint_[sizeof(config_.host) + sizeof(config_.export_path) + sizeof(config_.directory)] = {};
    StorageRemoteHost resolver_;
    Session *session_ = nullptr;
};

}  // namespace aircannect
