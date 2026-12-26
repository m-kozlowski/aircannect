#include "sleephq_oximetry.h"
#include "oximetry_status.h"

#include <cstdio>
#include <cstring>
#include <ctime>

namespace aircannect {

void SleepHqOximetryPlan::upload_name(const char *path, char (&name)[UploadNameSize], SavedSensor saved) {
    name[0] = 0;
    OximetryArchiveFile kind;
    const auto *file = find(path, kind);
    if (!file) return;

    const auto &r = *file->record;
    const char *number = r.short_serial;
    OximetrySensorDevice sensor;
    if (!*number) {
        if (r.identity_conflict || !saved || strncmp(r.device, "ble-", 4)) return;
        sensor = saved(r.device);
        const auto advertised = sensor.number_in_name();
        if (advertised.empty()) return;
        number = advertised.data();
    }

    if (kind == OximetryArchiveFile::RingBin) {
        snprintf(name, sizeof(name), "%.14s-%.4s", r.id, number);
        return;
    }

    const time_t wall = r.start_ms / 1000 + int64_t(r.offset_minutes) * 60;
    tm local{};
    char stamp[15];
    if (gmtime_r(&wall, &local) && strftime(stamp, sizeof(stamp), "%Y%m%d%H%M%S", &local) == 14)
        snprintf(name, sizeof(name), "O2Ring %.4s_%s.csv", number, stamp);
}

}  // namespace aircannect
