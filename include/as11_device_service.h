#pragma once

#include <stddef.h>
#include <stdint.h>

#include "as11_device_state.h"
#include "rpc_request_port.h"

namespace aircannect {

enum class As11ResetMode : uint8_t {
    Fast,
    PowerLoss,
    Watchdog,
};

struct As11ClockWriteResult {
    bool succeeded = false;
    bool dispatch_window_expired = false;
    int32_t rpc_error_code = 0;
};

class As11DeviceService {
public:
    const As11DeviceState &state() const { return state_; }
    bool take_clock_write_result(As11ClockWriteResult &result);

    bool request_healthcheck(RpcRequestPort &rpc,
                             RpcSource source,
                             uint32_t now_ms);
    bool request_clock_read(RpcRequestPort &rpc,
                            RpcSource source,
                            uint32_t now_ms);
    bool request_identity_refresh(RpcRequestPort &rpc,
                                  RpcSource source,
                                  uint32_t now_ms);
    void cancel_queries_for_source(RpcRequestPort &rpc,
                                   RpcSource source,
                                   uint32_t now_ms);
    OperationSubmission request_therapy(RpcRequestPort &rpc,
                                        As11TherapyTarget target,
                                        RpcSource source,
                                        uint32_t now_ms);
    OperationAdmission set_therapy_running(RpcRequestPort &rpc, bool running,
                                           RpcSource source, uint32_t now_ms);
    OperationSubmission request_reset(RpcRequestPort &rpc,
                                      As11ResetMode mode,
                                      RpcSource source);
    OperationSubmission request_set_datetime_now(RpcRequestPort &rpc,
                                                  RpcSource source,
                                                  uint32_t now_ms,
                                                  int64_t utc_ms);
    bool clock_write_active() const { return clock_write_ticket_.valid(); }
    void cancel_clock_write(RpcRequestPort &rpc, const char *reason);

    // One-shot state read on capability discovery or transport recovery.
    void set_warmup_supported(bool supported, uint32_t now_ms);
    void refresh_bootloader(RpcRequestPort &rpc, uint32_t now_ms);
    void refresh_warmup_state(uint32_t now_ms);

    bool apply_activity_event_frame(const As11EventFrame &frame,
                                    uint32_t now_ms);
    bool unavailable() const {
        return state_.availability() == As11Availability::Unavailable;
    }
    void device_reset(RpcRequestPort &rpc, uint32_t now_ms);
    void poll(RpcRequestPort &rpc,
              uint32_t now_ms,
              bool background_suspended = false);

    uint32_t revision() const { return revision_; }
    uint32_t boot_revision() const { return boot_revision_; }
    uint32_t identity_revision() const { return identity_revision_; }

private:
    enum class QueryKind : uint8_t {
        None,
        Platform,
        Identity,
        Runtime,
        MotorRuntime,
        Timezone,
        Clock,
        Humidifier,
        Bootloader,
        Count,
    };

    struct ScheduledQuery {
        bool scheduled = false;
        uint32_t due_ms = 0;
        RpcSource source = RpcSource::Scheduler;
    };

    static constexpr uint32_t QueryRetryMs = 1000;
    static constexpr size_t QueryCount =
        static_cast<size_t>(QueryKind::Count);

    uint32_t next_generation();
    void note_change();

    void initialize_schedule(uint32_t now_ms);
    void initialize_recovery_schedule(uint32_t now_ms);
    void clear_schedule();
    void schedule_query(QueryKind kind,
                        uint32_t due_ms,
                        RpcSource source);
    QueryKind next_due_query(uint32_t now_ms,
                             bool background_suspended) const;
    bool submit_query(RpcRequestPort &rpc,
                      QueryKind kind,
                      uint32_t now_ms);
    void complete_query(const RpcRequestCompletion &completion,
                        uint32_t now_ms);
    void complete_therapy(const RpcRequestCompletion &completion,
                          uint32_t now_ms);
    void complete_clock_write(const RpcRequestCompletion &completion);
    void cancel_ticket(RpcRequestPort &rpc, OperationTicket &ticket);
    void note_query_response(uint32_t now_ms);
    void note_query_timeout(uint32_t now_ms);
    void enter_unavailable(uint32_t now_ms);

    static size_t query_index(QueryKind kind);
    static bool background_source(RpcSource source);
    static bool completion_succeeded(
        const RpcRequestCompletion &completion);
    bool query_supported(QueryKind kind) const;
    std::string query_params(QueryKind kind) const;

    As11DeviceState state_;

    ScheduledQuery queries_[QueryCount];
    bool schedule_initialized_ = false;
    QueryKind active_query_kind_ = QueryKind::None;
    RpcSource active_query_source_ = RpcSource::Scheduler;
    OperationTicket query_ticket_;
    uint8_t consecutive_query_timeouts_ = 0;
    bool warmup_supported_ = false;
    uint32_t humidifier_query_revision_ = 0;

    OperationTicket therapy_ticket_;
    std::string therapy_method_;

    OperationTicket reset_ticket_;
    OperationTicket clock_write_ticket_;
    As11ClockWriteResult clock_write_result_;
    bool clock_write_result_pending_ = false;

    uint32_t next_generation_ = 0;
    uint32_t revision_ = 0;
    uint32_t boot_revision_ = 0;
    uint32_t identity_revision_ = 0;
};

}  // namespace aircannect
