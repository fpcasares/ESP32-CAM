# Wi-Fi Station

[English](README.md) 

## What It Does

An ESP32-P4 platform that combines a SoftAP captive-portal/Station-mode Wi-Fi manager (with NVS credential storage, custom AP naming, and a GPIO reset trigger) and a multi-page web dashboard.

It also integrates a modular rtsp_server subsystem designed to start and stop an H.264 RTP/UDP RTSP stream from the web UI using the ESP32-P4's hardware-accelerated pipeline alongside an ESP32-C6 hosted 2.4 GHz radio.

## Hardware Required

An ESP32-P4 board with a configured ESP32-C6 Wi-Fi path, a 2.4 GHz access point and a USB data cable.

## How to Run


```bash
idf.py set-target esp32p4
idf.py build flash monitor
```

## Expected Result


## Troubleshooting

Use C6 slave firmware compatible with the resolved host components; the application logs configured credentials, so remove them before sharing logs.
