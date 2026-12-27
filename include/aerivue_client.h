#pragma once

#include <vector>

#include "cloud_import_client.h"

namespace aircannect {

using AerivueAccount = ExportAccount;
using AerivueImportId = ExportUuid;
using AerivueText = ExportText;

struct AerivueImportResult {
    enum class State { Receiving, Importing, Done, Failed, Missing };
    struct Recording {
        AerivueText name;
        bool imported = false;
        AerivueText error;
    };

    State state = State::Receiving;
    bool cpap = false;
    AerivueText error;
    std::vector<Recording, LargeAllocator<Recording>> recordings;

    const Recording *recording(const char *name) const;
};

class AerivueClient final : public CloudImportClient {
public:
    AerivueClient() : CloudImportClient("aerivue.app", "AERIVUE") {}

    bool check_account(const char *key, AerivueAccount &account,
                       const BackgroundOperationControl *operation = nullptr) override;

    bool create(const char *key, AerivueImportId &id,
                const BackgroundOperationControl &operation);
    bool upload(const char *key, const AerivueImportId &id,
                const ExportUpload &request, AerivueText &rejection);
    bool process(const char *key, const AerivueImportId &id,
                 const BackgroundOperationControl &operation);
    bool status(const char *key, const AerivueImportId &id,
                AerivueImportResult &result, const BackgroundOperationControl &operation);
};

}  // namespace aircannect
