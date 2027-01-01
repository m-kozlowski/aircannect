#pragma once

#include <atomic>
#include <optional>

#include "cloud_import.h"
#include "cloud_import_client.h"
#include "export_endpoint.h"
#include "export_endpoint_config.h"
#include "export_step.h"
#include "oximetry_export_plan.h"
#include "storage_export_inventory_session.h"
#include "storage_stream_reader.h"

namespace aircannect {

struct CloudRefusal {
    char day[9]{};
    char reason[192]{};
};

struct CloudSyncActivity {
    const char *phase = nullptr;
    char day[9]{};
    char previous_day[9]{};
    uint32_t file_number = 0;  // One-based, only for steps that handle one file at a time.
    uint32_t file_count = 0;
};

struct CloudSyncStatus {
    ExportState state = ExportState::Disabled;
    const char *wait_reason = nullptr;  // Static code, only while waiting.
    bool enabled = false;
    bool configured = false;
    bool network_available = false;
    bool pending = false;
    bool shares_turn = false;
    bool durable_state_pending = false;
    uint32_t config_generation = 0;
    uint32_t completed_check_generation = 0;

    bool checking = false;
    bool check_deferred = false;  // A manual check must wait for the retry deadline.
    uint32_t started_ms = 0;
    uint32_t updated_ms = 0;
    uint64_t last_check_epoch = 0;
    uint64_t last_sync_epoch = 0;
    uint64_t last_failure_epoch = 0;
    uint32_t retry_due_ms = 0;
    char last_error[96] = {};

    CloudSyncActivity activity;
    char current_path[AC_STORAGE_PATH_MAX]{};
    uint32_t files_uploaded = 0;
    uint64_t bytes_uploaded = 0;
    uint32_t last_sync_files_uploaded = 0;
    uint64_t last_sync_bytes_uploaded = 0;
    CloudRefusal cpap_refusal;
    CloudRefusal oximetry_refusal;

    uint32_t oximetry_generation = 0;
    bool prefer_oximetry_bin = false;
    bool oximetry_requires_premium = false;
    uint32_t oximetry_deadline = 0;
};

class CloudSyncEngine {
public:
    void begin(StorageScanPort &scan, StorageReadPort &read, StorageStreamPort &stream,
               StorageAtomicWritePort &write, StoragePathPort &path);
    void set_oximetry_sources(OximetryExportPlan::DayProvider originals,
                              OximetryExportPlan::SavedSensor saved_sensor);

    // These signals can arrive while the export worker is in TLS.
    uint32_t invalidate_account();
    void set_runtime_block(const char *reason) { runtime_block_.store(reason); }
    void cancel_automatic_sync() { cancel_automatic_.store(true); }

    // Only the export worker accesses the configuration and status.
    void configure(const CloudExportConfig &config, uint32_t generation);
    void set_network_available(bool available) { status_.network_available = available; }
    const CloudSyncStatus &status() const { return status_; }

    bool request_check();
    ExportStep test_connection(ExportConnectionTest &test);
    bool request_sync(const ExportRequest &request);
    // An explicit selection follows recovery of the previous import.
    bool request_import(CloudBatch selection = {});
    ExportStep step(bool yield_turn = false);
    bool release_media();

protected:
    using Settings = CloudExportConfig ExportEndpointConfig::*;
    CloudSyncEngine(const char *tag, const char *root, Settings settings,
                    StorageExportPlannerScope scope)
        : tag_(tag), root_(root), settings_(settings), scope_(scope) {}
    ~CloudSyncEngine() = default;

    virtual CloudImportClient &client() = 0;
    virtual bool pair_with_previous_day(const StorageExportInventory &) const { return false; }
    virtual bool select_files(bool /*recovered*/) { return true; }
    virtual bool take_request() { return true; }
    virtual ExportStep transfer() = 0;

    enum class Work {
        Check, Read, Decode, Quarantine, Select, PlanCatalog, PlanDay, Plan,
        OximetryDay, OximetrySource, OximetryFile, Catalog, Day, Inspect,
        Create, Upload, Process, Status, VerifyMissing, Receipts, Remove
    };
    enum class JournalSlot { PostTherapy, Main };

