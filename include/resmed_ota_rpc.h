#pragma once

#include <ArduinoJson.h>
#include <atomic>

#include "board_net.h"
#include "rpc_payload.h"

namespace aircannect {

enum class ResmedOtaRequest : uint8_t {
    None,
    ProbePlain,
    ProbeAuthenticated,
    Initiate,
    Block,
    Check,
    Apply,
};

ResmedOtaRequest resmed_ota_request(const char *method, bool probe = false);
bool resmed_ota_result_true(RpcPayloadView payload);

// The host owns the transfer. Only track when background RPC must give way.
class ResmedOtaPassthrough {
public:
    void observe_request(size_t client, JsonVariantConst request, uint32_t now_ms);
    void observe_response(uint32_t id, RpcPayloadView payload, uint32_t now_ms);
    void disconnect(size_t client);
    void reset();
    void poll(uint32_t now_ms);
    bool active() const;

private:
    struct Session {
        ResmedOtaRequest pending = ResmedOtaRequest::None;
        uint32_t id = 0;
        // Only the main loop mutates sessions. HTTP also checks OTA activity.
        std::atomic<uint32_t> deadline_ms{0};
    };

    Session sessions_[AC_MAX_TCP_CLIENTS];
};

}  // namespace aircannect
