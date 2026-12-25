#pragma once

#include <stdint.h>
#include <string>

#include "as11_rpc.h"
#include "operation_outcome.h"
#include "rpc_payload.h"

namespace aircannect {

enum class RpcSource : uint8_t {
    Console,
    Tcp,
    HttpApi,
    Scheduler,
    Internal,
    ResmedOta,
    Live,
    Telemetry,
    Report,
    EdfRecorder,
};

struct RpcDispatchWindow {
    static constexpr const char *ExpiredReason = "dispatch_window_expired";

    bool enabled = false;
    uint32_t not_before_ms = 0;
    uint32_t deadline_ms = 0;

    bool valid() const {
        return !enabled ||
               static_cast<int32_t>(deadline_ms - not_before_ms) >= 0;
    }
};

enum class RpcRequestAdmission : uint8_t {
    Normal,
    PresenceProbe,
    QuiesceControl,
};

struct RpcRequestCommand {
    std::string method;
    std::string params_json;
    RpcSource source = RpcSource::Internal;
    uint32_t timeout_ms = 0;
    uint32_t generation = 0;
    RpcRequestAdmission admission = RpcRequestAdmission::Normal;
    RpcDispatchWindow dispatch_window;

    // AS11 only; send method({}) and GetDateTime in one batch, not a real call.
    bool probe_method = false;

    bool valid() const {
        return !method.empty() && timeout_ms != 0 && generation != 0 &&
               dispatch_window.valid() &&
               (!probe_method || params_json.empty());
    }
};

enum class RpcCompletionCause : uint8_t {
    Response,
    Timeout,
    Cancelled,
    DispatchFailure,
};

struct RpcRequestCompletion {
    OperationTicket ticket;
    OperationOutcome outcome;
    RpcCompletionCause cause = RpcCompletionCause::Cancelled;
    RpcPayloadRef payload;
    std::string reason;
    bool response_error = false;
    RpcMethodProbeResult method_probe = RpcMethodProbeResult::NotMatched;
    int64_t dispatch_utc_ms = 0;
    int64_t response_utc_ms = 0;
    uint32_t dispatch_ms = 0;
    uint32_t response_ms = 0;
};

class RpcRequestPort {
public:
    virtual ~RpcRequestPort() = default;

    virtual OperationSubmission request(const RpcRequestCommand &command) = 0;
    virtual bool cancel(OperationTicket ticket) = 0;
    virtual bool take_completion(OperationTicket ticket,
                                 RpcRequestCompletion &completion) = 0;
};

}  // namespace aircannect
