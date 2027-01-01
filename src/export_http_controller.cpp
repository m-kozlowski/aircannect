#include "export_http_controller.h"

#include "http_route_registry.h"

#include <algorithm>

#include "http_export_target.h"
#include "background_work_coordinator.h"
#include "report_task.h"
#include "ble_sensor_source.h"
#include "oximetry_archive.h"
#include "http_response_utils.h"
#include "json_util.h"
#include "large_text_buffer.h"

namespace aircannect {
namespace {

template <class Status>
void append_sync_json(LargeTextBuffer &json, const Status &status, bool enabled) {
    json_add_bool(json, "ok", true, false);
    json_add_string(json, "state", export_state_name(status.state));
    if (status.wait_reason) json_add_string(json, "wait_reason", status.wait_reason);
    json_add_bool(json, "enabled", enabled);
    json_add_bool(json, "configured", status.configured);
    json_add_bool(json, "network_available", status.network_available);
    json_add_bool(json, "pending", status.pending);
    json_add_bool(json, "check_deferred", status.check_deferred);
    json_add_string(json, "error", status.last_error);
    json_add_string(json, "current_path", status.current_path);

    json_add_uint64(json, "started_ms", status.started_ms);
    json_add_uint64(json, "updated_ms", status.updated_ms);
    json_add_uint64(json, "retry_due_ms", status.retry_due_ms);
    json_add_uint64(json, "last_failure_epoch", status.last_failure_epoch);

    json_add_uint64(json, "files_uploaded", status.files_uploaded);
    json_add_uint64(json, "bytes_uploaded", status.bytes_uploaded);
    json_add_uint64(json, "last_check_epoch", status.last_check_epoch);
    json_add_uint64(json, "last_sync_epoch", status.last_sync_epoch);
    json_add_uint64(json, "last_sync_files_uploaded", status.last_sync_files_uploaded);
    json_add_uint64(json, "last_sync_bytes_uploaded", status.last_sync_bytes_uploaded);
}

template <class Status>
void append_file_counts(LargeTextBuffer &json, const Status &status) {
    json_add_uint64(json, "files_seen", status.files_seen);
    json_add_uint64(json, "files_skipped", status.files_skipped);
    json_add_uint64(json, "files_failed", status.files_failed);
    json_add_uint64(json, "last_sync_files_seen", status.last_sync_files_seen);
    json_add_uint64(json, "last_sync_files_failed", status.last_sync_files_failed);
    json_add_uint64(json, "retry_attempt", status.retry_attempt);
    json_add_string(json, "pending_reason", status.pending_reason);
}

void append_file_sync_json(LargeTextBuffer &json, const StorageSyncStatus &status) {
    append_sync_json(json, status, status.enabled);
    append_file_counts(json, status);
    json_add_string(json, "endpoint", status.endpoint);
    json_add_bool(json, "checking", status.manual_check && status.state == ExportState::Working);
    json_add_bool(json, "last_run_verify", status.last_run_verify);
    json_add_bool(json, "last_run_reconcile", status.last_run_reconcile);
    json_add_uint64(json, "last_sync_files_skipped", status.last_sync_files_skipped);
    json_add_uint64(json, "last_verify_epoch", status.last_verify_epoch);
    json_add_uint64(json, "last_verify_files_seen", status.last_verify_files_seen);
    json_add_uint64(json, "last_reconcile_epoch", status.last_reconcile_epoch);
    json_add_uint64(json, "last_reconcile_files_seen", status.last_reconcile_files_seen);
    json_add_string(json, "last_failure_error", status.last_failure_error);
}

void append_sleephq_sync_json(LargeTextBuffer &json,
                              const ExportSleepHqStatusSnapshot &snapshot) {
    const auto &status = snapshot.sync;
    append_sync_json(json, status, snapshot.enabled);
    append_file_counts(json, status);
    json_add_bool(json, "checking", status.checking);
    json_add_string(json, "configured_team_id", snapshot.sleephq_team_id);
    json_add_string(json, "device_id", snapshot.sleephq_device_id);
    json_add_string(json, "masks_error", status.masks ? status.masks->error : "");
    json += ",\"masks\":";
    if (status.masks && !status.masks->error[0]) {
        json += "[";
        bool first = true;
        for (const auto &mask : status.masks->entries) {
            if (!first) json += ",";
            first = false;
            json += "{";
            json_add_uint64(json, "id", mask.id, false);
            json_add_string(json, "name", mask.name);
            json += "}";
        }
        json += "]";
    } else {
        json += "null";
    }

    json_add_int(json, "team_id", static_cast<long>(status.team_id));
    json_add_int(json, "import_id", static_cast<long>(status.import_id));
    json_add_string(json, "import_status", status.import_status);
    json_add_int(json, "rejected_days", status.rejected_days);
    json_add_int(json, "first_rejected_day", status.first_rejected_day);
    json_add_int(json, "failed_oximetry_files", status.failed_oximetry_files);
    json_add_int(json, "first_failed_oximetry_day", status.first_failed_oximetry_day);
    json_add_int(json, "invalid_journals", status.invalid_journals);
    json_add_int(json, "first_invalid_day", status.first_invalid_day);
    json_add_int(json, "undated_journals", status.undated_journals);
}

void append_cloud_json(LargeTextBuffer &json, const CloudSyncStatus &status) {
    append_sync_json(json, status, status.enabled);
    json_add_bool(json, "ready", status.config_generation &&
                  status.completed_check_generation == status.config_generation);
    json_add_bool(json, "checking", status.checking);

    const auto &active = status.activity;
    if (status.state == ExportState::Working && active.phase) {
        json_add_string(json, "phase", active.phase);
        if (*active.day) json_add_string(json, "day", active.day);
        if (*active.previous_day) json_add_string(json, "previous_day", active.previous_day);
        if (active.file_number) json_add_uint64(json, "file_number", active.file_number);
        if (active.file_count) json_add_uint64(json, "file_count", active.file_count);
    }

    if (status.oximetry_requires_premium) json_add_bool(json, "oximetry_requires_premium", true);
    json_add_string(json, "rejected_day", status.cpap_refusal.day);
    json_add_string(json, "rejected_reason", status.cpap_refusal.reason);
    json_add_string(json, "rejected_oximetry_day", status.oximetry_refusal.day);
    json_add_string(json, "rejected_oximetry_reason", status.oximetry_refusal.reason);
}

bool send_status_json(AsyncWebServerRequest *request, LargeTextBuffer &json) {
    if (json.overflowed()) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"status_alloc\"}");
        return false;
    }

