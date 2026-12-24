# ESP32-P4 RTSP Camera & Captive Wi-Fi OTA (`wifi_station_ap_rtsp`)

Firmware project for the **Waveshare ESP32-P4** (16 MB Flash, 32 MB PSRAM) built on **ESP-IDF v5.5.7** with **GCC 14 (`-Werror=all`)**. It provides a modular RTSP/RTP H.264 camera control plane, a multi-SSID Wi-Fi provisioning portal with pre-STA scan caching, and dual-slot OTA firmware updates over Wi-Fi or Ethernet.

## Hardware & Memory Profile

- **MCU / Board:** Waveshare ESP32-P4
- **Flash:** 16 MB (`CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y`)
- **PSRAM:** 32 MB (`CONFIG_SPIRAM=y`, `CONFIG_SPIRAM_MODE_HEX=y`, `CONFIG_SPIRAM_SPEED_200M=y`)
- **Partition Table (`partitions.csv`):**
  - `nvs` (`0x9000`, `0x6000`) — multi-SSID vault, AP SSID, and cached AP scan list
  - `otadata` (`0xF000`, `0x2000`) — active/rollback slot state
  - `phy_init` (`0x11000`, `0x1000`) — PHY calibration data
  - `ota_0` (`0x20000`, `0x700000`, 7 MB) — OTA slot A
  - `ota_1` (`0x720000`, `0x700000`, 7 MB) — OTA slot B
- **Partition Table Offset:** Keep `CONFIG_PARTITION_TABLE_OFFSET=0x8000` so the table does not collide with `nvs` at `0x9000`.

## Project Layout

```text
.
├── CMakeLists.txt
├── partitions.csv
├── sdkconfig.defaults
└── main/
    ├── CMakeLists.txt
    ├── idf_component.yml
    ├── ota_manager.h
    ├── ota_manager.c
    ├── rtsp_server.h
    ├── rtsp_server.c
    └── station_example_main.c
