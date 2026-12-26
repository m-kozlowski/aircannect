#include "sleephq_sync_file.h"

#include "string_util.h"

namespace aircannect {

SleepHqSyncFile::~SleepHqSyncFile() {
    close();
}

void SleepHqSyncFile::configure(StorageStreamPort &stream_port,
                                const char *path,
                                const char *sleep_path,
                                const char *name, const char *state_path,
                                uint64_t size, uint64_t mtime,
                                StorageExportStateWriteMode state_write_mode,
                                bool attach_by_hash) {
    reset();

    copy_cstr(state_.path, sizeof(state_.path), path);
    copy_cstr(state_.sleep_path, sizeof(state_.sleep_path), sleep_path);
    copy_cstr(state_.name, sizeof(state_.name), name);
    copy_cstr(state_.state_path, sizeof(state_.state_path), state_path);
    state_.size = size;
    state_.mtime = mtime;
    state_.state_write_mode = state_write_mode;
    state_.attach_by_hash = attach_by_hash;
    reader_.configure(stream_port, path, size, mtime);
}

void SleepHqSyncFile::reset() {
    close();
    state_ = SleepHqSyncFileState{};
}

void SleepHqSyncFile::set_content_hash(const char *content_hash) {
    copy_cstr(state_.content_hash, sizeof(state_.content_hash), content_hash);
}

bool SleepHqSyncFile::open(
    const BackgroundOperationControl &operation,
    char *error_out,
    size_t error_out_size) {
    return reader_.open(operation, error_out, error_out_size);
}

void SleepHqSyncFile::close(bool complete) {
    reader_.close(complete);
}

bool SleepHqSyncFile::compute_content_hash(
    char *out, size_t out_size, const BackgroundOperationControl &operation,
    char *error_out, size_t error_out_size) {
    return upload_reader(operation).compute_content_hash(
        state_.name, out, out_size, error_out, error_out_size);
}

}  // namespace aircannect
