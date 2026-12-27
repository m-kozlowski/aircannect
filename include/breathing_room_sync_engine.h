#pragma once

#include "breathing_room_client.h"
#include "cloud_sync_engine.h"

namespace aircannect {

class BreathingRoomSyncEngine final : public CloudSyncEngine {
public:
    BreathingRoomSyncEngine()
        : CloudSyncEngine("BR", "/aircannect/sync/breathingroom", &ExportEndpointConfig::breathingroom,
                          StorageExportPlannerScope::BreathingRoom) {}

private:
    CloudImportClient &client() override { return client_; }
    bool pair_with_previous_day(const StorageExportInventory &day) const override;
    bool select_files(bool recovered) override;
    ExportStep transfer() override;

    struct Upload;
    ExportStep upload(bool roots_only);
    ExportStep poll_sessions();
    ExportStep verify_sessions();
    ExportStep finish(const char *error = nullptr);

    ExportStep upload_recording();
    ExportStep stop_recordings();

    BreathingRoomClient client_;
};

}  // namespace aircannect