    AsyncWebServerResponse *response = nullptr;
    if (!http_prepare_json_response(json, response)) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"response_alloc\"}");
        return false;
    }

    request->send(response);
    return true;
}

}  // namespace

bool ExportHttpController::begin(BackgroundWorkCoordinator &coordinator, ReportTask &reports, BleSensorSource &sensors) {
    reports_ = &reports;
    sensors_ = &sensors;
    coordinator_ = &coordinator;
    return true;
}

void ExportHttpController::register_routes(HttpRouteRegistry &server) {
    server.on(AsyncURIMatcher::exact("/api/export/start"), HTTP_POST,
              [this](AsyncWebServerRequest *request) {
        send_request(request, ExportOperation::Sync);
    });

    server.on(AsyncURIMatcher::exact("/api/export/check"), HTTP_POST,
              [this](AsyncWebServerRequest *request) {
        send_request(request, ExportOperation::Check);
    });

    server.on(AsyncURIMatcher::exact("/api/export/verify"), HTTP_POST,
              [this](AsyncWebServerRequest *request) {
        send_request(request, ExportOperation::Reconcile);
    });

    server.on(AsyncURIMatcher::exact("/api/export/status"), HTTP_GET,
              [this](AsyncWebServerRequest *request) {
        send_status(request);
    });
}

