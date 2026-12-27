#pragma once

#include <stddef.h>

#include "sleephq_protocol.h"

namespace aircannect {

struct AppConfigData;

static constexpr size_t AC_SMB_EXPORT_ENDPOINT_MAX = 161;
static constexpr size_t AC_SMB_EXPORT_USER_MAX = 65;
static constexpr size_t AC_SMB_EXPORT_PASSWORD_MAX = 129;

struct SmbExportConfig {
    bool enabled = false;
    char endpoint[AC_SMB_EXPORT_ENDPOINT_MAX] = {};
    char user[AC_SMB_EXPORT_USER_MAX] = {};
    char password[AC_SMB_EXPORT_PASSWORD_MAX] = {};

    bool operator==(const SmbExportConfig &other) const;
};

struct NfsExportConfig {
    bool enabled = false;
    char host[96] = {};
    char export_path[161] = {};
    char directory[128] = {};
    uint32_t uid = 65534;
    uint32_t gid = 65534;

    bool operator==(const NfsExportConfig &other) const;
};

static constexpr size_t AC_FILE_EXPORT_ENDPOINT_MAX =
    sizeof(NfsExportConfig::host) + sizeof(NfsExportConfig::export_path) +
    sizeof(NfsExportConfig::directory);
static_assert(AC_FILE_EXPORT_ENDPOINT_MAX >= AC_SMB_EXPORT_ENDPOINT_MAX);

struct SleepHqExportConfig {
    bool enabled = true;
    char client_id[AC_SLEEPHQ_SECRET_MAX] = {};
    char client_secret[AC_SLEEPHQ_SECRET_MAX] = {};
    char team_id[AC_SLEEPHQ_ID_MAX] = {};
    char device_id[AC_SLEEPHQ_ID_MAX] = {};
    char mask_id[AC_SLEEPHQ_ID_MAX] = {};
    char oximetry_source[33] = {};
    bool prefer_oximetry_bin = false;
};

struct CloudExportConfig {
    bool enabled = false;
    char key[193] = {};
    char oximetry_source[33] = {};
    bool prefer_oximetry_bin = false;

    bool same_account(const CloudExportConfig &other) const;
    bool operator==(const CloudExportConfig &other) const;
};

struct ExportEndpointConfig {
    SmbExportConfig smb;
    SleepHqExportConfig sleephq;
    NfsExportConfig nfs;
    CloudExportConfig aerivue;
    CloudExportConfig breathingroom;
};

struct ExportConnectionResult {
    uint32_t id = 0;
    uint32_t team_id = 0;
    char error[AC_SLEEPHQ_ERROR_MAX] = {};
};

// Owned by one Check command. Only the result can enter a status snapshot.
struct ExportConnectionTest {
    ExportEndpointConfig config;
    uint32_t started_ms = 0;
    ExportConnectionResult result;
};

ExportEndpointConfig make_export_endpoint_config(const AppConfigData &config);
bool export_endpoint_config_equal(const ExportEndpointConfig &left,
                                  const ExportEndpointConfig &right);

}  // namespace aircannect
