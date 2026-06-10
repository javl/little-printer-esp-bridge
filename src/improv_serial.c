#include "improv_serial.h"
#include "config.h"
#include "nvs_config.h"
#include "wifi.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "driver/usb_serial_jtag.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

static const char *TAG = "improv";

#define IMPROV_VERSION 1

/* Packet types (byte 7 of the frame) */
#define TYPE_CURRENT_STATE 0x01
#define TYPE_ERROR_STATE   0x02
#define TYPE_RPC           0x03
#define TYPE_RPC_RESPONSE  0x04

/* Device states */
#define STATE_AUTHORIZED   0x02  /* ready to accept credentials (no auth required) */
#define STATE_PROVISIONING 0x03
#define STATE_PROVISIONED  0x04

/* Error codes */
#define ERROR_NONE              0x00
#define ERROR_INVALID_RPC       0x01
#define ERROR_UNKNOWN_RPC       0x02
#define ERROR_UNABLE_TO_CONNECT 0x03
#define ERROR_UNKNOWN           0xFF

/* RPC command ids */
#define CMD_WIFI_SETTINGS  0x01
#define CMD_GET_STATE      0x02
#define CMD_GET_DEVICE_INFO 0x03
#define CMD_GET_NETWORKS   0x04

#define IMPROV_HEADER "IMPROV"
#define IMPROV_RX_BUF  300   /* one full frame + slack */

/* ----- frame TX ----- */

/* Build "IMPROV" + version + type + len + data + checksum + '\n' and write it
 * to the USB Serial/JTAG port in a single call so log output cannot interleave
 * mid-frame. */
static void improv_send(uint8_t type, const uint8_t *data, uint8_t len)
{
    uint8_t pkt[6 + 3 + 255 + 2];
    size_t i = 0;
    memcpy(pkt, IMPROV_HEADER, 6); i = 6;
    pkt[i++] = IMPROV_VERSION;
    pkt[i++] = type;
    pkt[i++] = len;
    if (len && data) { memcpy(pkt + i, data, len); i += len; }
    uint8_t cs = 0;
    for (size_t k = 0; k < i; k++) cs += pkt[k];
    pkt[i++] = cs;
    pkt[i++] = '\n';
    usb_serial_jtag_write_bytes(pkt, i, pdMS_TO_TICKS(200));
}

static void send_state(uint8_t state)
{
    improv_send(TYPE_CURRENT_STATE, &state, 1);
}

static void send_error(uint8_t err)
{
    improv_send(TYPE_ERROR_STATE, &err, 1);
}

/* RPC response: command(1) + section_len(1) + [len(1)+string]... */
static void send_rpc_response(uint8_t cmd, const char *const *strings, uint8_t n)
{
    uint8_t data[255];
    size_t p = 2;
    data[0] = cmd;
    for (uint8_t s = 0; s < n; s++) {
        size_t sl = strlen(strings[s]);
        if (p + 1 + sl > sizeof(data)) break;
        data[p++] = (uint8_t)sl;
        memcpy(data + p, strings[s], sl);
        p += sl;
    }
    data[1] = (uint8_t)(p - 2);
    improv_send(TYPE_RPC_RESPONSE, data, (uint8_t)p);
}

/* ----- command handlers ----- */

static uint8_t current_state(void)
{
    return nvs_config_has_wifi() ? STATE_PROVISIONED : STATE_AUTHORIZED;
}

static void handle_device_info(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char name[32];
    snprintf(name, sizeof(name), "LP Bridge %02X%02X", mac[4], mac[5]);
    const char *info[4] = {
        "Little Printer ESP Bridge",  /* firmware name */
        FIRMWARE_VERSION,             /* firmware version */
        "ESP32-C6",                   /* chip family */
        name,                         /* device name */
    };
    send_rpc_response(CMD_GET_DEVICE_INFO, info, 4);
}

