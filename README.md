# OzcoESPCAM — ESP32-P4 H.264 MSE Streamer + Wi-Fi OTA (Zero-Cert HTTP/WS)

Modular **ESP-IDF (v5.5+)** firmware for the **Waveshare ESP32-P4** + **OV5647** camera with:
- **Zero-Certificate Plain HTTP + WebSocket Streaming:** Embedded Annex-B H.264 -> fMP4 MSE muxer (`web/index.html`) works directly at `http://OzcoESPCAM.local/` on Windows, macOS, Linux, Android, and iOS 17.1+ without installing certificates or seeing TLS warnings.
- **Captive Portal Wi-Fi Provisioning:** `OzcoESPCAM` SoftAP (`192.168.4.1`) with 2.4 GHz SSID scan, NVS storage, and 5-retry STA failover.
- **Dual-Slot Wi-Fi OTA with Rollback:** Upload `.bin` files from the browser UI or via `curl`:
  ```powershell
  idf.py build
  curl.exe -X POST --data-binary "@build/esp32p4_h264_ws_stream.bin" http://OzcoESPCAM.local/api/ota
  ```



---------------------------------------------------------

# OzcoESPCAM — ESP32-P4 1080p H.264 Streamer

A low-latency, dual-core H.264 video streaming firmware for the **ESP32-P4** paired with the **OV5647** camera sensor and an **ESP32-C6** Wi-Fi co-processor (via SDIO). It serves a web-based Media Source Extensions (MSE) player over WebSockets, complete with runtime camera controls, mDNS discovery, and OTA updates.

> **Baseline Note:** This documentation reflects the stable **v13-restored** single-client baseline, which retains the **1 MB PSRAM NAL buffer** (`APP_MAX_NAL_SIZE`) and `APP_H264_QP_MIN = 24` for reliable 1080p IDR keyframes without `esp_http_server` control-queue saturation.

---

## Architecture Diagram

```mermaid
flowchart LR
    subgraph Sensor["OV5647 Camera Sensor"]
        CAM["MIPI-CSI 2-Lane<br/>1080p / 800x800 YU12<br/>3x PSRAM Ring Buffers"]
    end

    subgraph P4["ESP32-P4 SoC (400 MHz Dual-Core RISC-V, 32 MB PSRAM)"]
        direction TB
        subgraph C0["Core 0: Capture & Encode Task"]
            ISP["MIPI-CSI Host & ISP<br/>3x YU12 Frame Buffers"]
            ENC["HW H.264 Encoder<br/>1 MB PSRAM NAL Buffer<br/>QP_MIN=24 | GOP=15-30<br/>Annex B NAL Units"]
            ISP --> ENC
        end

        Q["PSRAM Frame Queue<br/>Thread-Safe Ring Buffer"]

        subgraph C1["Core 1: Network TX Task"]
            TX["Reads NALs from Queue<br/>Paces Delivery<br/>Single-Client WS Handshake"]
        end

        subgraph HTTPD["esp_http_server (v13 Baseline)"]
            R_ROOT["HTTP /  — HUD & Player"]
            R_STATS["HTTP /stats  — JSON Metrics"]
            R_API["HTTP /api/*  — OTA & Controls"]
            R_WS["WS /ws  — 1-Client H.264 Stream"]
        end

        ENC --> Q --> TX --> HTTPD
    end

    SDIO["4-Bit SDIO Bus (40 MHz)<br/>esp-hosted RPC & Data"]

    subgraph C6["ESP32-C6 Co-Processor"]
        WIFI["SDIO Slave Transport<br/>Wi-Fi STA (2.4 GHz 802.11b/g/n/ax)"]
    end

    subgraph Client["Browser Client (Chrome / Safari / Edge)"]
        WEB["WebSocket: ws://ozcoespcam.local/ws<br/>MSE H.264 Demuxer & Decoder<br/>HTML5 &lt;video&gt; + Control HUD"]
    end

    CAM --> ISP
    HTTPD <--> SDIO <--> WIFI <--> WEB
```

*(If you also want to display the raster diagram image in GitHub, save the generated image as `docs/architecture.png` in your repo and add `![Architecture Diagram](docs/architecture.png)` below the Mermaid block.)*

---

## Key Features

- **Hardware H.264 Encoding:** Uses the ESP32-P4 hardware encoder on **Core 0** with a **1 MB PSRAM NAL output buffer** (`APP_MAX_NAL_SIZE`) to handle large `1920x1080` IDR keyframes.
- **Supported OV5647 Sensor Modes:**
  - `1920x1080` @ 30 fps (`RAW10`)
  - `1280x960` @ 45 fps (`RAW10` binning)
  - `800x1280` @ 50 fps (`RAW8`)
  - `800x800` @ 50 fps (`RAW8`)
  - `800x640` @ 50 fps (`RAW8`)
- **Dual-Core Pipeline:** Capture/encode runs on Core 0, feeding a thread-safe PSRAM frame queue drained by the Network TX task on Core 1.
- **Web Interface & API:**
  - `/` — Low-latency MSE H.264 player with live HUD (`fps`, `kbps`, resolution, OTA slot).
  - `/stats` — Live JSON telemetry (`width`, `height`, `fps`, `bitrate`, `enqueued`, `sent`, `dropped`, `client`).
  - `/api/resolution`, `/api/stream`, `/api/resolutions` — Runtime resolution, FPS, and bitrate controls.
  - `/api/ota` — Over-the-air firmware updates (`ota_0` / `ota_1`).
  - `/api/wifi/reset` — Clears saved Wi-Fi credentials and falls back to AP captive portal.
  - `/ws` — WebSocket binary Annex B H.264 stream (strict 1-client limit in v13 baseline).
- **mDNS Discovery:** Accessible at `http://OzcoESPCAM.local/` once connected to Wi-Fi.

---

## Build & Flash (ESP-IDF v5.5.7)

```powershell
# Clean and configure target
idf.py fullclean
idf.py set-target esp32p4

# Build, flash over USB, and open serial monitor
idf.py -p COM8 build flash monitor
```

### OTA Firmware Update

Once the device is live on your Wi-Fi network:

```powershell
idf.py build
curl.exe -X POST --data-binary "@build/esp32p4_h264_ws_stream.bin" http://ozcoespcam.local/api/ota
```

---

## Multi-Client & Socket Notes (v14–v20 History)

For reference, attempts to scale beyond the v13 single-client baseline highlighted two hardware/IDF constraints:

1. **LWIP Socket Limit (`ESP_ERR_INVALID_ARG`):** `esp_http_server` reserves 3 sockets internally. Increasing `max_open_sockets` beyond `7` requires setting `CONFIG_LWIP_MAX_SOCKETS=20` in `sdkconfig.defaults`, deleting `sdkconfig`, and running a clean rebuild (`idf.py fullclean && idf.py set-target esp32p4`).
2. **Control Queue & 2.4 GHz Airtime:** Queuing one `httpd_queue_work()` job per frame overflows the control socket queue (`ctrl socket queue full`). Direct mutex-guarded broadcasts resolved the queue flood, leaving 2.4 GHz Wi-Fi / SDIO throughput (~20–30 Mbps TCP ceiling on ESP32-C6) as the limiting factor for multiple concurrent `1080p` streams.