bool ExportHttpController::build_status_snapshot(LargeTextBuffer &json) {
    if (!snapshot_) snapshot_.reset(LargeObject::create<ExportStatusSnapshot>());
    if (!coordinator_ || !snapshot_ || !coordinator_->endpoint_status_snapshot(*snapshot_)) {
        return false;
    }

    const auto &status = *snapshot_;
    json.clear();
    json = "{\"smb\":{";
    append_file_sync_json(json, status.smb);
    json += "},\"nfs\":{";
    append_file_sync_json(json, status.nfs);
    json += "},\"sleephq\":{";
    append_sleephq_sync_json(json, status.sleephq);
    json += "},\"aerivue\":{";
    append_cloud_json(json, status.aerivue);
    json += "},\"breathingroom\":{";
    append_cloud_json(json, status.breathingroom);

    if (status.test.id) {
        json += "},\"test\":{";
        json_add_uint64(json, "id", status.test.id, false);
        json_add_uint64(json, "team_id", status.test.team_id);
        json_add_string(json, "error", status.test.error);
    }
    json += "}}";
    return !json.overflowed();
}

void ExportHttpController::send_request(AsyncWebServerRequest *request,
                                        ExportOperation operation) const {
    const auto *target = http_export_target(request);
    if (!target || !target->backend.rule(operation, ExportReason::Manual)) {
        request->send(400, "application/json", "{\"ok\":false,\"error\":\"invalid_target\"}");
        return;
    }

    const auto endpoint = target->backend.id;
    if (!coordinator_) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"sync_unavailable\"}");
        return;
    }

    const char *error = nullptr;
    if (!coordinator_->request({endpoint, operation, ExportReason::Manual}, &error)) {
        if (!error) error = operation == ExportOperation::Check ? "check_not_ready" : "sync_not_ready";

        auto response = http_json_error_response(409, error);
        if (response) request->send(response.release());
        else request->send(503);
        return;
    }

    request->send(endpoint == ExportEndpoint::SleepHq ? 200 : 202, "application/json",
                  "{\"ok\":true,\"queued\":true}");
}

void ExportHttpController::send_status(AsyncWebServerRequest *request) const {
    const auto *target = http_export_target(request);
    if (!target) {
        request->send(400, "application/json", "{\"ok\":false,\"error\":\"invalid_target\"}");
        return;
    }

    if (!coordinator_) {
        request->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"sync_unavailable\"}");
        return;
    }

    const auto endpoint = target->backend.id;
    const bool account = endpoint != ExportEndpoint::Smb && endpoint != ExportEndpoint::Nfs;
    LargeTextBuffer json;
    json.reserve(1536);
    json = "{";
    if (endpoint == ExportEndpoint::SleepHq) {
        append_sleephq_sync_json(json, coordinator_->sleephq_snapshot());
    } else if (account) {
        append_cloud_json(json, coordinator_->cloud_status(endpoint));
    } else {
        append_file_sync_json(json, coordinator_->file_status(endpoint));
    }

    if (account && request->hasParam("sources") && !append_oximetry_sources(json)) {
        request->send(503);
        return;
    }
    json += '}';
    (void)send_status_json(request, json);
}

bool ExportHttpController::append_oximetry_sources(LargeTextBuffer &json) const {
    json += ",\"oximetry_sources\":[";
    OximetrySensorDevice known[AC_OXIMETRY_SENSOR_MAX_KNOWN];
    const size_t count = sensors_->known_sensors(known, AC_OXIMETRY_SENSOR_MAX_KNOWN);
    std::vector<std::string, LargeAllocator<std::string>> ids;
    auto add = [&](const char *id, const char *label) {
        if (strcmp(id, "udp") == 0 || std::find(ids.begin(), ids.end(), id) != ids.end()) return;
        if (!ids.empty()) json += ',';
        ids.emplace_back(id);
        json += '{';
        json_add_string(json, "id", id, false);
        json_add_string(json, "name", label[0] ? label : id);
        json += '}';
    };
    try {
        char id[17];
        for (size_t i = 0; i < count; ++i)
            if (oximetry_ble_source(known[i].addr, id)) add(id, known[i].name);
        const auto devices = reports_->oximetry_devices();
        if (devices) for (const auto &entry : devices->entries)
            add(entry.device, entry.serial);
    } catch (const std::bad_alloc &) {
        return false;
    }
    json += ']';
    return true;
}

}  // namespace aircannect