/* Save credentials with the compile-time server defaults and reboot into STA. */
static void handle_wifi_settings(const uint8_t *params, uint8_t plen)
{
    if (plen < 2) { send_error(ERROR_INVALID_RPC); return; }

    uint8_t ssid_len = params[0];
    if (1 + ssid_len + 1 > plen) { send_error(ERROR_INVALID_RPC); return; }
    uint8_t pass_len = params[1 + ssid_len];
    if (1 + ssid_len + 1 + pass_len > plen) { send_error(ERROR_INVALID_RPC); return; }

    char ssid[33] = {0};
    char pass[65] = {0};
    if (ssid_len > 32 || pass_len > 64) { send_error(ERROR_INVALID_RPC); return; }
    memcpy(ssid, params + 1, ssid_len);
    memcpy(pass, params + 2 + ssid_len, pass_len);

    ESP_LOGI(TAG, "Improv Wi-Fi settings received: ssid=%s (pass_len=%u)", ssid, pass_len);

    send_state(STATE_PROVISIONING);

    /* Verify the credentials work before persisting, but only during initial
     * setup with the captive portal disabled. In that case Zigbee/Wi-Fi are not
     * yet running so the radio is free to test the connection, and we can report
     * a real ERROR_UNABLE_TO_CONNECT to the browser instead of silently saving a
     * bad password (which would reboot-loop and wipe creds). When the captive
     * portal owns the radio, or the device is already provisioned and running,
     * we just save and reboot so the normal STA path validates. */
    bool verify = false;
#if !ENABLE_CAPTIVE_PORTAL
    if (!nvs_config_has_wifi()) verify = true;
#endif

    if (verify && !wifi_connect_blocking(ssid, pass)) {
        ESP_LOGW(TAG, "Improv: could not connect to %s", ssid);
        send_error(ERROR_UNABLE_TO_CONNECT);
        send_state(STATE_AUTHORIZED);  /* stay ready for a retry */
        return;
    }

    /* Server URL / subprotocol / legacy come from the compile-time defaults;
     * Improv only carries Wi-Fi credentials. */
    nvs_config_save_wifi(ssid, pass, LP_SERVER_URL, LP_SUBPROTOCOL, LP_LEGACY_MODE);

    send_state(STATE_PROVISIONED);
    const char *urls[1] = { "" };
    send_rpc_response(CMD_WIFI_SETTINGS, urls, 0);

    vTaskDelay(pdMS_TO_TICKS(400));  /* flush serial before reboot */
    esp_restart();
}

/* data = cmd(1) + param_len(1) + params... */
static void dispatch_rpc(const uint8_t *data, uint8_t data_len)
{
    if (data_len < 2) { send_error(ERROR_INVALID_RPC); return; }
    uint8_t cmd  = data[0];
    uint8_t plen = data[1];
    if (2 + plen > data_len) { send_error(ERROR_INVALID_RPC); return; }
    const uint8_t *params = data + 2;

    switch (cmd) {
    case CMD_WIFI_SETTINGS:
        handle_wifi_settings(params, plen);
        break;
    case CMD_GET_STATE:
        send_state(current_state());
        break;
    case CMD_GET_DEVICE_INFO:
        handle_device_info();
        break;
    case CMD_GET_NETWORKS: {
        /* Scanning not supported during provisioning; send an empty terminator
         * so the SDK falls back to manual SSID entry. */
        const char *empty[1] = { "" };
        send_rpc_response(CMD_GET_NETWORKS, empty, 0);
        break;
    }
    default:
        send_error(ERROR_UNKNOWN_RPC);
        break;
    }
}

/* ----- frame RX (position-based, binary-safe) ----- */

/* Returns true to keep accumulating, false to reset (mismatch or frame done). */
static bool parse_byte(size_t pos, uint8_t b, const uint8_t *buf)
{
    static const char hdr[6] = IMPROV_HEADER;
    if (pos < 6)  return b == (uint8_t)hdr[pos];
    if (pos == 6) return b == IMPROV_VERSION;
    if (pos == 7) return b == TYPE_RPC;          /* host only sends RPC frames */
    if (pos == 8) return true;                   /* data length */

    uint8_t data_len = buf[8];
    if (pos < 9 + (size_t)data_len) return true; /* still reading data */

    if (pos == 9 + (size_t)data_len) {           /* checksum byte */
        uint8_t cs = 0;
        for (size_t k = 0; k < pos; k++) cs += buf[k];
        if (cs == b) {
            dispatch_rpc(buf + 9, data_len);
        } else {
            send_error(ERROR_INVALID_RPC);
        }
    }
    return false;  /* frame complete (or overrun): reset */
}

static void improv_task(void *arg)
{
    uint8_t  frame[IMPROV_RX_BUF];
    size_t   pos = 0;
    uint8_t  chunk[64];

    for (;;) {
        int n = usb_serial_jtag_read_bytes(chunk, sizeof(chunk), pdMS_TO_TICKS(100));
        for (int i = 0; i < n; i++) {
            if (pos < sizeof(frame)) frame[pos] = chunk[i];
            bool keep = parse_byte(pos, chunk[i], frame);
            pos = keep ? pos + 1 : 0;
            if (pos >= sizeof(frame)) pos = 0;  /* overflow guard */
        }
    }
}

void improv_serial_start(void)
{
    usb_serial_jtag_driver_config_t cfg = {
        .rx_buffer_size = 256,
        .tx_buffer_size = 256,
    };
    esp_err_t err = usb_serial_jtag_driver_install(&cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        /* INVALID_STATE = already installed by the console; reuse it. */
        ESP_LOGW(TAG, "usb_serial_jtag_driver_install: %s", esp_err_to_name(err));
    }
    xTaskCreate(improv_task, "improv", 4096, NULL, 3, NULL);
    ESP_LOGI(TAG, "Improv serial provisioning listening on USB Serial/JTAG");
}
