#pragma once

#include "aerivue_client.h"
#include "cloud_sync_engine.h"

namespace aircannect {

class AerivueSyncEngine final : public CloudSyncEngine {
public:
    AerivueSyncEngine()
        : CloudSyncEngine("AERIVUE", "/aircannect/sync/aerivue", &ExportEndpointConfig::aerivue,
                          StorageExportPlannerScope::Aerivue) {}

private:
    CloudImportClient &client() override { return client_; }
    bool take_request() override;
    ExportStep transfer() override;
    ExportStep upload();
    ExportStep remote_status();
    ExportStep verify_missing();
    void finish(const AerivueImportResult &result);

    AerivueClient client_;
    uint32_t last_budget_ms_ = 0;
    uint32_t request_debt_ms_ = 0;
};

}  // namespace aircannect
