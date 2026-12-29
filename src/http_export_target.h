#pragma once

#include <ESPAsyncWebServer.h>

#include "app_config_registry.h"
#include "export_backends.h"

namespace aircannect {

// Both saved destinations and wizard drafts use the backend's public name.
struct HttpExportTarget {
    const ExportBackendDefinition &backend;
    AppConfigGroup group;
};

inline const HttpExportTarget *http_export_target(AsyncWebServerRequest *request) {
    static constexpr HttpExportTarget targets[] = {
        {SMB_EXPORT_DEFINITION, AppConfigGroup::Smb},
        {NFS_EXPORT_DEFINITION, AppConfigGroup::Nfs},
        {SLEEPHQ_EXPORT_DEFINITION, AppConfigGroup::SleepHq},
        {AERIVUE_EXPORT_DEFINITION, AppConfigGroup::Aerivue},
        {BREATHINGROOM_EXPORT_DEFINITION, AppConfigGroup::BreathingRoom},
    };

    const AsyncWebParameter *selected = nullptr;
    for (size_t i = 0; i < request->params(); ++i) {
        const auto *param = request->getParam(i);
        if (param->name() != "target") continue;
        if (selected || param->isPost() || param->isFile()) return nullptr;
        selected = param;
    }

    if (!selected) return nullptr;
    for (const auto &target : targets) {
        if (selected->value() == target.backend.name) return &target;
    }
    return nullptr;
}

}  // namespace aircannect
