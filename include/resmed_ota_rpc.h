#pragma once

#include <ArduinoJson.h>
#include <atomic>
#include <string>

#include "board_net.h"
#include "resmed_device_model.h"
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

bool resmed_air11_apply_accepted(RpcPayloadView payload);

class As11DeviceService;
class RpcRequestPort;

// Owned by ResmedOtaManager. Arm before Apply or service RESET, since
// the application can restart before the acknowledgement is delivered.
class ResmedApplicationReturn {
public:
    enum class Result { Waiting, Returned, Mismatch, Timeout };

    void arm(const As11DeviceService &device);
    void start(uint32_t now_ms);
    bool active() const { return wait_ != Wait::None; }
    Result poll(As11DeviceService &device, RpcRequestPort &rpc, uint32_t now_ms);
    void clear(As11DeviceService &device, RpcRequestPort &rpc, uint32_t now_ms);

private:
    enum class Wait { None, Boot, Platform, Identity };
    Wait wait_ = Wait::None;
    ResmedDeviceModel model_ = ResmedDeviceModel::Unknown;
    std::string serial_;
    uint32_t started_ms_ = 0;
    uint32_t boot_revision_ = 0;
    uint32_t identity_revision_ = 0;
};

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
