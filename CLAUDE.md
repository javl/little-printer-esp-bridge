# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project

ESP32-C6 firmware in C (ESP-IDF 5.5.0 / FreeRTOS) that bridges Zigbee printers to a Little Printer WebSocket server. Build system: PlatformIO wrapping IDF/CMake.

Platform pinned to `espressif32@6.12.0` (= ESP-IDF 5.5.0). Do not unpin: espressif32 7.x/8.x ship ESP-IDF 6.x, which removed the built-in `json` component and breaks the build.

## Ground truth
This ESP32-C6 code is a port of the original Little Printer bridge firmware at: https://github.com/mnemonica/berg-bridge-dump/tree/master/DECOMPILED


## Commands

```bash
# Build
pio run -e seeed_xiao_esp32c6_merged

# Flash
pio run -e seeed_xiao_esp32c6_merged --target upload

# Serial monitor (115200 baud)
pio run -e seeed_xiao_esp32c6_merged --target monitor

# Build + flash + monitor
pio run -e seeed_xiao_esp32c6_merged --target upload && pio device monitor --baud 115200
```

No automated tests — verify by flashing and observing serial output.

## Configuration

`src/config.h` holds the default WebSocket server URL/subprotocol, `LP_LEGACY_MODE` (Berg Cloud protocol), and `ENABLE_CAPTIVE_PORTAL` (default 0). WiFi credentials live in NVS, set via Improv serial (always on) or the captive portal when enabled; `WIFI_SSID`/`WIFI_PASS` in `config.h` are fallbacks only. Rebuild after changes.

Build output: `.pio/build/seeed_xiao_esp32c6_merged/firmware.bin` (OTA) and `merged-firmware.bin` (offset 0, also copied to `output/` by `scripts/merge_firmware.py`).

## Architecture

Three FreeRTOS tasks communicate via queues and event groups:

| Task | Priority | Role |
|------|----------|------|
| `zigbee_task` | 5 | Runs the Zigbee coordinator stack and event loop |
| `ws_client_task` | 4 | Manages WebSocket connection and Little Printer protocol |
| `print_task` | 3 | Delivers queued print jobs block-by-block over Zigbee |

**Inter-task communication:**
- `g_join_queue` — printer join events from Zigbee → WebSocket
- `g_print_queue` — print jobs from WebSocket → print task
- `g_printer_event_cb` — callback for heartbeat/did-print ZCL events from Zigbee → WebSocket
- `s_zcl_events` event group — ZCL ACK synchronization inside `print_task`

**Data flows:**

1. Printer joins Zigbee network → `zigbee.c` → `g_join_queue` → `ws_client_task` sends join JSON
2. Printer sends ZCL event (heartbeat/did-print) → `zigbee.c` callback → `ws_client.c` sends base64 JSON
3. Server sends `print` message → `ws_client_task` decodes base64, enqueues `PrintJob` → `print_task` splits into ≤512-byte blocks, sends each via ZCL with 4 retries / 5 s ACK timeout
4. Server sends `add_key` → `ws_client_task` → `zigbee.c` installs link key → saved to NVS

**Zigbee custom cluster:** profile `0xC000`, cluster `0xFF00`, endpoint 1, manufacturer `0x1002`. ZCL frame: 6-byte header (FC, mfr_id[2], seq, cmd_id, block_id) + payload.

**NVS** (`nvs_config.c`) persists: paired device EUI64, link key, last print job ID.

**Address table** (`zigbee.c`): linear lookup, max 8 devices, maps EUI64 LE → short address, populated on device announce or TC join.

## Key Files

- `src/config.h` — server URL, legacy mode, captive portal toggle, fallback WiFi credentials, firmware version
- `src/main.c` — task/queue creation, callback wiring, WiFi init
- `src/zigbee.c/h` — coordinator stack, ZCL frame RX/TX, link key install, address table
- `src/ws_client.c/h` — WebSocket client, Little Printer protocol messages, exponential backoff reconnect
- `src/protocol.c/h` — ZCL frame builder, 512-byte block splitter
- `src/nvs_config.c/h` — NVS read/write helpers
- `src/wifi.c/h` — STA init with 10-retry logic
- `sdkconfig.defaults` — Zigbee coordinator mode, native 802.15.4, WiFi SoftAP off
- `platformio.ini` — single `seeed_xiao_esp32c6_merged` environment, platform pinned to `espressif32@6.12.0`

## Submodule

`esp-zigbee-sdk` is a git submodule. Run `git submodule update --init` after cloning.
