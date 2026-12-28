# OzcoESPCAM — ESP32-P4 H.264 MSE Streamer + Wi-Fi OTA (Zero-Cert HTTP/WS)

Modular **ESP-IDF (v5.5+)** firmware for the **Waveshare ESP32-P4** + **OV5647** camera with:
- **Zero-Certificate Plain HTTP + WebSocket Streaming:** Embedded Annex-B H.264 -> fMP4 MSE muxer (`web/index.html`) works directly at `http://OzcoESPCAM.local/` on Windows, macOS, Linux, Android, and iOS 17.1+ without installing certificates or seeing TLS warnings.
- **Captive Portal Wi-Fi Provisioning:** `OzcoESPCAM` SoftAP (`192.168.4.1`) with 2.4 GHz SSID scan, NVS storage, and 5-retry STA failover.
- **Dual-Slot Wi-Fi OTA with Rollback:** Upload `.bin` files from the browser UI or via `curl`:
  ```powershell
  idf.py build
  curl.exe -X POST --data-binary "@build/esp32p4_h264_ws_stream.bin" http://OzcoESPCAM.local/api/ota
  ```
