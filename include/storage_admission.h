#pragma once

#include <stdint.h>

namespace aircannect {

enum class StorageAdmissionKind : uint8_t {
    PathMutation,
    Maintenance,
    BrowserRead,
    BrowserDownload,
    Upload,
};

enum class StorageAdmissionResult : uint8_t {
    Accepted,
    Busy,
    Unavailable,
    BrowserPausedForTherapy,
};

constexpr const char *storage_admission_error(
    StorageAdmissionResult result) {
    if (result == StorageAdmissionResult::BrowserPausedForTherapy) {
        return "storage_therapy_active";
    }
    return result == StorageAdmissionResult::Unavailable
        ? "storage_unavailable"
        : "storage_busy";
}

constexpr StorageAdmissionResult storage_request_availability(
    StorageAdmissionKind kind,
    bool mounted,
    bool therapy_active,
    bool capture_paused) {
    if (!mounted) return StorageAdmissionResult::Unavailable;
    if (!therapy_active) return StorageAdmissionResult::Accepted;

    if (capture_paused &&
        (kind == StorageAdmissionKind::BrowserRead ||
         kind == StorageAdmissionKind::BrowserDownload ||
         kind == StorageAdmissionKind::Maintenance)) {
        return StorageAdmissionResult::Accepted;
    }

    return kind == StorageAdmissionKind::BrowserRead
        ? StorageAdmissionResult::BrowserPausedForTherapy
        : StorageAdmissionResult::Busy;
}

namespace StorageService {

StorageAdmissionResult storage_availability(StorageAdmissionKind kind, bool mounted);
StorageAdmissionResult storage_request_admission(StorageAdmissionKind kind);

}  // namespace StorageService

}  // namespace aircannect
