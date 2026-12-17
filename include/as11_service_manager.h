#pragma once

#include <memory>
#include <stdint.h>

#include "as11_service_protocol.h"
#include "can_driver.h"
#include "large_byte_buffer.h"
#include "rpc_transport_ports.h"
#include "resmed_device_model.h"

namespace aircannect {

enum class As11ServiceTransactionError : uint8_t {
    None,
    Unavailable,
    InvalidRequest,
    RequestStatus,
    Busy,
    AllocationFailed,
    CanQueueFull,
    CanEnqueueFailed,
    FlowControlFailed,
    FlowControlOverflow,
    FlowControlTimeout,
    ProbeSilent,
    ReassemblyFailed,
    InvalidResponse,
    ResponseMismatch,
    ResponseTimeout,
};

const char *as11_service_transaction_error_name(
    As11ServiceTransactionError error);

enum class As11ServiceOwner : uint8_t {
    None,
    TcpBridge,
    ResmedOta,
};

class As11ServiceManager {
public:
    explicit As11ServiceManager(CanDriver &can) : can_(can) {}

    // Session ownership
    void set_available(bool available);
    void set_device_model(ResmedDeviceModel model) { model_ = model; }
    bool available() const {
        return available_ && model_ != ResmedDeviceModel::AirMini;
    }
    bool acquire(As11ServiceOwner owner);
    // Drain accepted TCP requests; abandon those still awaiting the first CTS.
    void release(As11ServiceOwner owner);
    bool owned_by(As11ServiceOwner owner) const { return owner_ == owner; }

    // Transaction lifecycle
    bool submit_packet(As11ServiceOwner owner,
                       std::unique_ptr<LargeByteBuffer> request,
                       bool enter_allowed,
                       uint32_t now_ms);
    void poll(uint32_t now_ms);
    void note_device_boot(uint32_t now_ms);
    void poll_preparation(RpcQuiescePort &rpc,
                          bool quiesce_ready,
                          bool quiesce_failed,
                          uint32_t now_ms);

    // CAN ingress
    void accept_can_frame(const RawCanFrame &frame, uint32_t now_ms);

    // Completion
    bool take_response(As11ServiceOwner owner,
                       std::shared_ptr<const LargeByteBuffer> &response,
                       bool &close_after_send,
                       As11ServicePacketHeader *header = nullptr);
    bool take_error(As11ServiceOwner owner,
                    As11ServiceTransactionError &error);
    bool pending() const;
    bool exclusive_requested() const {
        return session_exclusive_ || tcp_reset_boot_wait_;
    }
    As11ServiceTransactionError last_error() const { return error_; }

private:
    enum class State : uint8_t {
        Idle,
        RequestWaitingQuiesce,
        EntryWaitingQuiesce,
        EntryWaitingResetDrain,
        EntryProbing,
        WaitingRequestFlowControl,
        SendingRequestBlock,
        WaitingResponse,
        ReceivingResponse,
        ResponseReady,
        Failed,
    };

    // Request transmission
    bool begin_enter(const As11ServicePacketHeader &header,
                     uint32_t now_ms);
    bool begin_request(uint32_t now_ms);
    bool enqueue_frame(const As11IsoTpCanFrame &frame);
    bool enqueue_entry_burst();
    bool begin_entry_probe(uint32_t now_ms);
    bool send_entry_info_probe(uint32_t now_ms);
    void handle_request_flow_control(const RawCanFrame &frame,
                                     uint32_t now_ms);
    void pump_request(uint32_t now_ms);
    void finish_request(uint32_t now_ms);

    // Response reception
    void handle_response_frame(const RawCanFrame &frame,
                               uint32_t now_ms);
    bool send_response_flow_control();
    void handle_complete_response(size_t packet_size, uint32_t now_ms);
    bool translate_entry_info_response(
        const As11ServicePacketHeader &header,
        uint32_t now_ms);

    // Completion and failure
    bool publish_entry_response(uint8_t status,
                                const uint8_t *payload,
                                size_t payload_size,
                                bool close_after_send);
    void publish_entry_timeout();
    void release_entry_can_policy();
    void begin_tcp_reset_boot_wait(uint32_t now_ms);
    void clear_tcp_reset_boot_wait();
    static const char *state_name(State state);
    void fail(As11ServiceTransactionError error);
    void cancel();
    void clear_transaction();

    CanDriver &can_;

    std::unique_ptr<LargeByteBuffer> request_;
    As11IsoTpTransmitter transmitter_;

    std::unique_ptr<LargeByteBuffer> reassembly_buffer_;
    As11IsoTpReceiver receiver_;
    std::shared_ptr<const LargeByteBuffer> response_;
    As11ServicePacketHeader response_header_;

    uint32_t request_started_ms_ = 0;
    uint32_t phase_activity_ms_ = 0;
    uint32_t entry_started_ms_ = 0;
    uint32_t entry_deadline_ms_ = 0;
    uint32_t tcp_reset_started_ms_ = 0;
    uint32_t tcp_reset_deadline_ms_ = 0;
    uint32_t next_entry_probe_ms_ = 0;
    uint32_t next_request_frame_ms_ = 0;
    uint32_t request_st_min_ms_ = 0;
    uint16_t request_frame_count_ = 0;
    uint16_t response_frame_count_ = 0;
    uint16_t request_sequence_ = 0;
    uint16_t entry_sequence_ = 0;
    uint8_t request_command_ = 0;
    uint8_t entry_protocol_version_ = 0;
    As11ServiceTransactionError error_ =
        As11ServiceTransactionError::None;
    bool session_exclusive_ = false;
    bool release_pending_ = false;
    bool flow_control_seen_ = false;
    bool entry_info_pending_ = false;
    bool tcp_reset_boot_wait_ = false;
    bool close_after_response_ = false;
    bool available_ = true;
    ResmedDeviceModel model_ = ResmedDeviceModel::Unknown;
    As11ServiceOwner owner_ = As11ServiceOwner::None;
    State state_ = State::Idle;
};

}  // namespace aircannect