    bool current() const;
    BackgroundOperationControl operation(bool draft = false);
    void queue_run();
    ExportStep step_once(bool yield_turn);
    CloudSyncActivity activity() const;
    ExportStep check_account();
    ExportStep next(Work work);
    ExportStep preempt();
    ExportStep stop_with_error(const char *error, uint64_t delay, bool defer_check);
    ExportStep fail(const char *error, uint64_t delay = 0);
    ExportStep remote_failure();
    ExportStep complete();
    ExportStep finish_sync();
    void note_refusal(const char *reason);
    void note_saved_refusal(const StorageExportInventory::RejectedFile &file);
    void reset_run();

    void reset_import(JournalSlot slot);
    ExportStep advance_journal();
    ExportStep load();
    ExportStep decode();
    ExportStep checkpoint(Work next);
    ExportStep persist();
    ExportStep select();
    ExportStep load_plan();
    ExportStep plan();
    ExportStep prepare_batch();

    void rearm_oximetry();
    ExportStep oximetry_day();
    ExportStep oximetry_source();
    ExportStep oximetry_file();
    ExportStep collect_recording(const StorageExportInventoryEntryView &entry);

    ExportStep inventory();
    ExportStep inspect();
    const StorageExportInventory &select_inventory(const CloudBatch::File &file);
    void configure_stream(StorageStreamReader &reader, const CloudBatch::File &file);
    bool hash_file(const CloudBatch::File &file, char (&hash)[33]);
    ExportStep receipts();

    static constexpr uint32_t PollMs = 2000;
    const char *tag_;
    const char *root_;
    Settings settings_;
    StorageExportPlannerScope scope_;
    std::atomic<uint32_t> requested_generation_{1};
    std::atomic<const char *> runtime_block_{"startup"};
    std::atomic<bool> cancel_automatic_{false};
    CloudExportConfig config_;
    ExportAccount account_;
    CloudSyncStatus status_;
    Work work_ = Work::Check;
    bool resume_after_check_ = false;
    uint8_t retry_attempt_ = 0;
    char recovered_through_[9]{};
    uint32_t poll_due_ = 0;
    uint32_t poll_started_ = 0;

    // Storage operations are serialized with the network step that needs them.
    StorageStreamPort *stream_ = nullptr;
    StorageExportInventorySession inventory_;
    std::shared_ptr<const StorageExportInventory> other_day_;
    StorageFileClient io_;
    StoragePreparedFile prepared_;
    std::unique_ptr<LargeByteBuffer> reading_;
    size_t cursor_ = 0;
    char account_dir_[AC_STORAGE_PATH_MAX]{};
    char journal_path_[AC_STORAGE_PATH_MAX]{};
    char state_dir_[AC_STORAGE_PATH_MAX]{};
    char error_[AC_STORAGE_ERROR_MAX]{};

    // The request survives a retry. The planner holds only this run's cursor.
    std::optional<ExportRequest> sync_;
    StorageExportPlanner planner_;
    OximetryExportPlan::DayProvider originals_ = nullptr;
    OximetryExportPlan::SavedSensor saved_sensor_ = nullptr;
    uint32_t oximetry_generation_ = 0;
    std::optional<OximetryExportPlan> oximetry_;

    CloudBatch selection_;
    JournalSlot journal_slot_ = JournalSlot::PostTherapy;
    CloudImport journal_;
    bool saved_ = false;
    bool selected_ = false;
    bool preparing_ = false;
    bool changed_ = false;
    bool refreshed_str_ = false;
    bool deferred_ = false;
    bool saw_refusal_ = false;
    std::shared_ptr<const LargeByteBuffer> writing_;
    char receipt_path_[AC_STORAGE_PATH_MAX]{};
    uint32_t receipt_files_ = 0;
    uint64_t receipt_bytes_ = 0;
};

}  // namespace aircannect
