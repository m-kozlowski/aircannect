#include "report_published_edf_loader.h"

#include <cstring>

#include "report_build_checkpoint.h"

namespace aircannect {

ReportPublishedEdfLoader::Result ReportPublishedEdfLoader::poll(
    StorageReadPort &port, const ReportSignalStoreMetadata &metadata,
    const std::shared_ptr<const NightCatalog> &page) {
    if (matches(metadata)) return Result::Ready;
    if (publication_.metadata().metadata) clear();

    const auto &night = metadata.view.night;
    if (!sources_) {
        const auto *row = page ? page->find(night.sleep_day) : nullptr;
        if (!row || row->source_revision != night.source_revision || !night.checkpoint_slot) {
            return Result::Unavailable;
        }

        if (!row->sources_external) {
            sources_ = page;
            return Result::Progress;
        }

        if (!source_loader_.active()) {
            if (!source_loader_.begin(port)) return Result::Failed;
            const auto result = source_loader_.request_load_night(*row, night.generation, StorageReadLane::Report);
            if (result == OperationAdmission::Busy) return Result::Waiting;
            if (result != OperationAdmission::Accepted) return Result::Failed;
            return Result::Progress;
        }

        const bool worked = source_loader_.poll();
        if (source_loader_.active()) return worked ? Result::Progress : Result::Waiting;
        if (source_loader_.status().state != NightCatalogStoreState::Ready) {
            const auto status = source_loader_.status();
            if (status.unusable_sources() || strcmp(status.error, "night_catalog_sources_revision_mismatch") == 0) {
                return Result::Unavailable;
            }
            return Result::Failed;
        }

        sources_ = source_loader_.take_snapshot();
        const auto *loaded = sources_ ? sources_->find(night.sleep_day) : nullptr;
        if (!loaded || loaded->source_revision != row->source_revision ||
            loaded->source_flags != row->source_flags) return Result::Unavailable;
        return Result::Progress;
    }

    if (!checkpoint_loader_.status().active()) {
        char path[AC_STORAGE_PATH_MAX];
        if (!report_build_checkpoint_path(night.sleep_day, night.generation,
                                          night.checkpoint_slot, path, sizeof(path))) {
            return Result::Unavailable;
        }

        checkpoint_loader_.begin(port);
        const auto result = checkpoint_loader_.start(
            path, ReportBuildCheckpointCodec::MaxBytes, night.generation, StorageReadLane::Report, true);

        if (result == OperationAdmission::Busy) return Result::Waiting;
        if (result != OperationAdmission::Accepted) return Result::Failed;
        return Result::Progress;
    }

    const bool worked = checkpoint_loader_.poll();
    if (checkpoint_loader_.status().active()) return worked ? Result::Progress : Result::Waiting;

    const auto loaded = checkpoint_loader_.status();
    if (loaded.state == StorageBoundedFileLoadState::Missing ||
        strcmp(loaded.error, "storage_file_size_invalid") == 0) {
        return Result::Unavailable;
    }
    const auto bytes = checkpoint_loader_.take_completed();
    if (!bytes) return Result::Failed;

    ReportBuildCheckpointView checkpoint;
    if (!ReportBuildCheckpointCodec::decode(bytes->data(), bytes->size(), checkpoint)) {
        return Result::Unavailable;
    }
    const auto status = publication_.open(metadata, checkpoint);
    if (status == ReportPlanStatus::AllocationFailed) return Result::Failed;
    if (status != ReportPlanStatus::Ready) return Result::Unavailable;

    closed_before_ms_ = checkpoint.closed_before_ms;
    return Result::Ready;
}

void ReportPublishedEdfLoader::cancel() {
    checkpoint_loader_.reset();
    source_loader_.cancel();
    if (!publication_.metadata().metadata) {
        publication_ = {};
        sources_.reset();
        closed_before_ms_ = 0;
    }
}

void ReportPublishedEdfLoader::clear() {
    publication_ = {};
    cancel();
}

}  // namespace aircannect
