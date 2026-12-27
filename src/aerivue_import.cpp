#include "aerivue_import.h"

#include <algorithm>
#include <strings.h>

#include "crc32.h"
#include "hex_util.h"
#include "large_json_allocator.h"
#include "oximetry_archive.h"
#include "storage_read_port.h"
#include "string_util.h"

namespace aircannect {
namespace {

using Outcome = AerivueBatch::Outcome;
constexpr const char *Phases[] = {"planned", "receiving", "processing", "done", "failed"};
constexpr const char *Outcomes[] = {
    "pending", "stored", "confirmed", "rejected", "deferred", "import_failed"
};

template<class T, size_t N>
bool read_enum(JsonVariantConst field, const char *const (&names)[N], T &value) {
    for (size_t i = 0; i < N; ++i) {
        if (field == names[i]) {
            value = static_cast<T>(i);
            return true;
        }
    }
    return false;
}

bool account_problem(const char *message) {
    // The API can refuse a valid recording until the account has a time zone.
    return strcasestr(message, "time zone") || strcasestr(message, "timezone") ||
           strcasestr(message, "time_zone");
}

bool belongs_to_batch(const AerivueBatch &batch, const char *path) {
    if (!storage_user_path_valid(path)) return false;
    if (batch.oximetry()) {
        std::string_view source, suffix, id;
        return oximetry_archive_path(path, source, suffix) && source == batch.source &&
               suffix.substr(0, 8) == batch.day &&
               oximetry_recording_file(source, suffix, id) != OximetryArchiveFile::Other;
    }

    char date[9]{};
    if (storage_export_datalog_day_from_descendant(path, date, sizeof(date))) {
        return !strcmp(batch.day, date) && path[strlen(AC_STORAGE_EXPORT_DATALOG_PREFIX) + 8] == '/';
    }

    for (const char *root : AC_STORAGE_IMPORT_ROOT_FILES) {
        if (!strcmp(path, root)) return true;
    }
    return storage_export_path_starts_with(path, AC_STORAGE_EXPORT_SETTINGS_PREFIX);
}

}  // namespace

bool AerivueBatch::select(const char *date, const char *oximetry_source) {
    if (!files.empty() || !date || !oximetry_source ||
        (*date && !storage_export_is_datalog_day_name(date)) ||
        (*oximetry_source && (!*date || !oximetry_source_valid(oximetry_source)))) return false;

    copy_cstr(day, sizeof(day), date);
    copy_cstr(source, sizeof(source), oximetry_source);
    return true;
}

bool AerivueBatch::add(const char *local_path, const char *upload_name, uint64_t offset) {
    if (!local_path || !belongs_to_batch(*this, local_path)) return false;

    const auto *local = storage_basename_from_path(local_path);
    if (!upload_name) upload_name = local;
    if (!storage_valid_child_name(upload_name) || strchr(upload_name, '"') ||
        strlen(upload_name) >= AC_STORAGE_NAME_MAX ||
        (!oximetry() && (offset || strcmp(upload_name, local)))) return false;

    for (const auto &file : files) {
        if (!strcmp(path(file), local_path) || (oximetry() && !strcmp(name(file), upload_name))) return false;
    }

    const auto location = paths.file(local_path, upload_name);
    auto &file = files.emplace_back();
    file.location = location;
    file.offset = offset;
    return true;
}

void AerivueBatch::folder(const File &file, char (&out)[AC_STORAGE_PATH_MAX]) const {
    if (oximetry()) {
        snprintf(out, sizeof(out), "OXIMETRY/%s", day);
        return;
    }

    const char *local = path(file);
    const size_t length = strrchr(local, '/') - local;
    if (length) memcpy(out, local + 1, length - 1);
    out[length ? length - 1 : 0] = 0;
}

const char *AerivueImport::phase_name() const {
    return Phases[static_cast<size_t>(phase)];
}

void AerivueImport::finish(const AerivueImportResult &result) {
    phase = result.state == AerivueImportResult::State::Failed ? Phase::Failed : Phase::Done;
    for (auto &file : batch.files) {
        if (file.outcome == Outcome::Rejected) continue;

        if (phase == Phase::Failed) {
            file.reason = result.error;
        } else if (file.outcome != Outcome::Stored) {
            // bytesReceived is cumulative, including retransmissions.
            file.reason = "no_file_reply";
        } else if (!batch.oximetry()) {
            if (result.cpap) {
                file.outcome = Outcome::Confirmed;
                continue;
            }
            file.reason = "missing_cpap_result";
        } else {
            const auto *match = result.recording(batch.name(file));
            if (match && match->imported) {
                file.outcome = Outcome::Confirmed;
                continue;
            }
            if (match && !match->error.empty()) {
                file.reason = match->error;
                file.outcome = account_problem(file.reason.c_str()) ? Outcome::Deferred : Outcome::Rejected;
                continue;
            }
            file.reason = "missing_recording_result";
        }

        file.outcome = phase == Phase::Failed && !account_problem(file.reason.c_str())
            ? Outcome::ImportFailed : Outcome::Deferred;
    }
}

AerivueText AerivueImport::rejection_key(const AerivueBatch::File *file) const {
    // An individual refusal follows the file. Failure of an entire import
    // must not exclude common files such as STR.edf from a different night.
    const auto version = [this](const AerivueBatch::File &item) {
        const auto digest = StorageDayReceipt::file_digest(batch.path(item), item.hash);
        // A file over the size limit has no content hash.
        return *item.hash ? digest : digest ^ (item.size - item.offset);
    };

    uint64_t digest = file ? version(*file) : StorageDayReceipt::file_digest(batch.day, batch.source);
    if (!file) {
        for (const auto &item : batch.files) digest += version(item);
    }

    char key[StorageDayReceipt::SubmissionKeySize];
    if (!StorageDayReceipt::submission_key(key, digest, firmware.c_str())) return {};
    return key;
}

std::shared_ptr<const LargeByteBuffer> AerivueImport::encode(const char *account) const {
    LargeJsonAllocator allocator;
    JsonDocument doc(&allocator);
    doc["v"] = 1;
    doc["account"] = account;
    doc["id"] = id.text;
    doc["phase"] = phase_name();
    doc["firmware"] = firmware.c_str();
    doc["kind"] = batch.oximetry() ? "oximetry" : "cpap";
    doc["day"] = batch.day;
    doc["source"] = batch.source;

    auto list = doc["files"].to<JsonArray>();
    for (const auto &file : batch.files) {
        auto row = list.add<JsonObject>();
        row["path"] = batch.path(file);
        row["name"] = batch.name(file);
        row["offset"] = file.offset;
        row["size"] = file.size;
        row["mtime"] = file.modified;
        row["hash"] = file.hash;
        row["state"] = Outcomes[static_cast<size_t>(file.outcome)];
        if (!file.reason.empty()) row["reason"] = file.reason.c_str();
    }

    if (doc.overflowed()) return {};
    const size_t size = measureJson(doc);
    if (size > AC_STORAGE_PREPARED_READ_MAX_BYTES - 9) return {};

    auto bytes = LargeByteBuffer::allocate(size + 9);
    if (!bytes) return {};
    auto *json = bytes->data() + 9;
    if (serializeJson(doc, json, size) != size) return {};

    // Catch torn records and corruption that still parses as valid JSON.
    snprintf(reinterpret_cast<char *>(bytes->data()), 9, "%08lx",
             static_cast<unsigned long>(crc32_ieee(json, size)));
    bytes->data()[8] = '\n';
    return LargeByteBuffer::freeze(std::move(bytes));
}

AerivueImport::Decode AerivueImport::decode(const char *account, const LargeByteBuffer &bytes) try {
    if (bytes.size() <= 9 || bytes.data()[8] != '\n') return Decode::Damaged;
    const auto *json = bytes.data() + 9;
    const size_t size = bytes.size() - 9;
    char expected[9];
    snprintf(expected, sizeof(expected), "%08lx", static_cast<unsigned long>(crc32_ieee(json, size)));
    if (memcmp(bytes.data(), expected, 8)) return Decode::Damaged;

    LargeJsonAllocator allocator;
    JsonDocument doc(&allocator);
    const auto error = deserializeJson(doc, json, size);
    if (allocator.allocation_failed() || error == DeserializationError::NoMemory) return Decode::OutOfMemory;
    if (error || doc["v"] != 1 || doc["account"] != account ||
        !read_enum(doc["phase"], Phases, phase) ||
        !batch.select(doc["day"].as<const char *>(), doc["source"].as<const char *>()) ||
        doc["kind"] != (batch.oximetry() ? "oximetry" : "cpap")) return Decode::Damaged;

    const auto uuid = doc["id"].as<JsonString>();
    if (!uuid || (uuid.size() && !id.assign(uuid.c_str(), uuid.size())) ||
        (phase == Phase::Planned && uuid.size()) || (!uuid.size() && !terminal() &&
        phase != Phase::Planned)) return Decode::Damaged;

    firmware = doc["firmware"] | "";
    if (firmware.empty() || firmware.size() + 17 >= StorageDayReceipt::SubmissionKeySize ||
        strpbrk(firmware.c_str(), "\r\n\t")) return Decode::Damaged;

    for (const auto row : doc["files"].as<JsonArrayConst>()) {
        if (!row["name"].is<const char *>() || !row["size"].is<uint64_t>() ||
            !row["mtime"].is<uint64_t>() || !row["offset"].is<uint64_t>() ||
            !batch.add(row["path"].as<const char *>(), row["name"].as<const char *>(),
                       row["offset"].as<uint64_t>())) return Decode::Damaged;

        auto &file = batch.files.back();
        file.size = row["size"].as<uint64_t>();
        file.modified = row["mtime"].as<uint64_t>();
        file.reason = row["reason"] | "";
        if (!read_enum(row["state"], Outcomes, file.outcome) || file.offset > file.size) return Decode::Damaged;

        const auto hash = row["hash"].as<JsonString>();
        if (hash.size() == 32 && hex_text_valid(hash.c_str(), 32)) {
            copy_cstr(file.hash, sizeof(file.hash), hash.c_str());
        } else if (file.outcome != Outcome::Rejected) return Decode::Damaged;

        if (file.outcome == Outcome::ImportFailed && phase != Phase::Failed) return Decode::Damaged;
        if (file.outcome == Outcome::Rejected || file.outcome == Outcome::Deferred ||
            file.outcome == Outcome::ImportFailed) {
            if (file.reason.empty()) return Decode::Damaged;
        } else if (file.size - file.offset > batch.file_limit()) return Decode::Damaged;

        if ((terminal() && (file.outcome == Outcome::Pending || file.outcome == Outcome::Stored)) ||
            (!terminal() && (file.outcome == Outcome::Deferred || file.outcome == Outcome::Confirmed)) ||
            (phase == Phase::Processing && file.outcome == Outcome::Pending) ||
            (phase == Phase::Planned && file.outcome == Outcome::Stored) ||
            (phase == Phase::Failed && file.outcome == Outcome::Confirmed)) return Decode::Damaged;
    }

    return batch.files.empty() ? Decode::Damaged : Decode::Valid;
} catch (const std::bad_alloc &) {
    return Decode::OutOfMemory;
}

}  // namespace aircannect
