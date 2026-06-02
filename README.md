# little-printer-esp-bridge

ESP32-C6 firmware that bridges a Little Printer to a WebSocket server over WiFi. Runs on the Seeed Studio XIAO ESP32-C6 or the ESP32-C6-DevKitC-1.

See [CLAUDE.md](CLAUDE.md) for full architecture and build instructions.

## Quick start

Clone with submodules:

```bash
git clone --recursive <repo-url>
# or if already cloned without --recursive:
git submodule update --init
```

Edit `src/config.h` with your WiFi credentials and server URL, then:

```bash
# Build and flash (Seeed XIAO)
pio run -e seeed_xiao_esp32c6 --target upload

# Build and flash (DevKitC-1)
pio run -e esp32-c6-devkitc-1 --target upload

# Serial monitor
pio device monitor --baud 115200
```

## Captive portal setup

If no WiFi config is stored, the bridge starts a SoftAP called `LittlePrinter-Setup`. Connect to it and open `http://192.168.4.1/` to enter your WiFi credentials and server URL.

## Firmware update (OTA)

You can update the firmware without a USB cable using the built-in OTA upload page.

### 1. Build the firmware binary

```bash
# Seeed XIAO ESP32-C6
pio run -e seeed_xiao_esp32c6

# ESP32-C6-DevKitC-1
pio run -e esp32-c6-devkitc-1
```

The firmware binary is written to:

```
.pio/build/seeed_xiao_esp32c6/firmware.bin
# or
.pio/build/esp32-c6-devkitc-1/firmware.bin
```

Use `firmware.bin` for OTA uploads, not `firmware.elf` or any flash image.

### 2. Upload via the portal

1. Put the bridge into setup mode (hold the button on boot, or erase NVS with `pio run --target erase`)
2. Connect to the `LittlePrinter-Setup` WiFi network
3. Open `http://192.168.4.1/update`
4. Select the `firmware.bin` file and click **Upload & Reboot**
5. The device reboots into the new firmware automatically

## esp-web-tools (merged firmware)

For use with [esp-web-tools](https://esphome.github.io/esp-web-tools/), build the merged target:

```bash
pio run -e seeed_xiao_esp32c6_merged
```

The merged binary is written to:

```
.pio/build/seeed_xiao_esp32c6_merged/merged-firmware.bin
```

Use this file in your esp-web-tools manifest at offset `0`.
