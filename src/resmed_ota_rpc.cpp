#include "resmed_ota_rpc.h"

#include <cstring>

#include "as11_device_service.h"
#include "as11_rpc.h"
#include "board_can.h"
#include "runtime_clock.h"

namespace aircannect {

ResmedOtaRequest resmed_ota_request(const char *method, bool probe) {
    using Request = ResmedOtaRequest;
    if (!strcmp(method, "InitiateUpgrade")) return Request::Initiate;
    if (!strcmp(method, "UpgradeDataBlock")) return Request::Block;
    if (!strcmp(method, "CheckUpgradeFile")) return Request::Check;
    if (!strcmp(method, "ApplyUpgrade")) {
        return probe ? Request::ProbePlain : Request::Apply;
    }
    if (!strcmp(method, "ApplyAuthenticatedUpgrade")) {
        return probe ? Request::ProbeAuthenticated : Request::Apply;
    }
    return Request::None;
}

bool resmed_ota_result_true(RpcPayloadView payload) {
    JsonDocument doc;
    const DeserializationError error = deserializeJson(
        doc, payload.data() ? payload.data() : "", payload.size());

    return !error && doc["result"].is<bool>() && doc["result"].as<bool>();
}

bool resmed_air11_apply_accepted(RpcPayloadView payload) {
    JsonDocument doc;
    if (payload.empty() || deserializeJson(doc, payload.data(), payload.size())) return false;

    return !doc["error"] && doc["result"]["confirmResult"] == "MatchingFileUpgradeTriggered";
}

void ResmedApplicationReturn::arm(const As11DeviceService &device) {
    model_ = device.state().model();
    serial_ = device.state().serial_number();
    boot_revision_ = device.boot_revision();
}

void ResmedApplicationReturn::start(uint32_t now_ms) {
    wait_ = Wait::Boot;
    started_ms_ = now_ms;
}

ResmedApplicationReturn::Result ResmedApplicationReturn::poll(
    As11DeviceService &device, RpcRequestPort &rpc, uint32_t now_ms) {
    if (!active()) return Result::Waiting;
    if (millis_elapsed_at_least(now_ms, started_ms_, AC_RESMED_OTA_VERIFY_TIMEOUT_MS)) {
        return Result::Timeout;
    }

    // Only the device service can establish a boot. A transport reconnect
    // alone does not reset device identity or the previous runtime state.
    if (device.boot_revision() != boot_revision_) {
        boot_revision_ = device.boot_revision();
        device.request_identity_refresh(rpc, RpcSource::ResmedOta, now_ms);
        wait_ = Wait::Platform;
    }
    if (wait_ == Wait::Boot) return Result::Waiting;

    const auto &state = device.state();
    if (state.model() == ResmedDeviceModel::Unknown) return Result::Waiting;
    if (state.model() != model_) return Result::Mismatch;

    if (wait_ == Wait::Platform) {
        identity_revision_ = device.identity_revision();
        device.request_healthcheck(rpc, RpcSource::ResmedOta, now_ms);
        wait_ = Wait::Identity;
    }

    if (device.identity_revision() == identity_revision_) return Result::Waiting;
    if (state.software_identifier().empty() ||
        (!serial_.empty() && state.serial_number() != serial_)) {
        return Result::Mismatch;
    }

    // status_valid() is also set by the identity response. The runtime
    // state, cleared at boot, must independently have become known.
    if (state.therapy_state() == As11TherapyState::Unknown) return Result::Waiting;

    return Result::Returned;
}

void ResmedApplicationReturn::clear(As11DeviceService &device, RpcRequestPort &rpc,
                                    uint32_t now_ms) {
    if (active()) device.cancel_queries_for_source(rpc, RpcSource::ResmedOta, now_ms);
    *this = {};
}

void ResmedOtaPassthrough::observe_request(size_t client,
                                           JsonVariantConst request,
                                           uint32_t now_ms) {
    if (client >= AC_MAX_TCP_CLIENTS || !request["id"].is<uint32_t>()) return;

    const auto step = resmed_ota_request(request["method"] | "");
    if (step == ResmedOtaRequest::None) return;

    const bool long_request = step == ResmedOtaRequest::Check ||
                              step == ResmedOtaRequest::Apply;
    const uint32_t timeout = long_request ? AC_RESMED_OTA_VERIFY_TIMEOUT_MS
                                          : AC_RESMED_OTA_BLOCK_TIMEOUT_MS;

    Session &session = sessions_[client];
    session.pending = step;
    session.id = request["id"].as<uint32_t>();
    session.deadline_ms = nonzero_millis(now_ms + timeout);
}

void ResmedOtaPassthrough::observe_response(uint32_t id,
                                            RpcPayloadView payload,
                                            uint32_t now_ms) {
    for (auto &session : sessions_) {
        const auto step = session.pending;
        if (step == ResmedOtaRequest::None || session.id != id) continue;

        session.pending = ResmedOtaRequest::None;
        const bool finished = step == ResmedOtaRequest::Apply ||
            json_member_present(payload.data(), payload.size(), "error") ||
            (step != ResmedOtaRequest::Initiate && !resmed_ota_result_true(payload));

        // Keep the gap between CheckUpgradeFile and Apply quiet as well.
        session.deadline_ms = finished ? 0
            : nonzero_millis(now_ms + AC_RESMED_OTA_IDLE_TIMEOUT_MS);
        return;
    }
}

void ResmedOtaPassthrough::disconnect(size_t client) {
    if (client >= AC_MAX_TCP_CLIENTS) return;
    sessions_[client].pending = ResmedOtaRequest::None;
    sessions_[client].deadline_ms = 0;
}

void ResmedOtaPassthrough::reset() {
    for (size_t i = 0; i < AC_MAX_TCP_CLIENTS; ++i) disconnect(i);
}

void ResmedOtaPassthrough::poll(uint32_t now_ms) {
    for (size_t i = 0; i < AC_MAX_TCP_CLIENTS; ++i) {
        if (millis_deadline_reached(now_ms, sessions_[i].deadline_ms)) {
            disconnect(i);
        }
    }
}

bool ResmedOtaPassthrough::active() const {
    for (const auto &session : sessions_) {
        if (session.deadline_ms != 0) return true;
    }
    return false;
}

}  // namespace aircannect
