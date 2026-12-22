#pragma once

#include <optional>
#include <stdint.h>
#include <string>

#include "as11_event_frame.h"
#include "as11_therapy_state.h"
#include "rpc_payload.h"
#include "resmed_bootloader.h"
#include "resmed_device_model.h"

namespace aircannect {

enum class As11Availability : uint8_t {
    Unknown,
    Available,
    Unavailable,
};

enum class As11WarmupState : uint8_t {
    Unknown,
    Inactive,
    Active,
};

class As11DeviceState {
public:
    void reset();
    void poll(uint32_t now_ms);

    // Device presence
    bool set_availability(As11Availability availability, uint32_t now_ms);
    As11Availability availability() const { return availability_; }
    bool available() const {
        return availability_ == As11Availability::Available;
    }
    static const char *availability_name(As11Availability availability);

    // Incoming payloads
    bool apply_status_get_response(RpcPayloadView payload,
                                   uint32_t now_ms);
    bool apply_datetime_response(RpcPayloadView payload,
                                 uint32_t now_ms,
                                 int64_t request_epoch_ms = 0,
                                 int64_t response_epoch_ms = 0,
                                 uint32_t request_ms = 0,
                                 uint32_t response_ms = 0);
    bool apply_activity_event_frame(const As11EventFrame &frame,
                                    uint32_t now_ms);

    // Locally initiated therapy transitions
    void mark_therapy_command_sent(const std::string &method,
                                   uint32_t now_ms);
    void mark_therapy_command_response(const std::string &method,
                                       bool is_error,
                                       uint32_t now_ms);
    void mark_therapy_command_timeout(const std::string &method,
                                      uint32_t now_ms);
    void clear_pending_therapy_command(const char *reason, uint32_t now_ms);

    // Cache freshness
    bool status_valid() const { return status_valid_; }
    uint32_t status_updated_ms() const { return status_updated_ms_; }
    bool clock_valid() const { return clock_valid_; }
    uint32_t clock_sample_ms() const { return clock_sample_ms_; }
    bool clock_offset_valid() const { return clock_offset_valid_; }
    int64_t clock_offset_ms() const { return clock_offset_ms_; }
    bool estimate_device_epoch_ms(uint32_t now_ms, int64_t &epoch_ms) const;

    // Optional Air11 boot information
    const ResmedBootloaderInfo &bootloader() const { return bootloader_; }
    uint32_t bootloader_revision() const { return bootloader_revision_; }
    bool awaiting_openfgbl() const { return pending_bootloader_.has_value(); }
    void invalidate_bootloader() {
        pending_bootloader_.reset();
        bootloader_ = {};
        ++bootloader_revision_;
    }
    void apply_bootloader_response(RpcPayloadView payload);

    // Identity and runtime facts
    const std::string &serial_number() const { return serial_number_; }
    const std::string &product_name() const { return product_name_; }
    const std::string &software_identifier() const {
        return software_identifier_;
    }
    bool stock_warmup_supported() const { return stock_warmup_supported_; }
    const std::string &bootloader_identifier() const {
        return bootloader_identifier_;
    }
    const std::string &active_therapy_profile() const {
        return active_therapy_profile_;
    }
    const std::string &mhr() const { return mhr_; }
    bool platform_id_valid() const { return platform_id_valid_; }
    int32_t platform_id() const { return platform_id_; }
    ResmedDeviceModel model() const {
        return platform_id_valid_ ? resmed_device_model(platform_id_)
                                  : ResmedDeviceModel::Unknown;
    }
    bool variant_id_valid() const { return variant_id_valid_; }
    int32_t variant_id() const { return variant_id_; }
    bool timezone_offset_valid() const { return timezone_offset_valid_; }
    int32_t timezone_offset_minutes() const {
        return timezone_offset_minutes_;
    }

    // Activity and therapy state
    const std::string &rop() const { return rop_; }
    const std::string &last_activity_event() const {
        return last_activity_event_;
    }
    const std::string &last_activity_event_report_time() const {
        return last_activity_event_report_time_;
    }
    uint32_t last_activity_event_ms() const {
        return last_activity_event_ms_;
    }
    const std::string &last_therapy_transition_event() const {
        return last_therapy_transition_event_;
    }
    const std::string &last_therapy_transition_report_time() const {
        return last_therapy_transition_report_time_;
    }
    uint32_t last_therapy_transition_ms() const {
        return last_therapy_transition_ms_;
    }
    As11TherapyState last_therapy_transition_state() const {
        return last_therapy_transition_state_;
    }
    As11TherapyState therapy_state() const { return therapy_state_; }
    As11WarmupState warmup_state() const { return warmup_state_; }
    uint32_t warmup_revision() const { return warmup_revision_; }
    void invalidate_warmup();
    bool therapy_command_pending() const {
        return pending_therapy_target_ != As11TherapyTarget::None;
    }
    As11TherapyTarget pending_therapy_target() const {
        return pending_therapy_target_;
    }
    const std::string &last_therapy_command_status() const {
        return last_therapy_command_status_;
    }
    const std::string &device_datetime() const { return device_datetime_; }

    // helpers
    static bool is_therapy_command_method(const std::string &method);
    static const char *therapy_state_name(As11TherapyState state);
    static const char *therapy_target_name(As11TherapyTarget target);

private:
    void update_fg_state(const std::string &value, uint32_t now_ms);
    void update_rop(const std::string &value, uint32_t now_ms);
    void confirm_pending_if_matched(uint32_t now_ms);
    void update_warmup(As11WarmupState state);

    As11Availability availability_ = As11Availability::Unknown;

    bool status_valid_ = false;
    uint32_t status_updated_ms_ = 0;

    bool clock_valid_ = false;
    uint32_t clock_sample_ms_ = 0;
    int64_t clock_device_epoch_ms_ = 0;
    bool clock_offset_valid_ = false;
    int64_t clock_offset_ms_ = 0;

    std::string serial_number_;
    std::string product_name_;
    std::string software_identifier_;
    bool stock_warmup_supported_ = false;
    std::string bootloader_identifier_;
    ResmedBootloaderInfo bootloader_;
    std::optional<ResmedBootloaderInfo> pending_bootloader_;
    uint32_t bootloader_revision_ = 0;
    std::string active_therapy_profile_;
    std::string mhr_;
    bool platform_id_valid_ = false;
    int32_t platform_id_ = 0;
    bool variant_id_valid_ = false;
    int32_t variant_id_ = 0;
    bool timezone_offset_valid_ = false;
    int32_t timezone_offset_minutes_ = 0;

    std::string rop_;
    As11TherapyState therapy_state_ = As11TherapyState::Unknown;
    As11WarmupState warmup_state_ = As11WarmupState::Unknown;
    uint32_t warmup_revision_ = 0;
    As11TherapyState runtime_event_state_ = As11TherapyState::Unknown;
    uint32_t runtime_event_subscription_id_ = 0;
    std::string last_activity_event_;
    std::string last_activity_event_report_time_;
    uint32_t last_activity_event_ms_ = 0;
    std::string last_therapy_transition_event_;
    std::string last_therapy_transition_report_time_;
    uint32_t last_therapy_transition_ms_ = 0;
    As11TherapyState last_therapy_transition_state_ = As11TherapyState::Unknown;

    std::string device_datetime_;

    As11TherapyTarget pending_therapy_target_ = As11TherapyTarget::None;
    uint32_t pending_therapy_since_ms_ = 0;
    std::string last_therapy_command_status_;
};

}  // namespace aircannect
