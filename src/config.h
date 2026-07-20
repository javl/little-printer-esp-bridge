#pragma once

/* Set to 1 to use the original Berg Cloud / Sirius protocol
 * ("bergcloud-bridge-v1") instead of the custom "little-printer-v1" protocol. */
#define LP_LEGACY_MODE 0

#if !LP_LEGACY_MODE

#define LP_SERVER_URL    "wss://littleprinter.jaspervanloenen.com/api/v1/connection"
//#define LP_SERVER_URL    "ws://192.168.1.50:8000/api/v1/connection"
#define LP_SUBPROTOCOL   "little-printer-v1"


#else

#define LP_SERVER_URL    "wss://littleprinter.nordprojects.co/api/v1/connection"
#define LP_SUBPROTOCOL   "bergcloud-bridge-v1"

#endif

/* WiFi credentials are set via the captive portal and stored in NVS.
 * These compile-time values are fallbacks only (used when NVS is empty). */
#define WIFI_SSID        ""
#define WIFI_PASS        ""

/* Captive portal: 1 = SoftAP "LittlePrinter-Setup" config page + BOOT-button
 * credential reset are available. 0 = no captive portal and no reset button;
 * Wi-Fi credentials are set only via Improv serial (the server's "Configure
 * Wi-Fi" button) and server URL/subprotocol use the defaults above.
 * Improv serial provisioning is always available regardless of this flag. */
#define ENABLE_CAPTIVE_PORTAL 0

/* GPIO9 is the BOOT button on the Seeed XIAO ESP32-C6 (active-low, internal pull-up).
 * Press RST, release, then hold BOOT within the 5s window to enter setup mode. */
#define SETUP_BUTTON_GPIO  9

#define LP_NETWORK_TIMEOUT_MS 2000
#define LP_RECONNECT_TIMEOUT_MS 1000

/* Full 16-hex-char EPAN in little-endian format (LSB first), matching the
 * Python bridge config.json extended_pan_id. When non-empty, used directly
 * (no MAC derivation). Lets previously-paired printer rejoin without factory reset.
 * TODO: set to "" once printer is re-paired fresh with this bridge;
 *       the MAC-derived EPAN is unique per device and correct long-term. */
#define ZIGBEE_EXTENDED_PAN_ID ""

/* BERG bytes in little-endian (byte positions 4-7 of LE EPAN array).
 * Used as suffix for MAC-derived EPANs and for NVS restore validation. */
#define ZIGBEE_EXTENDED_PAN_ID_SUFFIX "47524542"

/* Match the channel the printer is paired to (scanned from running Python bridge). */
#define ZIGBEE_PRIMARY_CHANNEL 15

/* 0xFF keeps joining open indefinitely, matching the reference bridge. */
#define ZIGBEE_PERMIT_JOIN_DURATION 0xFF

/* Match the reference bridge's coordinator radio power. */
#define ZIGBEE_TX_POWER_DBM 8

/* APS fragmentation settings. window_size=1 causes the printer to stop responding
 * (does not support single-fragment window ACKs). Keep at 8.
 *
 * FRAGMENT_DELAY_MS is the inter-fragment spacing inside a window. A 512-byte
 * block is ~7-8 radio fragments, so this delay is paid ~7x per block and is the
 * dominant cost when sending large images. It paces the APS reassembly layer,
 * NOT the printer's application block queue (which the per-block ACK wait in
 * zigbee_send_print_job already protects), so lowering it is safe w.r.t. the
 * rc=0x20 overload cascade. The original Berg bridge sets it to 0
 * (framework.pyc.py: EZSP_CONFIG_FRAGMENT_DELAY_MS = 0).
 * If the printer starts timing out / returning rc!=0x00 on blocks, raise it. */
#define ZIGBEE_FRAGMENT_WINDOW_SIZE 8
#define ZIGBEE_FRAGMENT_DELAY_MS 0

/* Inter-block pause. Print delivery (zigbee_send_print_job) is paced by waiting for
 * each block's APS delivery confirm + printer response before sending the next, as
 * the original Berg bridge does, so no fixed delay is needed. Set > 0 only for debugging. */
#define ZIGBEE_INTERBLOCK_DELAY_MS 0

/* Match the Python bridge default: leave empty to use the stack default key. */
#define ZIGBEE_NETWORK_KEY_HEX ""

/* mDNS / DHCP hostname for this device. */
#define LP_HOSTNAME "little-printer-esp-bridge"

#define FIRMWARE_VERSION "1.1.0"
#define FORCE_FACTORY_RESET 0

/* Set to 1 to skip WiFi + WebSocket (Zigbee-only mode for testing). */
#define DISABLE_WIFI 0
#define DISABLE_ZIGBEE 0

/* LED: WS2812 RGB on DevKitC-1 (GPIO8), simple active-low LED on Seeed XIAO (GPIO15) */
#ifdef BOARD_SEEED_XIAO
#define LED_STATUS_GPIO  19
#else
#define LED_STATUS_GPIO  8
#endif
#define LED_BRIGHTNESS   5     /* percent (0–100); WS2812 only, ignored on Seeed */

