#pragma once

#include <ESPAsyncWebServer.h>

namespace aircannect {

class OtaUploadResponse final : public AsyncBasicResponse {
public:
    explicit OtaUploadResponse(const String &json)
        : AsyncBasicResponse(200, "application/json", json) {}

    void log_close() const;

    bool _finished() const override {
        // Keep the restart gate independent of the library's close policy.
        return _failed() ||
            (AsyncBasicResponse::_finished() && _ackedLength >= _writtenLength);
    }
};

}  // namespace aircannect
