<!-- pages:home:start -->
<h1 id="aircannect">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/branding/aircannect-logo-dark-bg.svg">
    <img src="docs/branding/aircannect-logo-light-bg.svg" alt="AirCANnect" width="320">
  </picture>
</h1>

Wi-Fi bridge for ResMed AirSense 11, AirCurve 11 and AirMini.

Record therapy and oximetry locally. Explore detailed
[nightly reports and long-term trends](#night-reports) in your browser
without a cloud account.

Control your machine through the same web interface, from
[therapy settings](#live-view-and-settings) to [firmware updates](#resmed-firmware).

Automatically sync recordings to a [network share or cloud service](#recording-and-sync).

Using an AirSense 10? See [AirBridge](https://github.com/m-kozlowski/airbridge).

![Night report with therapy events, flow and SpO2 on the same timeline](docs/screenshots/report_charts.png)
<!-- pages:home:end -->

<!-- pages:home:start -->
## Two ways to connect

- **Bluetooth, no wiring** - AirSense 11 and AirCurve 11 pair over Bluetooth. On a
  board with a built-in microSD slot, install the firmware over USB and pair in
  the setup wizard.
- **CAN** - an ESP32-S3 board with a CAN transceiver, wired in-line with the
  power cable. Required for AirMini and for **Bootloader service** on
  AirSense 11 and AirCurve 11.

See [hardware](docs/hardware.md) for supported boards.

## What it does

- <a name="recording-and-sync"></a>**Recording and sync**
  - save therapy and oximetry to microSD as ResMed-style EDF files
  - automatically copy each night to an SMB or NFS share on your PC, Mac,
    or NAS for import into [OSCAR](https://www.sleepfiles.com/OSCAR/)
  - automatically upload each night to any combination of
    [SleepHQ](https://sleephq.com/), [Aerivue](https://aerivue.app/) and
    [Breathing Room](https://breathingroom.io/)
  - browse and download the recorded files in the Web UI
- <a name="night-reports"></a>**Night reports**
  - zoom in on individual breaths and see where events occurred
  - view statistics for the full night or selected sessions
  - compare nightly summaries and trends over a period of your choice
- **Oximetry**
  - Bluetooth oximeters: O2Ring, O2Ring-S, SHQO2Pro, Checkme O2, Checkme O2 Max,
    Nonin 3150, POD-1W, S5W, standard PLX/HR sensors
  - other sources over [UDP](docs/udp_oximetry.md)
  - SpO2 and pulse time-synchronized with therapy in reports and exports
  - download overnight recordings from O2Ring and Checkme O2 family oximeters
- <a name="live-view-and-settings"></a>**Live view and settings**
  - live pressure, flow, leak, SpO2 and pulse charts
  - start or stop therapy and adjust clinical settings
  - back up and restore therapy settings and AirCANnect configuration
- **Clock sync**
  - use NTP-corrected timestamps for recordings even when the machine's
    clock drifts
  - keep the ResMed clock in sync with NTP between therapy sessions (optional)
- <a name="resmed-firmware"></a>**ResMed firmware**
  - [install raw or `.abc` firmware images](docs/resmed_ota.md) from the Web UI or CLI
  - dump the installed firmware and read the OTA key over CAN with OpenFGBL
    or the Airbreak service extension
- **Display, buttons and alerts**
  - optional status and therapy display with motion wake and automatic rotation
  - assign device actions to local buttons and button combinations
  - configurable high-leak warnings, with sound on boards with a speaker
- **Automation**
  - schedule actions such as humidifier warm-up at set times or intervals
- **Network**
  - up to four Wi-Fi networks with roaming and a fallback access point
  - automatically connect to your WireGuard VPN when away from home Wi-Fi
    to reach your NAS and route cloud uploads through the tunnel
  - raw TCP bridge for [airbreak-plus](https://github.com/m-kozlowski/airbreak-plus) tools

## First setup

1. Choose a board in [hardware](docs/hardware.md). For CAN, wire it as shown there.
2. Open the [AirCANnect USB installer](https://aircannect.empeka.pl/install/),
   select your board profile, and install the firmware.
3. Join the `aircannect_XXXXXX` Wi-Fi network (password `aircannect`), open
   `http://192.168.4.1/`, log in as `admin` / `aircannect`, and follow the
   setup wizard.

See the [quickstart](docs/quickstart.md) for manual installation, SD provisioning, and Bluetooth pairing.
<!-- pages:home:end -->

## Related tools

[airbreak-plus](https://github.com/m-kozlowski/airbreak-plus/tree/master/python/)
provides Python tools that can connect to the AirSense through AirCANnect:

- `python/as11_config.py -d tcp:aircannect get _PNA` - read settings, call RPC
  methods, and follow streams or events.
- `python/as11_flash.py flash -d tcp:aircannect -f resmed-firmware.bin` - upload
  ResMed firmware through AirCANnect.

Both tools also support direct CAN and Bluetooth connections without AirCANnect.

## Documentation

- [Quickstart](docs/quickstart.md)
- [Hardware and wiring](docs/hardware.md)
- [Configuration keys](docs/configuration.md)
- [ResMed firmware installation](docs/resmed_ota.md)
- [UDP oximetry input](docs/udp_oximetry.md)

## Screenshots

| Dashboard | Sync |
|:---:|:---:|
| ![Live therapy and oximetry charts](docs/screenshots/aircannect-dashboard.png) | ![Sync destinations and transfer status](docs/screenshots/sync.png) |
| **Period** | **Oximetry** |
| ![Nightly trends over a month](docs/screenshots/period.png) | ![Live readings and Bluetooth oximeters](docs/screenshots/oximetry.png) |
| **Clinical** | **Update** |
| ![Therapy settings](docs/screenshots/clinical.png) | ![AirCANnect and ResMed firmware updates](docs/screenshots/ota.png) |

## License

AGPL v3. See [LICENSE](LICENSE).
