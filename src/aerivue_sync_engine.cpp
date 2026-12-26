#include "aerivue_sync_engine.h"

#include <string.h>

#include "debug_log.h"
#include "runtime_clock.h"
#include "storage_export_plan.h"
#include "string_util.h"

namespace aircannect {

uint32_t AerivueSyncEngine::invalidate_account() {
    // The input publisher holds the task input lock. Zero means unchecked.
    auto next = requested_generation_.load() + 1;
    if (!next) ++next;
    requested_generation_.store(next);
    return next;
}

void AerivueSyncEngine::configure(const AerivueExportConfig &config, uint32_t generation) {
    config_ = config;
    if (generation == status_.config_generation) return;

    account_ = {};
    retry_attempt_ = 0;
    const bool online = status_.network_available;
    status_ = {};
    status_.network_available = online;
    status_.config_generation = generation;
    status_.enabled = config.enabled;
    status_.configured = config.enabled && config.key[0];
    status_.state = status_.configured ? ExportState::Idle : ExportState::Disabled;
}

bool AerivueSyncEngine::account_check_current() const {
    return background_operation_result_current(
        status_.config_generation, requested_generation_.load(), blocked_.load());
}

bool AerivueSyncEngine::check(AerivueClient &client, const char *key,
                              AerivueAccount &account, bool draft) {
    BackgroundOperationControl operation;
    operation.started_ms = millis();
    operation.timeout_ms = 30000;
    operation.ctx = this;

    if (draft) {
        operation.should_abort = [](void *ctx) {
            return static_cast<AerivueSyncEngine *>(ctx)->blocked_.load();
        };
    } else {
        operation.should_abort = [](void *ctx) {
            return !static_cast<AerivueSyncEngine *>(ctx)->account_check_current();
        };
    }

    return client.check_account(key, account, &operation);
}

ExportStep AerivueSyncEngine::test_connection(ExportConnectionTest &test) {
    auto &error = test.result.error;
    if (error[0]) return ExportStep::Idle;

    AerivueClient client;
    AerivueAccount draft;
    if (!check(client, test.config.aerivue.key, draft, true)) {
        copy_cstr(error, sizeof(error), client.last_error());
    }
    return ExportStep::Idle;
}

bool AerivueSyncEngine::request_check() {
    if (!status_.configured || status_.state == ExportState::Working) return false;

    // A check requested during Retry-After joins the scheduled retry.
    if (status_.retry_due_ms && !strcmp(status_.last_error, "http_429") &&
        !millis_deadline_reached(millis(), status_.retry_due_ms)) return true;

    status_.pending = true;
    status_.state = ExportState::Pending;
    status_.retry_due_ms = 0;
    return true;
}

bool AerivueSyncEngine::release_media() {
    // An account check owns no storage and can resume after USB.
    if (status_.state == ExportState::Working) status_.state = ExportState::Pending;
    return true;
}

void AerivueSyncEngine::fail_check(const AerivueClient &client) {
    const char *error = client.last_error();
    status_.state = ExportState::Error;
    status_.completed_check_generation = 0;
    copy_cstr(status_.last_error, sizeof(status_.last_error), error);

    uint32_t delay = 0;
    if (strcmp(error, "http_401") && strcmp(error, "http_403")) {
        delay = client.retry_after_ms();
        if (!delay) delay = export_retry_backoff_ms(retry_attempt_);
        if (retry_attempt_ < UINT8_MAX) ++retry_attempt_;
        status_.retry_due_ms = nonzero_millis(millis() + delay);
    }

    Log::logf(CAT_EXPORT, LOG_WARN,
              "[AERIVUE] check failed error=%s retry_ms=%lu\n",
              error, static_cast<unsigned long>(delay));
}

ExportStep AerivueSyncEngine::step() {
    if (millis_deadline_reached(millis(), status_.retry_due_ms)) request_check();
    if (!status_.pending) return ExportStep::Idle;

    if (!status_.network_available || blocked_.load()) {
        status_.state = ExportState::Pending;
        return ExportStep::Waiting;
    }
    if (status_.state == ExportState::Pending) {
        status_.state = ExportState::Working;
        return ExportStep::Working;
    }

    AerivueClient client;
    AerivueAccount account;
    const bool ok = check(client, config_.key, account, false);

    if (!account_check_current()) {
        status_.state = ExportState::Pending;
        return ExportStep::Waiting;
    }

    status_.pending = false;
    if (!ok) {
        fail_check(client);
        return ExportStep::Idle;
    }

    account_ = account;
    retry_attempt_ = 0;
    status_.completed_check_generation = status_.config_generation;
    status_.last_check_epoch = storage_export_current_epoch_seconds_or_zero();
    status_.state = ExportState::Idle;
    status_.last_error[0] = 0;
    Log::logf(CAT_EXPORT, LOG_INFO, "[AERIVUE] check ok\n");
    return ExportStep::Idle;
}

}  // namespace aircannect
