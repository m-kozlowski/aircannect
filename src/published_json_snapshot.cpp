#include "published_json_snapshot.h"

#include <ESPAsyncWebServer.h>
#include <string.h>

#include "http_response_utils.h"

namespace aircannect {

bool PublishedJsonSnapshot::begin(size_t capacity) {
    if (!mutex_) {
        mutex_ = xSemaphoreCreateMutexStatic(&mutex_storage_);
    }

    return mutex_ && json_.reserve(capacity);
}

bool PublishedJsonSnapshot::replace(LargeTextBuffer &next,
                                    bool advance_revision) {
    if (advance_revision) return publish_if_changed(next, true);

    if (!mutex_ || next.overflowed() ||
        xSemaphoreTake(mutex_, 0) != pdTRUE) {
        return false;
    }

    json_.swap(next);
    xSemaphoreGive(mutex_);
    return true;
}

uint32_t PublishedJsonSnapshot::revision_for(uint32_t revision,
                                             const LargeTextBuffer &current,
                                             const LargeTextBuffer &next,
                                             bool force) {
    if (!force && current.length() == next.length() &&
        (!current.length() || !memcmp(current.c_str(), next.c_str(), current.length()))) {
        return revision;
    }

    ++revision;
    return revision ? revision : 1;
}

bool PublishedJsonSnapshot::publish_if_changed(LargeTextBuffer &next,
                                               bool force) {
    if (!mutex_ || next.overflowed() ||
        xSemaphoreTake(mutex_, 0) != pdTRUE) {
        return false;
    }

    const uint32_t current = revision_.load(std::memory_order_relaxed);
    const uint32_t revision = revision_for(current, json_, next, force);
    if (revision != current) {
        json_.swap(next);
        revision_.store(revision, std::memory_order_release);
    }
    xSemaphoreGive(mutex_);
    return true;
}

bool PublishedJsonSnapshot::copy(LargeTextBuffer &out,
                                 uint32_t &revision) const {
    if (!mutex_ || xSemaphoreTake(mutex_, 0) != pdTRUE) return false;

    out.clear();
    const bool copied = json_.length() &&
        out.append(json_.c_str(), json_.length());
    if (copied) {
        revision = revision_.load(std::memory_order_relaxed);
    }
    xSemaphoreGive(mutex_);
    return copied;
}

JsonSnapshotResponse PublishedJsonSnapshot::prepare_response(
    AsyncWebServerResponse *&response,
    uint32_t timeout_ms) const {
    response = nullptr;
    if (!mutex_ ||
        xSemaphoreTake(mutex_, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return JsonSnapshotResponse::Busy;
    }

    const bool prepared = http_prepare_json_response(json_, response);
    xSemaphoreGive(mutex_);
    return prepared ? JsonSnapshotResponse::Ready
                    : JsonSnapshotResponse::AllocationFailed;
}

}  // namespace aircannect
