#pragma once

#include "night_catalog_store_service.h"
#include "report_planner.h"
#include "storage_bounded_file_loader.h"

namespace aircannect {

// Resolve one saved publication on the report worker. The metadata owner
// distinguishes successive publications even when their generation is equal.
class ReportPublishedEdfLoader {
public:
    enum class Result { Waiting, Progress, Ready, Unavailable, Failed };

    bool matches(const ReportSignalStoreMetadata &metadata) const {
        return metadata.metadata && publication_.metadata().metadata == metadata.metadata;
    }
    Result poll(StorageReadPort &port, const ReportSignalStoreMetadata &metadata,
                const std::shared_ptr<const NightCatalog> &page);
    void cancel();
    void clear();

    const ReportPublishedEdf &publication() const { return publication_; }
    const std::shared_ptr<const NightCatalog> &sources() const { return sources_; }
    int64_t closed_before_ms() const { return closed_before_ms_; }

private:
    ReportPublishedEdf publication_;
    std::shared_ptr<const NightCatalog> sources_;
    int64_t closed_before_ms_ = 0;

    NightCatalogStoreService source_loader_;
    StorageBoundedFileLoader checkpoint_loader_;
};

}  // namespace aircannect
