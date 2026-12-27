#include "export_endpoint_config.h"

#include <string.h>

#include "app_config.h"
#include "string_util.h"

namespace aircannect {

ExportEndpointConfig make_export_endpoint_config(
    const AppConfigData &config) {
    ExportEndpointConfig out;

    out.smb.enabled = config.smb_enabled;
    copy_cstr(out.smb.endpoint,
              sizeof(out.smb.endpoint),
              config.smb_endpoint.c_str());
    copy_cstr(out.smb.user,
              sizeof(out.smb.user),
              config.smb_user.c_str());
    copy_cstr(out.smb.password,
              sizeof(out.smb.password),
              config.smb_password.c_str());

    out.nfs.enabled = config.nfs_enabled;
    copy_cstr(out.nfs.host, sizeof(out.nfs.host), config.nfs_host.c_str());
    copy_cstr(out.nfs.export_path, sizeof(out.nfs.export_path), config.nfs_export.c_str());
    copy_cstr(out.nfs.directory, sizeof(out.nfs.directory), config.nfs_dir.c_str());
    out.nfs.uid = config.nfs_uid;
    out.nfs.gid = config.nfs_gid;

    out.sleephq.enabled = config.sleephq_enabled;
    copy_cstr(out.sleephq.client_id,
              sizeof(out.sleephq.client_id),
              config.sleephq_client_id.c_str());
    copy_cstr(out.sleephq.client_secret,
              sizeof(out.sleephq.client_secret),
              config.sleephq_client_secret.c_str());
    copy_cstr(out.sleephq.team_id,
              sizeof(out.sleephq.team_id),
              config.sleephq_team_id.c_str());
    copy_cstr(out.sleephq.device_id,
              sizeof(out.sleephq.device_id),
              config.sleephq_device_id.c_str());
    copy_cstr(out.sleephq.mask_id,
              sizeof(out.sleephq.mask_id),
              config.sleephq_mask_id.c_str());
    copy_cstr(out.sleephq.oximetry_source, sizeof(out.sleephq.oximetry_source),
              config.sleephq_oximetry_source.c_str());
    out.sleephq.prefer_oximetry_bin = config.sleephq_oximetry_format == "bin";

    out.aerivue.enabled = config.aerivue_enabled;
    copy_cstr(out.aerivue.key, sizeof(out.aerivue.key), config.aerivue_key.c_str());
    copy_cstr(out.aerivue.oximetry_source, sizeof(out.aerivue.oximetry_source),
              config.aerivue_oximetry_source.c_str());
    out.aerivue.prefer_oximetry_bin = config.aerivue_oximetry_format == "bin";

    out.breathingroom.enabled = config.breathingroom_enabled;
    copy_cstr(out.breathingroom.key, sizeof(out.breathingroom.key), config.breathingroom_token.c_str());
    copy_cstr(out.breathingroom.oximetry_source, sizeof(out.breathingroom.oximetry_source),
              config.breathingroom_oximetry_source.c_str());
    out.breathingroom.prefer_oximetry_bin = config.breathingroom_oximetry_format == "bin";
    return out;
}

bool SmbExportConfig::operator==(const SmbExportConfig &other) const {
    return enabled == other.enabled &&
           strcmp(endpoint, other.endpoint) == 0 &&
           strcmp(user, other.user) == 0 &&
           strcmp(password, other.password) == 0;
}

bool NfsExportConfig::operator==(const NfsExportConfig &other) const {
    return enabled == other.enabled && uid == other.uid && gid == other.gid &&
           strcmp(host, other.host) == 0 &&
           strcmp(export_path, other.export_path) == 0 &&
           strcmp(directory, other.directory) == 0;
}

bool CloudExportConfig::same_account(const CloudExportConfig &other) const {
    return enabled == other.enabled && strcmp(key, other.key) == 0;
}

bool CloudExportConfig::operator==(const CloudExportConfig &other) const {
    return same_account(other) &&
           strcmp(oximetry_source, other.oximetry_source) == 0 &&
           prefer_oximetry_bin == other.prefer_oximetry_bin;
}

bool export_endpoint_config_equal(const ExportEndpointConfig &left,
                                  const ExportEndpointConfig &right) {
    return left.smb == right.smb && left.nfs == right.nfs &&
           left.aerivue == right.aerivue && left.breathingroom == right.breathingroom &&
           left.sleephq.enabled == right.sleephq.enabled &&
           strcmp(left.sleephq.client_id, right.sleephq.client_id) == 0 &&
           strcmp(left.sleephq.client_secret,
                  right.sleephq.client_secret) == 0 &&
           strcmp(left.sleephq.team_id, right.sleephq.team_id) == 0 &&
           strcmp(left.sleephq.device_id, right.sleephq.device_id) == 0 &&
           strcmp(left.sleephq.mask_id, right.sleephq.mask_id) == 0 &&
           strcmp(left.sleephq.oximetry_source, right.sleephq.oximetry_source) == 0 &&
           left.sleephq.prefer_oximetry_bin == right.sleephq.prefer_oximetry_bin;
}

}  // namespace aircannect
