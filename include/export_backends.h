#pragma once

#include "export_backend.h"

namespace aircannect {

class StorageSyncEngine;
class SleepHqSyncEngine;
class AerivueSyncEngine;

extern const ExportBackendDefinition SMB_EXPORT_DEFINITION;
extern const ExportBackendDefinition NFS_EXPORT_DEFINITION;
extern const ExportBackendDefinition SLEEPHQ_EXPORT_DEFINITION;
extern const ExportBackendDefinition AERIVUE_EXPORT_DEFINITION;

ExportBackendDefinition file_export_definition(ExportEndpoint id);
// The registry and published snapshots borrow the definition.
ExportBackend make_export_backend(StorageSyncEngine &engine,
                                  const ExportBackendDefinition &definition);
ExportBackend make_export_backend(StorageSyncEngine &, const ExportBackendDefinition &&) = delete;
ExportBackend make_export_backend(SleepHqSyncEngine &engine);
ExportBackend make_export_backend(AerivueSyncEngine &engine);

}  // namespace aircannect
