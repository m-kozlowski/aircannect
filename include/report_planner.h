#pragma once

#include <memory>
#include <stdint.h>

#include "large_byte_buffer.h"
#include "report_read_plan.h"
#include "report_signal_store.h"

namespace aircannect {

static constexpr int64_t REPORT_SOURCE_EDGE_TOLERANCE_MS = 15000;

struct ReportBuildCheckpointView;

struct ReportPlanRequest {
    ReportArtifactKey artifact;
    uint32_t signal_mask = 0;
    uint8_t event_mask = 0;

    bool valid() const;
};

enum class ReportPlanStatus : uint8_t {
    Ready,
    InvalidRequest,
    NightMissing,
    StaleRevision,
    InvalidCatalog,
    AllocationFailed,
};

struct ReportPlanResult {
    ReportPlanStatus status = ReportPlanStatus::InvalidRequest;
    std::shared_ptr<const ReportReadPlan> plan;

    bool ready() const {
        return status == ReportPlanStatus::Ready && plan != nullptr;
    }
};

// A published plot needs only the progress section of its checkpoint.
// Keep the backing bytes with the decoded entries that borrow their paths.
class ReportPublishedEdf {
public:
    ReportPlanStatus open(const ReportSignalStoreMetadata &metadata,
                          const ReportBuildCheckpointView &checkpoint);
    const ReportSignalStoreMetadata &metadata() const { return metadata_; }

private:
    friend class ReportPlanner;
    ReportSignalStoreMetadata metadata_;
    std::shared_ptr<const LargeByteBuffer> bytes_;
    ReportSourceProgressReader progress_;
};

class ReportPlanner {
public:
    static ReportPlanResult build(
        const ReportPlanRequest &request,
        std::shared_ptr<const NightCatalog> catalog);

    // Metadata ordinals, as in ReportSignalStoreNightView::track(). The
    // returned plan borrows only from its retained catalog. A window in a
    // session gap is a successful plan with no operations.
    static ReportPlanResult published_edf(
        const ReportPublishedEdf &publication,
        std::shared_ptr<const NightCatalog> catalog,
        NightCatalogTimeRange window,
        const uint16_t *track_indices,
        size_t track_count);

    // Use the accepted prefix of an append. The resumed plan pins both
    // the current catalog and the original checkpoint bytes.
    static ReportPlanResult published_prefix(
        const ReportReadPlan &resumed,
        const ReportSourceProgressReader &previous,
        const ReportSignalStoreNightView &metadata, uint16_t track);

    static std::shared_ptr<const LargeByteBuffer> capture_progress(
        const ReportReadPlan &prepared,
        int64_t closed_before_ms);

    // Resume a full plan returned by build(), retaining the saved byte owner.
    static ReportPlanResult resume(
        std::shared_ptr<const ReportReadPlan> full,
        std::shared_ptr<const LargeByteBuffer> progress,
        ReportSourceProgressReader *previous = nullptr,
        const ReportSignalStoreNightView *published = nullptr,
        SourceRevision append_base = {});

private:
    struct PublishedWindow;

    static ReportPlanResult prepare_published(
        const ReportSignalStoreNightView &metadata,
        const ReportSourceProgressReader &progress,
        std::shared_ptr<const NightCatalog> catalog,
        ReportArtifactKey artifact, NightCatalogTimeRange window,
        const uint16_t *track_indices, size_t track_count);

    static ReportPlanResult prepare(
        const ReportPlanRequest &request,
        std::shared_ptr<const NightCatalog> catalog,
        const PublishedWindow *published);
};

}  // namespace aircannect
