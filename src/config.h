#pragma once

/* Set to 1 to use the original Berg Cloud / Sirius protocol
 * ("bergcloud-bridge-v1") instead of the custom "little-printer-v1" protocol. */
#define LP_LEGACY_MODE 1

#if !LP_LEGACY_MODE

#define LP_SERVER_URL    "ws://192.168.1.50:5000/api/v1/connection"
#define LP_SUBPROTOCOL   "little-printer-v1"

#else

#define LP_SERVER_URL    "wss://littleprinter.nordprojects.co/api/v1/connection"
#define LP_SUBPROTOCOL   "bergcloud-bridge-v1"

#endif

#define WIFI_SSID        ""
#define WIFI_PASS        ""

#define LP_NETWORK_TIMEOUT_MS 2000
#define LP_RECONNECT_TIMEOUT_MS 1000

/* Full 16-hex-char EPAN. When non-empty, used directly (no MAC derivation).
 * Matches the Python bridge config.json so the previously-paired printer
 * can rejoin without a factory reset.
 * TODO: set to "" once printer is re-paired fresh with this bridge;
 *       the MAC-derived EPAN is unique per device and correct long-term. */
#define ZIGBEE_EXTENDED_PAN_ID "42455247254904e3"

/* Prefix used for MAC-derived EPAN (fallback when ZIGBEE_EXTENDED_PAN_ID is "")
 * and for NVS restore validation. */
#define ZIGBEE_EXTENDED_PAN_ID_PREFIX "42455247"

/* Match the channel the printer is paired to (scanned from running Python bridge). */
#define ZIGBEE_PRIMARY_CHANNEL 15

/* 0xFF keeps joining open indefinitely, matching the reference bridge. */
#define ZIGBEE_PERMIT_JOIN_DURATION 0xFF

/* Match the reference bridge's coordinator radio power. */
#define ZIGBEE_TX_POWER_DBM 8

/* Match the reference bridge's APS fragmentation settings. */
#define ZIGBEE_FRAGMENT_WINDOW_SIZE 8
#define ZIGBEE_FRAGMENT_DELAY_MS 0

/* Match the Python bridge default: leave empty to use the stack default key. */
#define ZIGBEE_NETWORK_KEY_HEX ""

#define FIRMWARE_VERSION "1.0.0"
#define FORCE_FACTORY_RESET 0

/* Set to 1 to skip WiFi + WebSocket (Zigbee-only mode for testing). */
#define DISABLE_WIFI 0
#define DISABLE_ZIGBEE 0

/* Onboard WS2812 RGB LED on ESP32-C6-DevKitC-1 */
#define LED_STATUS_GPIO  8
#define LED_BRIGHTNESS   5     /* percent (0–100); Doesn't have to be bright to be visible */

