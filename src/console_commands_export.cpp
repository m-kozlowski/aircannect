#include "console_commands.h"

#include <stdio.h>

#include "export_backends.h"
#include "background_work_coordinator.h"
#include "management_console_utils.h"
#include "storage_export_plan.h"
#include "string_util.h"

namespace aircannect {
namespace {

void print_uint64(Print &out, uint64_t value) {
    char buffer[24];
    snprintf(buffer, sizeof(buffer), "%llu",
             static_cast<unsigned long long>(value));
    out.print(buffer);
}

template <class Status>
void print_state(Print &out, const Status &status) {
    out.print("state=");
    out.print(export_state_name(status.state));
    out.print(" configured=");
    out.print(status.configured ? "yes" : "no");
    out.print(" network=");
    out.print(status.network_available ? "yes" : "no");
    out.print(" pending=");
    out.print(status.pending ? "yes" : "no");
    if (status.wait_reason) {
        out.print(" wait=");
        out.print(status.wait_reason);
    }
}

template <class Status>
void print_account_times(Print &out, const Status &status) {
    out.print(" last_check=");
    print_uint64(out, status.last_check_epoch);
    out.print(" last_sync=");
    print_uint64(out, status.last_sync_epoch);
    out.print(" last_failure=");
    print_uint64(out, status.last_failure_epoch);
    out.print(" error=");
    out.print(status.last_error[0] ? status.last_error : "--");
}

template <class Status>
void print_transfer(Print &out, const Status &status) {
    out.print(" bytes=");
    print_uint64(out, status.bytes_uploaded);
    out.print(" current=");
    out.print(status.current_path[0] ? status.current_path : "--");
    out.println();
}

void print_file_status(Print &out, BackgroundWorkCoordinator &exports, ExportEndpoint endpoint) {
    const auto status = exports.file_status(endpoint);
    print_state(out, status);

    out.print(" reason=");
    out.print(status.pending_reason[0] ? status.pending_reason : "--");
    if (const char *reason = exports.reconcile_block_reason()) {
        out.print(" verify_unavailable=");
        out.print(reason);
    }
    out.print(" endpoint=");
    out.print(status.endpoint[0] ? "set" : "--");
    if (endpoint == ExportEndpoint::Smb) {
        out.print(" user=");
        out.print(status.user_set ? "set" : "--");
    }

    out.print(" last_check=");
    print_uint64(out, status.last_check_epoch);
    out.print(" last_verify=");
    print_uint64(out, status.last_verify_epoch);
    out.print(" last_sync=");
    print_uint64(out, status.last_sync_epoch);
    out.print(" last_failure=");
    print_uint64(out, status.last_failure_epoch);
    out.print(" error=");
    if (status.last_error[0]) {
        out.print(status.last_error);
    } else if (!status.manual_check && status.last_failure_error[0]) {
        out.print(status.last_failure_error);
    } else {
        out.print("--");
    }
    out.print(" files=");
    out.print(static_cast<unsigned>(status.files_uploaded));
    out.print("/");
    out.print(static_cast<unsigned>(status.files_seen));
    out.print(" skipped=");
    out.print(static_cast<unsigned>(status.files_skipped));
    out.print(" failed=");
    out.print(static_cast<unsigned>(status.files_failed));
    print_transfer(out, status);
}

void print_sleephq_status(Print &out, BackgroundWorkCoordinator &exports) {
    const auto status = exports.sleephq_snapshot().sync;
    print_state(out, status);

    out.print(" reason=");
    out.print(status.pending_reason[0] ? status.pending_reason : "--");
    out.print(" team_id=");
    if (status.team_id) {
        out.print(static_cast<unsigned long>(status.team_id));
    } else {
        out.print("--");
    }
    print_account_times(out, status);

    out.print(" rejected_days=");
    out.print(status.rejected_days);
    out.print(" first_rejected_day=");
    out.print(status.first_rejected_day);
    out.print(" failed_oximetry_files=");
    out.print(status.failed_oximetry_files);
    out.print(" first_failed_oximetry_day=");
    out.print(status.first_failed_oximetry_day);
    out.print(" invalid_journals=");
    out.print(status.invalid_journals);
    out.print(" first_invalid_day=");
    out.print(status.first_invalid_day);
    out.print(" undated_journals=");
    out.print(status.undated_journals);
    out.print(" import=");
    if (status.import_id) {
        out.print(static_cast<unsigned long>(status.import_id));
    } else {
        out.print("--");
    }
    out.print(" files=");
    out.print(static_cast<unsigned>(status.files_uploaded));
    out.print("/");
    out.print(static_cast<unsigned>(status.files_seen));
    out.print(" skipped=");
    out.print(static_cast<unsigned>(status.files_skipped));
    print_transfer(out, status);
}

void print_cloud_status(Print &out, const CloudSyncStatus &status) {
    print_state(out, status);
    print_account_times(out, status);

    const auto refusal = [&](const char *name, const CloudRefusal &record) {
        if (!record.reason[0]) return;
        out.print(name);
        out.print(record.day[0] ? record.day : "--");
        out.print(" reason=");
        out.print(record.reason);
    };

    if (status.oximetry_requires_premium) out.print(" oximetry=premium_required");
    refusal(" rejected_cpap=", status.cpap_refusal);
    refusal(" rejected_oximetry=", status.oximetry_refusal);
    out.print(" files=");
    out.print(static_cast<unsigned>(status.files_uploaded));
    print_transfer(out, status);
}

struct SyncCommand {
    const ExportBackendDefinition &backend;
    const char *tag;
};

constexpr SyncCommand destinations[] = {
    {SMB_EXPORT_DEFINITION, "SMB"},
    {NFS_EXPORT_DEFINITION, "NFS"},
    {SLEEPHQ_EXPORT_DEFINITION, "SLEEPHQ"},
    {AERIVUE_EXPORT_DEFINITION, "AERIVUE"},
    {BREATHINGROOM_EXPORT_DEFINITION, "BR"},
};

void handle_destination(Print &out, const SyncCommand &target, const String &action,
                        BackgroundWorkCoordinator &exports) {
    out.print("[");
    out.print(target.tag);
    out.print("] ");

    const auto endpoint = target.backend.id;
    if (!action.length() || action == "status") {
        switch (endpoint) {
            case ExportEndpoint::Smb:
            case ExportEndpoint::Nfs:
                return print_file_status(out, exports, endpoint);
            case ExportEndpoint::SleepHq:
                return print_sleephq_status(out, exports);
            case ExportEndpoint::Aerivue:
            case ExportEndpoint::BreathingRoom:
                return print_cloud_status(out, exports.cloud_status(endpoint));
        }
    }

    ExportRequest request{endpoint, ExportOperation::Sync, ExportReason::Manual};
    const auto *sync = target.backend.rule(ExportOperation::Sync, ExportReason::Manual);
    const bool by_day = sync && sync->scope == ExportScope::OptionalDay;

    if (action == "check") {
        request.operation = ExportOperation::Check;
        out.print("check ");
    } else if (action == "verify" && target.backend.rule(ExportOperation::Reconcile, ExportReason::Manual)) {
        request.operation = ExportOperation::Reconcile;
        out.print("verify ");
    } else if (action == "run") {
        out.print("sync ");
    } else if (by_day && action.startsWith("run ")) {
        String day = action.substring(4);
        trim_inplace(day);

        if (!storage_export_is_datalog_day_name(day.c_str())) {
            out.println("bad day; use YYYYMMDD");
            return;
        }

        copy_cstr(request.day, sizeof(request.day), day.c_str());
        out.print("sync day=");
        out.print(day);
        out.print(" ");
    } else {
        out.println(by_day ? "use status, check or run [YYYYMMDD]"
                           : "use status, check, verify or run");
        return;
    }

    const char *error = nullptr;
    const bool queued = exports.request(request, &error);
    out.println(queued ? "queued" : error ? error : "rejected");
}

void handle_sync(Print &out, String rest, BackgroundWorkCoordinator &exports) {
    trim_inplace(rest);
    to_lower_inplace(rest);

    if (!rest.length() || rest == "status") {
        for (const auto &target : destinations) handle_destination(out, target, rest, exports);
        return;
    }

    int position = 0;
    String endpoint;
    if (!parse_console_arg(rest, position, endpoint)) return;

    String action = rest.substring(position);
    trim_inplace(action);

    for (const auto &target : destinations) {
        if (endpoint == target.backend.name) return handle_destination(out, target, action, exports);
    }

    print_unknown_command(out, "SYNC", "sync status, sync smb ..., sync nfs ..., "
                                       "sync sleephq ..., sync aerivue ..., sync breathingroom ...");
}

}  // namespace

ExportConsoleCommands::ExportConsoleCommands(BackgroundWorkCoordinator &exports)
    : exports_(exports) {}

bool ExportConsoleCommands::execute(const String &command,
                                    const String &rest,
                                    Print &out,
                                    ConsoleCommandSession &session) {
    (void)session;

    if (command == "sync") {
        handle_sync(out, rest, exports_);
        return true;
    }
    return false;
}

}  // namespace aircannect
