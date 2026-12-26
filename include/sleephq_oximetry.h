#pragma once

#include "oximetry_export_plan.h"

namespace aircannect {

class SleepHqOximetryPlan : public OximetryExportPlan {
public:
    static constexpr size_t UploadNameSize = sizeof("O2Ring 0000_YYYYMMDDhhmmss.csv");

    void upload_name(const char *path, char (&name)[UploadNameSize], SavedSensor saved = nullptr);
};

}  // namespace aircannect
