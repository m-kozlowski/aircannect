# ResMed Firmware Installation

AirCANnect can install AirSense 11, AirCurve 11, and AirMini firmware from the
Update tab or management console. The container format and device protocol are
documented in
[airbreak-plus](https://github.com/m-kozlowski/airbreak-plus/blob/master/docs/as11/ota_protocol.md).

Firmware installation can make the therapy device unbootable. Use an image
intended for the exact device family and firmware line, keep power stable, and
do not interrupt an active erase or programming operation. Bootloader and full
flash regions require particular care.

## Installation methods

| Method | AS11 connection | Requirement | Notes |
| --- | --- | --- | --- |
| Native RPC | CAN or Bluetooth | Running stock or Airbreak application | The image is uploaded and verified by the running firmware before apply. |
| Bootloader service | CAN only | OpenFGBL or the Airbreak service extension | Faster direct flash access. |

The Update tab preselects **Bootloader service** on CAN when the connected
AirSense reports OpenFGBL or the Airbreak `fgbl-service` patch. Otherwise
the default is **Native RPC**. You can change the selection.

AirMini supports Native RPC over CAN only. Bootloader service and
**Dump firmware** are not available for AirMini.

### Stock firmware, Airbreak, and the OTA key

Stock firmware installs an image over Bluetooth only with the device's OTA key.
Over CAN, no key is needed. Airbreak can also make `ApplyUpgrade` available over
Bluetooth, allowing installation without an OTA key.

| Method | Stock firmware availability | OTA key |
| --- | --- | --- |
| `ApplyUpgrade` | CAN only | Not required |
| `ApplyAuthenticatedUpgrade` | CAN and Bluetooth | Required |

Before uploading, AirCANnect checks which apply method the device accepts,
preferring `ApplyUpgrade`. If neither is available, or only
`ApplyAuthenticatedUpgrade` is available and no valid OTA key is configured,
installation stops before transferring the image. After upload and
verification, AirCANnect invokes only the selected method. Whether the key
belongs to this device is verified by the device when applying the image.

The OTA key is a device-specific 32-byte secret stored as 64 hexadecimal
characters in `as11_ota_key`. Read it with [Read OTA key](#reading-the-ota-key)
or see
[Retrieving the local OTA key](https://github.com/m-kozlowski/airbreak-plus/blob/master/docs/as11/ota_protocol.md#retrieving-the-local-ota-key).

## Firmware regions

The default region is **CONF + APPL**, which updates the model definition and
main application together.

| UI name | Code | Contents |
| --- | --- | --- |
| CONF + APPL | `APCX` | Model definition and main application. Default. |
| APPL | `APPL` | Main application only. |
| CONF | `CONF` | Device model definition and available feature set. |
| Bootloader | `FGBL` | Bootloader and lower updater region. A bad image can prevent normal boot and recovery. |
| Full flash | `FGCB` | Bootloader, model definition, and application. Highest-risk region. |

## Firmware repository

The repository stores reusable images under:

```text
/aircannect/resmed-firmware
```

Use **Add** to upload raw `.bin`/`.img` images or ready `.abc` containers.
Recognized bootloader-only images are moved into
`bootloaders/<bootloader-version>/`: stock bootloaders become `stock.bin`, and
bootloaders with the Airbreak service extension become `patched.bin` for
service-mode recovery. OpenFGBL uses a single file at
`bootloaders/openfgbl.bin`. Unrecognized images stay at their uploaded path.
Uploading a raw 2 MiB Air11 full image keeps the full image and extracts
its recognized bootloader if the corresponding file is missing. To replace
an existing bootloader file, upload the bootloader-only image.

The **Install another image** control uploads and installs one file without
requiring it to be added to the repository first.

## Dumping current firmware

**Dump firmware** reads the complete internal firmware through the
bootloader service and saves it in the repository. This requires physical
CAN and a compatible bootloader. If AirCANnect enters service mode for a read,
it restarts the Air11 afterwards. If service mode was already active,
the Air11 stays in it. The resulting name has the form:

```text
dump-<family>-<firmware-version>_vid<NN>.bin
```

If entering service mode times out, AirCANnect may offer to install a
bootloader from the repository and retry. If both are available, choose
between the matching Airbreak bootloader and OpenFGBL. Confirm only if you
intend to replace the Air11 bootloader.

The service protocol itself is documented in
[airbreak-plus](https://github.com/m-kozlowski/airbreak-plus/blob/master/docs/as11/bootloader_service_protocol.md).

## Reading the OTA key

**Read OTA key** in the **Bootloader service** section reads the connected
Air11's key over CAN. It uses the same bootloader and recovery options as
**Dump firmware**.

The result dialog shows the key and lets you copy it or save it as
`as11_ota_key`. Saving replaces an existing key.

## Typical installation

1. Stop therapy and keep the device on stable power.
2. Keep the preselected installation method.
3. Leave **CONF + APPL** selected for a normal firmware update.
4. Choose an image from the repository or upload another image.
5. Confirm the selected region and wait for verification, programming, and
   reboot to finish.

The management console exposes the same operations. Run `help resmed-ota` for
the current command forms and target names.
