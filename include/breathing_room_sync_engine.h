#pragma once

#include "breathing_room_client.h"
#include "cloud_sync_engine.h"

namespace aircannect {

class BreathingRoomSyncEngine final : public CloudSyncEngine {
public:
    BreathingRoomSyncEngine()
        : CloudSyncEngine("BR", "/aircannect/sync/breathingroom", &ExportEndpointConfig::breathingroom) {}

private:
    CloudImportClient &client() override { return client_; }
    ExportStep transfer() override { return fail("unsupported_operation"); }

    BreathingRoomClient client_;
};

}  // namespace aircannect
