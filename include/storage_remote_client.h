#pragma once

#include <atomic>
#include <stddef.h>
#include <stdint.h>

#include "background_operation_control.h"

namespace aircannect {

struct ExportEndpointConfig;

inline constexpr size_t AC_STORAGE_REMOTE_HOST_MAX = 96;
inline constexpr size_t AC_STORAGE_REMOTE_PATH_MAX = 256;
inline constexpr uint32_t AC_STORAGE_REMOTE_TIMEOUT_MS = 15000;

struct StorageRemoteTarget {
    const char *endpoint = "";  // Owned by the client until the next config change.
    uint32_t identity = 0;
    bool enabled = false;
    bool configured = false;
    bool user_set = false;
    bool password_set = false;
};

struct StorageRemoteStat {
    bool exists = false;
    bool directory = false;
    uint64_t size = 0;
};

enum class StorageRemoteResult : uint8_t { Waiting, Ready, Error };

// lwIP may finish DNS after a transfer is cancelled. Keep this object on
// the long-lived client, outside the per-connection state.
class StorageRemoteHost {
public:
    void reset();
    StorageRemoteResult step(const char *tag, const char *host, char *error, size_t size);
    const char *address() const { return address_; }

private:
    enum class State : uint8_t { Idle, Pending, Ready, Error };

    void complete(const void *address, int error);

    std::atomic<State> state_{State::Idle};
    char host_[AC_STORAGE_REMOTE_HOST_MAX] = {};
    char address_[AC_STORAGE_REMOTE_HOST_MAX] = {};
    uint32_t started_ms_ = 0;
    int error_ = 0;
};

bool storage_remote_path(const char *base, const char *absolute, char *out, size_t size);

// ExportTask owns one client per destination. A waiting operation keeps its
// input buffers until the next step completes it or abort_connection returns.
class StorageRemoteClient {
public:
    StorageRemoteClient(const char *tag, const char *state_group)
        : tag(tag), state_group(state_group) {}
    virtual ~StorageRemoteClient() = default;

    const char *const tag;
    const char *const state_group;

    // Copy only this client's settings. A change affects the next connection,
    // never an open writer. Wizard drafts apply to a single connection only.
    virtual bool update_config(const ExportEndpointConfig &config,
                               StorageRemoteTarget &target) = 0;
    virtual bool prepare(const ExportEndpointConfig *draft, char *error, size_t size) = 0;
    virtual StorageRemoteResult resolve_host(char *error, size_t size) = 0;
    virtual StorageRemoteResult step_connect(
        char *error, size_t size, const BackgroundOperationControl *operation) = 0;
    virtual StorageRemoteResult step_test_write(char *error, size_t size) = 0;
    virtual StorageRemoteResult step_disconnect(const BackgroundOperationControl *operation) = 0;
    virtual void abort_connection() = 0;

    virtual bool make_remote_path(const char *path, char *out, size_t size) const = 0;
    virtual StorageRemoteResult step_stat(
        const char *path, StorageRemoteStat &stat, char *error, size_t size,
        const BackgroundOperationControl *operation) = 0;
    virtual StorageRemoteResult step_ensure_directory(
        const char *path, char *error, size_t size,
        const BackgroundOperationControl *operation) = 0;

    virtual StorageRemoteResult step_open_writer(
        const char *path, char *error, size_t size,
        const BackgroundOperationControl *operation) = 0;
    virtual StorageRemoteResult step_write(
        const uint8_t *data, size_t length, size_t &written, char *error, size_t size,
        const BackgroundOperationControl *operation) = 0;
    virtual StorageRemoteResult step_close_writer(
        char *error, size_t size, const BackgroundOperationControl *operation) = 0;
};

}  // namespace aircannect
