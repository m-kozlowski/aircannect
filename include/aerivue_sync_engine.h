#pragma once

#include <atomic>

#include "aerivue_client.h"
#include "export_endpoint.h"
#include "export_endpoint_config.h"
#include "export_step.h"

namespace aircannect {

struct AerivueSyncStatus {
    ExportState state = ExportState::Disabled;
    bool enabled = false;
    bool configured = false;
    bool network_available = false;
    bool pending = false;
    uint32_t config_generation = 0;
    uint32_t completed_check_generation = 0;
    uint64_t last_check_epoch = 0;
    uint32_t retry_due_ms = 0;
    char last_error[96] = {};
};

class AerivueSyncEngine {
public:
    // These two signals can arrive while the export worker is in TLS.
    uint32_t invalidate_account();
    void set_runtime_blocked(bool blocked) { blocked_.store(blocked); }

    // Only the export worker accesses the configuration and status.
    void configure(const AerivueExportConfig &config, uint32_t generation);
    void set_network_available(bool available) { status_.network_available = available; }
    const AerivueSyncStatus &status() const { return status_; }

    bool request_check();
    ExportStep test_connection(ExportConnectionTest &test);
    ExportStep step();
    bool release_media();

private:
    bool account_check_current() const;
    bool check(AerivueClient &client, const char *key, AerivueAccount &account,
               bool draft);
    void fail_check(const AerivueClient &client);

    std::atomic<uint32_t> requested_generation_{1};
    std::atomic<bool> blocked_{true};
    AerivueExportConfig config_;
    AerivueAccount account_;
    AerivueSyncStatus status_;
    uint8_t retry_attempt_ = 0;
};

}  // namespace aircannect
