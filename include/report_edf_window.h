#pragma once

#include <atomic>
#include <memory>

#include "night_catalog_store_service.h"
#include "prepared_byte_transfer.h"
#include "report_executor.h"
#include "report_planner.h"
#include "storage_bounded_file_loader.h"

namespace aircannect {

struct ReportEdfWindowRequest {
    static constexpr size_t MaxTracks = 3;
    NightCatalogTimeRange range;
    uint16_t tracks[MaxTracks]{};
    size_t track_count = 0;
};

// HTTP may continue draining the last bytes after the report worker has
// released every storage ticket and admitted another window.
class ReportEdfWindow {
public:
    enum class State { Preparing, Ready, Unavailable, Stale, Failed };

    State state() const { return state_.load(); }
    size_t size() const { return size_; }
    bool cache_hit() const { return cache_hit_; }
    PreparedByteTransfer transfer;

private:
    friend class ReportEdfWindowService;
    std::shared_ptr<LargeByteBuffer> bytes_;
    std::atomic<State> state_{State::Preparing};
    size_t size_ = 0;
    bool cache_hit_ = false;
};

class ReportEdfWindowService : private ReportExecutionSink {
public:
    // ReportTask serializes submitters. Only the report worker services
    // storage and changes the cached publication.
    OperationAdmission submit(const ReportSignalStoreMetadata &metadata,
                              std::shared_ptr<const NightCatalog> page,
                              const ReportEdfWindowRequest &request,
                              std::shared_ptr<ReportEdfWindow> &out);
    bool busy() const { return busy_.load(); }
    bool poll(StorageReadPort &port, uint32_t now_ms);
    void forget_media();

private:
    using State = ReportEdfWindow::State;

    bool load_sources(StorageReadPort &port);
    bool load_checkpoint(StorageReadPort &port, uint32_t now_ms);
    bool start(StorageReadPort &port);
    bool finish(State state);

    bool measure(const ReportReadPlan &plan);
    bool emit(const void *src, size_t length);
    bool ready(bool *progressed) override;
    bool accept_series_span(uint16_t, const ReportSeriesDescriptor &series,
                            const EdfReportSeriesSpan &span) override;
    bool end_record() override;
    bool accept_series(uint16_t, const ReportSeriesDescriptor &,
                       const ReportSeriesSample &) override { return false; }
    bool accept_event(uint16_t, const ReportEventRecord &) override { return false; }

    std::atomic<bool> busy_{false};
    ReportEdfWindowRequest request_;
    ReportSignalStoreMetadata metadata_;
    std::shared_ptr<const NightCatalog> page_;
    std::shared_ptr<ReportEdfWindow> output_;

    ReportPublishedEdf publication_;
    std::shared_ptr<const NightCatalog> sources_;
    NightCatalogStoreService source_loader_;
    StorageBoundedFileLoader checkpoint_loader_;

    ReportExecutor executor_;
    ReportSignalStoreTrack tracks_[ReportEdfWindowRequest::MaxTracks];
    uint32_t started_ms_ = 0;
    size_t record_bytes_ = 0;
    size_t emitted_ = 0;
};

}  // namespace aircannect
