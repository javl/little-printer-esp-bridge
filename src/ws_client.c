#include "ws_client.h"
#include "zigbee.h"
#include "protocol.h"
#include "led_state.h"
#include "nvs_config.h"
#include "config.h"
#include "esp_websocket_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "cJSON.h"
#include "mbedtls/base64.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdbool.h>
#include <inttypes.h>

static const char *TAG = "ws_client";

QueueHandle_t g_print_queue = NULL;

static esp_websocket_client_handle_t s_client       = NULL;
static bool                          s_connected     = false;
static char                          s_bridge_addr[17] = {0};
static bool                          s_bridge_online_sent = false;
static uint8_t                       s_legacy_mode   = LP_LEGACY_MODE;

/* Reassembly buffer for large WebSocket messages that arrive in chunks */
static char  *s_ws_buf     = NULL;
static size_t s_ws_buf_cap = 0;

/* Streaming state for print messages too large to buffer as raw JSON */
#define WS_STREAM_THRESHOLD 65536
typedef enum { WS_STREAM_NONE, WS_STREAM_PRINT, WS_STREAM_ERROR } ws_stream_t;
static ws_stream_t  s_stream_state;
static PrintJob     s_stream_job;
static uint8_t     *s_stream_buf;
static size_t       s_stream_cap;
static size_t       s_stream_pos;
static int          s_stream_total;
static char         s_b64_carry[4];
static int          s_b64_carry_len;
static bool         s_in_payload;

static bool ws_uri_uses_loopback(const char *uri)
{
    return uri && (strstr(uri, "://127.0.0.1") != NULL ||
                   strstr(uri, "://localhost") != NULL);
}

/* ----- helpers ----- */

static int b64_encode(const uint8_t *in, size_t in_len, char *out, size_t out_max)
{
    size_t written = 0;
    int ret = mbedtls_base64_encode((unsigned char *)out, out_max, &written, in, in_len);
    if (ret == 0) out[written] = '\0';
    return ret == 0 ? (int)written : -1;
}

static int b64_decode(const char *in, uint8_t *out, size_t out_max, size_t *out_len)
{
    return mbedtls_base64_decode(out, out_max, out_len,
                                 (const unsigned char *)in, strlen(in));
}

/* BE hex string (from server) → LE EUI64 bytes */
static void be_to_eui64(const char *be_hex, uint8_t eui64_le[8])
{
    uint8_t be[8];
    for (int i = 0; i < 8; i++) {
        char byte_str[3] = { be_hex[i*2], be_hex[i*2+1], '\0' };
        be[i] = (uint8_t)strtol(byte_str, NULL, 16);
    }
    for (int i = 0; i < 8; i++) eui64_le[i] = be[7 - i];
}

/* LE EUI64 bytes → BE hex string */
static void eui64_to_be(const uint8_t eui64_le[8], char be_hex[17])
{
    for (int i = 0; i < 8; i++) {
        snprintf(&be_hex[i*2], 3, "%02x", eui64_le[7 - i]);
    }
    be_hex[16] = '\0';
}

static void ws_send_json(cJSON *root)
{
    if (!s_connected || !s_client) {
        cJSON_Delete(root);
        return;
    }
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (text) {
        /* Short timeout: this may be called from zigbee_task (via g_printer_event_cb).
         * A long block here stalls APS processing, causing retransmissions and
         * printer block-counter resets. Drop the send if WiFi/WS is busy. */
        esp_websocket_client_send_text(s_client, text, strlen(text), pdMS_TO_TICKS(10));
        free(text);
    }
}

static bool refresh_bridge_addr(void)
{
    return zigbee_get_extended_pan_id(s_bridge_addr);
}

/* ----- LP protocol outbound ----- */

static void send_bridge_online(void)
{
    if (!refresh_bridge_addr()) {
        ESP_LOGW(TAG, "Bridge address not ready yet; delaying bridge_online");
        return;
    }

    cJSON *msg = cJSON_CreateObject();
    if (s_legacy_mode) {
        cJSON_AddStringToObject(msg, "type",           "BridgeEvent");
        cJSON_AddStringToObject(msg, "bridge_address", s_bridge_addr);
        cJSON_AddNumberToObject(msg, "timestamp",      0);
        cJSON *jp = cJSON_AddObjectToObject(msg, "json_payload");
        cJSON_AddStringToObject(jp, "name",              "power_on");
        cJSON_AddStringToObject(jp, "model",             "B");
        cJSON_AddStringToObject(jp, "firmware_version",  FIRMWARE_VERSION);
        cJSON_AddStringToObject(jp, "ncp_version",       "");
        cJSON_AddStringToObject(jp, "local_ip_address",  "");
        cJSON_AddStringToObject(jp, "mac_address",       "");
        cJSON_AddStringToObject(jp, "uptime",            "0.00 0.00");
        cJSON_AddStringToObject(jp, "uboot_environment", "");
        cJSON_AddObjectToObject(jp, "network_info");
        ESP_LOGI(TAG, "→ BridgeEvent power_on");
    } else {
        cJSON_AddStringToObject(msg, "type",             "bridge_online");
        cJSON_AddStringToObject(msg, "bridge_address",   s_bridge_addr);
        cJSON_AddStringToObject(msg, "firmware_version", FIRMWARE_VERSION);
        ESP_LOGI(TAG, "→ bridge_online");
    }
    ws_send_json(msg);
    s_bridge_online_sent = true;
}

#if !DISABLE_ZIGBEE
static void send_join_request(const uint8_t eui64_le[8])
{
    char be[17];
    eui64_to_be(eui64_le, be);
    cJSON *msg = cJSON_CreateObject();
    if (s_legacy_mode) {
        cJSON_AddStringToObject(msg, "type",           "BridgeEvent");
        cJSON_AddStringToObject(msg, "bridge_address", s_bridge_addr);
        cJSON *jp = cJSON_AddObjectToObject(msg, "json_payload");
        cJSON_AddStringToObject(jp, "name",           "encryption_key_required");
        cJSON_AddStringToObject(jp, "device_address", be);
        ESP_LOGI(TAG, "→ BridgeEvent encryption_key_required for %s", be);
    } else {
        cJSON_AddStringToObject(msg, "type",           "printer_join_request");
        cJSON_AddStringToObject(msg, "bridge_address", s_bridge_addr);
        cJSON_AddStringToObject(msg, "device_address", be);
        cJSON_AddStringToObject(msg, "printer_type",   "littleprinter");
        ESP_LOGI(TAG, "→ printer_join_request for %s", be);
    }
    ws_send_json(msg);
}

static void send_printer_connected(const uint8_t eui64_le[8])
{
    char be[17];
    eui64_to_be(eui64_le, be);
    cJSON *msg = cJSON_CreateObject();
    if (s_legacy_mode) {
        cJSON_AddStringToObject(msg, "type",           "BridgeEvent");
        cJSON_AddStringToObject(msg, "bridge_address", s_bridge_addr);
        cJSON *jp = cJSON_AddObjectToObject(msg, "json_payload");
        cJSON_AddStringToObject(jp, "name",           "device_connect");
        cJSON_AddStringToObject(jp, "device_address", be);
        ESP_LOGI(TAG, "→ BridgeEvent device_connect for %s", be);
    } else {
        cJSON_AddStringToObject(msg, "type",           "printer_connected");
        cJSON_AddStringToObject(msg, "bridge_address", s_bridge_addr);
        cJSON_AddStringToObject(msg, "device_address", be);
        cJSON_AddStringToObject(msg, "printer_type",   "littleprinter");
        ESP_LOGI(TAG, "→ printer_connected for %s", be);
    }
    ws_send_json(msg);
    led_state_set(LED_PRINTER_CONNECTED);
}
#endif /* !DISABLE_ZIGBEE */

void ws_client_send_printer_event(const uint8_t eui64_le[8], uint16_t event_code,
                                  const uint8_t *payload, size_t payload_len)
{
    if (!s_connected) return;

    /* Build binary event payload matching lp_client.py:_forward_device_event */
    uint8_t binary[32];
    size_t  bin_len = 0;

    if (event_code == EVENT_HEARTBEAT && payload_len >= 14) {
        uint32_t uptime;
        memcpy(&uptime, &payload[10], 4);
        /* <HII + <I: event_code(2) + unused(4) + len(4) + uptime(4) */
        uint16_t ec = EVENT_HEARTBEAT;
        uint32_t unused = 0, blen = 4;
        memcpy(&binary[0], &ec,     2);
        memcpy(&binary[2], &unused, 4);
        memcpy(&binary[6], &blen,   4);
        memcpy(&binary[10], &uptime, 4);
        bin_len = 14;
    } else if (event_code == EVENT_DID_PRINT && payload_len >= 15) {
        uint8_t  print_type = payload[10];
        uint32_t print_id;
        memcpy(&print_id, &payload[11], 4);
        /* <HII + <BI: event_code(2) + print_id(4) + len(4) + print_type(1) + print_id(4) */
        uint16_t ec = EVENT_DID_PRINT;
        uint32_t blen = 5;
        memcpy(&binary[0], &ec,         2);
        memcpy(&binary[2], &print_id,   4);
        memcpy(&binary[6], &blen,       4);
        binary[10] = print_type;
        memcpy(&binary[11], &print_id,  4);
        bin_len = 15;
    } else {
        return;
    }

    char b64[64];
    if (b64_encode(binary, bin_len, b64, sizeof(b64)) < 0) return;

    char be[17];
    eui64_to_be(eui64_le, be);

    cJSON *msg = cJSON_CreateObject();
    if (s_legacy_mode) {
        cJSON_AddStringToObject(msg, "type",           "DeviceEvent");
        cJSON_AddStringToObject(msg, "bridge_address", s_bridge_addr);
        cJSON_AddStringToObject(msg, "device_address", be);
        cJSON_AddStringToObject(msg, "binary_payload", b64);
        cJSON_AddNumberToObject(msg, "timestamp",      0);
    } else {
        cJSON_AddStringToObject(msg, "type",           "printer_event");
        cJSON_AddStringToObject(msg, "bridge_address", s_bridge_addr);
        cJSON_AddStringToObject(msg, "device_address", be);
        cJSON_AddStringToObject(msg, "payload",        b64);
    }
    ws_send_json(msg);
}

/* ----- LP protocol inbound ----- */

static void handle_add_key(cJSON *data)
{
    cJSON *dev, *key, *cmd;
    if (s_legacy_mode) {
        /* BridgeCommand: {command_id(int), json_payload:{name, params:{device_address, encryption_key}}} */
        cJSON *jp = cJSON_GetObjectItem(data, "json_payload");
        if (!jp) return;
        cJSON *params = cJSON_GetObjectItem(jp, "params");
        if (!params) return;
        dev = cJSON_GetObjectItem(params, "device_address");
        key = cJSON_GetObjectItem(params, "encryption_key");
        cmd = cJSON_GetObjectItem(data, "command_id");
        if (!cJSON_IsString(dev) || !cJSON_IsString(key)) return;
    } else {
        /* add_key: {device_address, key, command_id(string)} */
        dev = cJSON_GetObjectItem(data, "device_address");
        key = cJSON_GetObjectItem(data, "key");
        cmd = cJSON_GetObjectItem(data, "command_id");
        if (!cJSON_IsString(dev) || !cJSON_IsString(key)) return;
    }

    uint8_t eui64_le[8];
    be_to_eui64(dev->valuestring, eui64_le);

    uint8_t key_bytes[16];
    size_t  key_len = 0;
    if (b64_decode(key->valuestring, key_bytes, sizeof(key_bytes), &key_len) != 0 ||
        key_len != 16) {
        ESP_LOGE(TAG, "add_key: bad key data");
        return;
    }

    ESP_LOGI(TAG, "← add_key for %s", dev->valuestring);
#if !DISABLE_ZIGBEE
    zigbee_install_link_key(eui64_le, key_bytes);
#endif

    /* Save paired device to NVS */
    nvs_config_save_device(eui64_le, key_bytes);

    cJSON *ack = cJSON_CreateObject();
    if (s_legacy_mode) {
        cJSON_AddStringToObject(ack, "type",           "BridgeCommandResponse");
        cJSON_AddStringToObject(ack, "bridge_address", s_bridge_addr);
        if (cJSON_IsNumber(cmd))
            cJSON_AddNumberToObject(ack, "command_id", cmd->valuedouble);
        cJSON_AddNumberToObject(ack, "return_code", 0);
        cJSON_AddNumberToObject(ack, "timestamp",   0);
    } else {
        cJSON_AddStringToObject(ack, "type", "key_ack");
        if (cmd && cJSON_IsString(cmd)) {
            char *end;
            long id = strtol(cmd->valuestring, &end, 10);
            if (*end == '\0') {
                cJSON_AddNumberToObject(ack, "command_id", (double)id);
            } else {
                cJSON_AddStringToObject(ack, "command_id", cmd->valuestring);
            }
        }
        cJSON_AddBoolToObject(ack, "success", true);
    }
    ws_send_json(ack);
}

static void handle_print(cJSON *data)
{
    cJSON *dev = cJSON_GetObjectItem(data, "device_address");
    cJSON *cmd = cJSON_GetObjectItem(data, "command_id");
    cJSON *payload = s_legacy_mode
        ? cJSON_GetObjectItem(data, "binary_payload")
        : cJSON_GetObjectItem(data, "payload");
    if (!cJSON_IsString(dev) || !cJSON_IsString(payload)) return;

    /* Decode base64 payload — worst-case size: base64 len * 3/4 + 3 */
    size_t b64_len = strlen(payload->valuestring);
    size_t max_out = (b64_len / 4) * 3 + 4;
    uint8_t *raw = malloc(max_out);
    if (!raw) { ESP_LOGE(TAG, "OOM"); return; }

    size_t raw_len = 0;
    if (b64_decode(payload->valuestring, raw, max_out, &raw_len) != 0) {
        ESP_LOGE(TAG, "print: base64 decode failed");
        free(raw);
        return;
    }

    PrintJob job = { 0 };
    be_to_eui64(dev->valuestring, job.eui64_le);
    if (s_legacy_mode) {
        if (cJSON_IsNumber(cmd))
            snprintf(job.command_id, sizeof(job.command_id), "%.0f", cmd->valuedouble);
    } else {
        if (cmd && cJSON_IsString(cmd))
            strlcpy(job.command_id, cmd->valuestring, sizeof(job.command_id));
    }
    job.payload     = raw;
    job.payload_len = raw_len;

    ESP_LOGI(TAG, "← print (cmd=%s) %zu bytes for %s",
             job.command_id, raw_len, dev->valuestring);

    if (xQueueSend(g_print_queue, &job, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGE(TAG, "print_queue full, dropping job");
        free(raw);
        cJSON *ack = cJSON_CreateObject();
        if (s_legacy_mode) {
            cJSON_AddStringToObject(ack, "type",           "DeviceCommandResponse");
            cJSON_AddStringToObject(ack, "bridge_address", s_bridge_addr);
            cJSON_AddStringToObject(ack, "device_address", dev->valuestring);
            if (cJSON_IsNumber(cmd))
                cJSON_AddNumberToObject(ack, "command_id", cmd->valuedouble);
            cJSON_AddNumberToObject(ack, "return_code", 0xE0); /* RSP_QUEUE_FULL */
            cJSON_AddNumberToObject(ack, "timestamp",   0);
        } else {
            cJSON_AddStringToObject(ack, "type", "print_ack");
            if (cmd && cJSON_IsString(cmd))
                cJSON_AddStringToObject(ack, "command_id", cmd->valuestring);
            cJSON_AddBoolToObject(ack, "success", false);
        }
        ws_send_json(ack);
    }
    /* Success ack is sent by print_task via ws_client_send_print_ack() */
}

void ws_client_send_print_ack(const char *command_id, const uint8_t eui64_le[8], bool success)
{
    cJSON *ack = cJSON_CreateObject();
    if (s_legacy_mode) {
        char be[17];
        eui64_to_be(eui64_le, be);
        cJSON_AddStringToObject(ack, "type",           "DeviceCommandResponse");
        cJSON_AddStringToObject(ack, "bridge_address", s_bridge_addr);
        cJSON_AddStringToObject(ack, "device_address", be);
        if (command_id && *command_id) {
            char *end;
            long id = strtol(command_id, &end, 10);
            if (*end == '\0') {
                cJSON_AddNumberToObject(ack, "command_id", (double)id);
            } else {
                cJSON_AddStringToObject(ack, "command_id", command_id);
            }
        }
        cJSON_AddNumberToObject(ack, "return_code", success ? 0 : 1);
        cJSON_AddNumberToObject(ack, "timestamp",   0);
    } else {
        (void)eui64_le;
        cJSON_AddStringToObject(ack, "type", "print_ack");
        /* Server expects command_id as int; parse from string if possible */
        if (command_id && *command_id) {
            char *end;
            long id = strtol(command_id, &end, 10);
            if (*end == '\0') {
                cJSON_AddNumberToObject(ack, "command_id", (double)id);
            } else {
                cJSON_AddStringToObject(ack, "command_id", command_id);
            }
        }
        cJSON_AddBoolToObject(ack, "success", success);
    }
    ws_send_json(ack);
}

static void dispatch_message(const char *text, int len)
{
    cJSON *data = cJSON_ParseWithLength(text, len);
    if (!data) {
        ESP_LOGW(TAG, "Non-JSON from server");
        return;
    }

    cJSON *type = cJSON_GetObjectItem(data, "type");
    if (type && cJSON_IsString(type)) {
        if (s_legacy_mode) {
            if (strcmp(type->valuestring, "DeviceCommand") == 0) {
                handle_print(data);
            } else if (strcmp(type->valuestring, "BridgeCommand") == 0) {
                handle_add_key(data);
            } else {
                ESP_LOGD(TAG, "Unhandled type: %s", type->valuestring);
            }
        } else {
            if (strcmp(type->valuestring, "add_key") == 0) {
                handle_add_key(data);
            } else if (strcmp(type->valuestring, "print") == 0) {
                handle_print(data);
            } else if (strcmp(type->valuestring, "test") == 0) {
                // don't print this test value for now
                // cJSON *val = cJSON_GetObjectItem(data, "value");
                // if (cJSON_IsNumber(val)) {
                //     ESP_LOGI(TAG, "← test value=%.0f", val->valuedouble);
                // }
            } else {
                ESP_LOGD(TAG, "Unhandled type: %s", type->valuestring);
            }
        }
    }
    cJSON_Delete(data);
}

/* ----- join queue drain ----- */

#if !DISABLE_ZIGBEE
static void drain_join_queue(void)
{
    PrinterJoinEvent ev;
    while (xQueueReceive(g_join_queue, &ev, 0) == pdTRUE) {
        if (ev.policy_decision == DENY_JOIN) {
            send_join_request(ev.eui64_le);
        } else {
            send_printer_connected(ev.eui64_le);
        }
    }
}
#endif /* !DISABLE_ZIGBEE */

/* ----- streaming helpers ----- */

/* Find needle in a memory region (no null terminator required). */
static const char *mem_find(const char *hay, size_t hay_len,
                             const char *needle, size_t needle_len)
{
    if (needle_len == 0 || needle_len > hay_len) return NULL;
    for (size_t i = 0; i <= hay_len - needle_len; i++) {
        if (memcmp(hay + i, needle, needle_len) == 0) return hay + i;
    }
    return NULL;
}

/* Extract a JSON string value by key from an unterminated buffer.
 * Handles both "key":"value" and "key": "value" (Python json.dumps default). */
static bool extract_json_str(const char *buf, size_t len, const char *key,
                               char *out, size_t out_max)
{
    char pattern[80];
    for (int sp = 0; sp <= 1; sp++) {
        int plen = snprintf(pattern, sizeof(pattern),
                            sp ? "\"%s\": \"" : "\"%s\":\"", key);
        const char *p = mem_find(buf, len, pattern, (size_t)plen);
        if (!p) continue;
        p += plen;
        size_t remain = len - (size_t)(p - buf);
        const char *e = memchr(p, '"', remain);
        if (!e) continue;
        size_t slen = (size_t)(e - p);
        if (slen >= out_max) slen = out_max - 1;
        memcpy(out, p, slen);
        out[slen] = '\0';
        return true;
    }
    return false;
}

/* Extract a JSON integer value by key (handles both "key":N and "key": N). */
static bool extract_json_int(const char *buf, size_t len, const char *key,
                              char *out, size_t out_max)
{
    char pattern[80];
    for (int sp = 0; sp <= 1; sp++) {
        int plen = snprintf(pattern, sizeof(pattern),
                            sp ? "\"%s\": " : "\"%s\":", key);
        const char *p = mem_find(buf, len, pattern, (size_t)plen);
        if (!p) continue;
        p += plen;
        if (*p == '"') continue;  /* string value — use extract_json_str instead */
        size_t remain = len - (size_t)(p - buf);
        size_t slen = 0;
        while (slen < remain && slen < out_max - 1 && p[slen] >= '0' && p[slen] <= '9')
            slen++;
        if (slen == 0) continue;
        memcpy(out, p, slen);
        out[slen] = '\0';
        return true;
    }
    return false;
}

/* Decode base64 chars into s_stream_buf, stopping at closing '"'. Returns true when done. */
static bool stream_b64_feed(const char *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        char c = data[i];
        if (c == '"') return true;
        if ((unsigned char)c <= ' ') continue;
        s_b64_carry[s_b64_carry_len++] = c;
        if (s_b64_carry_len == 4) {
            size_t out_len = 0;
            uint8_t tmp[3];
            if (mbedtls_base64_decode(tmp, sizeof(tmp), &out_len,
                                      (uint8_t *)s_b64_carry, 4) == 0
                && s_stream_pos + out_len <= s_stream_cap) {
                memcpy(s_stream_buf + s_stream_pos, tmp, out_len);
                s_stream_pos += out_len;
            }
            s_b64_carry_len = 0;
        }
    }
    return false;
}

static void stream_reset(void)
{
    free(s_stream_buf);
    s_stream_buf    = NULL;
    s_stream_state  = WS_STREAM_NONE;
    s_stream_cap    = 0;
    s_stream_pos    = 0;
    s_stream_total  = 0;
    s_b64_carry_len = 0;
    s_in_payload    = false;
    memset(&s_stream_job, 0, sizeof(s_stream_job));
}

static void stream_dispatch(void)
{
    /* Flush any remaining carry bytes (handles unpadded base64 tail) */
    if (s_b64_carry_len > 0) {
        while (s_b64_carry_len < 4) s_b64_carry[s_b64_carry_len++] = '=';
        size_t out_len = 0;
        uint8_t tmp[3];
        if (mbedtls_base64_decode(tmp, sizeof(tmp), &out_len,
                                  (uint8_t *)s_b64_carry, 4) == 0
            && s_stream_pos + out_len <= s_stream_cap) {
            memcpy(s_stream_buf + s_stream_pos, tmp, out_len);
            s_stream_pos += out_len;
        }
        s_b64_carry_len = 0;
    }

    ESP_LOGI(TAG, "← stream print (cmd=%s) %zu bytes", s_stream_job.command_id, s_stream_pos);
    s_stream_job.payload     = s_stream_buf;
    s_stream_job.payload_len = s_stream_pos;
    s_stream_buf = NULL;  /* hand off ownership to print_task */

    if (xQueueSend(g_print_queue, &s_stream_job, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGE(TAG, "print_queue full, dropping stream job");
        free(s_stream_job.payload);
        cJSON *ack = cJSON_CreateObject();
        if (s_legacy_mode) {
            char be[17];
            eui64_to_be(s_stream_job.eui64_le, be);
            cJSON_AddStringToObject(ack, "type",           "DeviceCommandResponse");
            cJSON_AddStringToObject(ack, "bridge_address", s_bridge_addr);
            cJSON_AddStringToObject(ack, "device_address", be);
            if (s_stream_job.command_id[0]) {
                char *end;
                long id = strtol(s_stream_job.command_id, &end, 10);
                cJSON_AddNumberToObject(ack, "command_id",
                    (*end == '\0') ? (double)id : (double)0);
            }
            cJSON_AddNumberToObject(ack, "return_code", 0xE0);
            cJSON_AddNumberToObject(ack, "timestamp",   0);
        } else {
            cJSON_AddStringToObject(ack, "type", "print_ack");
            if (s_stream_job.command_id[0])
                cJSON_AddStringToObject(ack, "command_id", s_stream_job.command_id);
            cJSON_AddBoolToObject(ack, "success", false);
        }
        ws_send_json(ack);
    }
    s_stream_state = WS_STREAM_NONE;
    s_stream_cap   = 0;
    s_stream_pos   = 0;
}

/* Accumulate a (potentially multi-chunk) text frame and dispatch when complete.
 * ESP-IDF splits messages larger than buffer_size into multiple DATA events,
 * all with op_code=1 but different payload_offset values. */
static void ws_data_accumulate(const esp_websocket_event_data_t *d)
{
    if (d->data_len <= 0) return;

    size_t offset = (size_t)d->payload_offset;
    size_t chunk  = (size_t)d->data_len;

    /* Handle ongoing stream */
    if (s_stream_state == WS_STREAM_PRINT) {
        if (s_in_payload) {
            bool done = stream_b64_feed(d->data_ptr, chunk);
            if (done || offset + chunk >= (size_t)s_stream_total)
                stream_dispatch();
        } else {
            /* Still scanning for the payload key */
            const char *pkey    = s_legacy_mode ? "\"binary_payload\":\"" : "\"payload\":\"";
            size_t      pkey_len = strlen(pkey);
            const char *pp      = mem_find(d->data_ptr, chunk, pkey, pkey_len);
            if (pp) {
                s_in_payload = true;
                pp += pkey_len;
                bool done = stream_b64_feed(pp, chunk - (size_t)(pp - d->data_ptr));
                if (done || offset + chunk >= (size_t)s_stream_total)
                    stream_dispatch();
            } else if (offset + chunk >= (size_t)s_stream_total) {
                ESP_LOGE(TAG, "stream: payload field not found");
                stream_reset();
            }
        }
        return;
    }

    if (s_stream_state == WS_STREAM_ERROR) {
        if (offset + chunk >= (size_t)s_stream_total)
            s_stream_state = WS_STREAM_NONE;
        return;
    }

    /* First chunk of a new message */
    if (d->payload_offset == 0) {
        stream_reset();

        /* Route ALL print messages through streaming — never buffer their raw JSON.
         * This avoids holding both the raw JSON and the decoded binary in RAM at once. */
        bool is_print = s_legacy_mode
            ? mem_find(d->data_ptr, chunk, "\"DeviceCommand\"", 15) != NULL
            : mem_find(d->data_ptr, chunk, "\"print\"", 7) != NULL;

        if (is_print) {
            char dev_str[17] = {0};
            bool got_dev = extract_json_str(d->data_ptr, chunk,
                                             "device_address", dev_str, sizeof(dev_str));
            if (!extract_json_str(d->data_ptr, chunk, "command_id",
                                   s_stream_job.command_id, sizeof(s_stream_job.command_id))) {
                extract_json_int(d->data_ptr, chunk, "command_id",
                                  s_stream_job.command_id, sizeof(s_stream_job.command_id));
            }
            if (got_dev)
                be_to_eui64(dev_str, s_stream_job.eui64_le);

            size_t decoded_cap = (size_t)d->payload_len * 3 / 4 + 4;
            s_stream_buf = malloc(decoded_cap);
            if (!s_stream_buf) {
                ESP_LOGE(TAG, "stream: OOM for decoded buffer (%zu B)", decoded_cap);
                s_stream_state = WS_STREAM_ERROR;
                s_stream_total = d->payload_len;
                return;
            }
            s_stream_cap   = decoded_cap;
            s_stream_total = d->payload_len;
            s_stream_state = WS_STREAM_PRINT;

            const char *pkey     = s_legacy_mode ? "\"binary_payload\":\"" : "\"payload\":\"";
            size_t      pkey_len = strlen(pkey);
            const char *pp       = mem_find(d->data_ptr, chunk, pkey, pkey_len);
            if (pp) {
                s_in_payload = true;
                pp += pkey_len;
                bool done = stream_b64_feed(pp, chunk - (size_t)(pp - d->data_ptr));
                if (done || chunk >= (size_t)d->payload_len)
                    stream_dispatch();
            }
            return;
        }

        /* Non-print message: buffer the full JSON (always small) */
        size_t need = (size_t)d->payload_len + 1;
        if (need > s_ws_buf_cap) {
            free(s_ws_buf);
            s_ws_buf = malloc(need);
            if (!s_ws_buf) {
                s_ws_buf_cap = 0;
                ESP_LOGE(TAG, "OOM for %d-byte WS message", d->payload_len);
                return;
            }
            s_ws_buf_cap = need;
        }
    }

    /* Buffered path for small messages */
    if (!s_ws_buf) return;

    if (offset + chunk > s_ws_buf_cap - 1) {
        ESP_LOGW(TAG, "WS reassembly overflow");
        return;
    }
    memcpy(s_ws_buf + offset, d->data_ptr, chunk);

    if (offset + chunk >= (size_t)d->payload_len) {
        s_ws_buf[d->payload_len] = '\0';
        ESP_LOGI(TAG, "← %d bytes", d->payload_len);
        dispatch_message(s_ws_buf, d->payload_len);
    }
}

/* ----- WebSocket event handler ----- */

static void ws_event_handler(void *arg, esp_event_base_t base,
                             int32_t event_id, void *event_data)
{
    esp_websocket_event_data_t *d = (esp_websocket_event_data_t *)event_data;

    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "WebSocket connected");
        s_connected = true;
        s_bridge_online_sent = false;
        led_state_set(LED_ZIGBEE_UP);
        send_bridge_online();
        break;

    case WEBSOCKET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "WebSocket disconnected (esp_err=0x%x, sock_errno=%d, tls_err=%d, tls_flags=%d, ws_status=%d)",
                 d->error_handle.esp_tls_last_esp_err,
                 d->error_handle.esp_transport_sock_errno,
                 d->error_handle.esp_tls_stack_err,
                 d->error_handle.esp_tls_cert_verify_flags,
                 d->error_handle.esp_ws_handshake_status_code);
        s_connected = false;
        s_bridge_online_sent = false;
        led_state_set(LED_WIFI_CONNECTING);
        stream_reset();
        break;

    case WEBSOCKET_EVENT_DATA:
        if (d->op_code == 1 && d->data_len > 0) /* text frame, possibly chunked */
            ws_data_accumulate(d);
        break;

    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGE(TAG, "WebSocket error");
        break;

    default:
        break;
    }
}

/* ----- task ----- */

void ws_client_task(void *arg)
{
    /* Give Zigbee startup a moment before the first connection attempt. */
    vTaskDelay(pdMS_TO_TICKS(2000));
    refresh_bridge_addr();

    /* Load server config from NVS, fall back to compile-time defaults. */
    char server_url[129]  = LP_SERVER_URL;
    char subprotocol[65]  = LP_SUBPROTOCOL;
    {
        char ssid_tmp[33], pass_tmp[65];
        nvs_config_load_wifi(ssid_tmp, pass_tmp, server_url, subprotocol, &s_legacy_mode);
        if (server_url[0] == '\0') {
            /* NVS had empty string — use compile-time default */
            strlcpy(server_url, LP_SERVER_URL, sizeof(server_url));
        }
        if (subprotocol[0] == '\0') {
            strlcpy(subprotocol, LP_SUBPROTOCOL, sizeof(subprotocol));
        }
    }
    ESP_LOGI(TAG, "Server: %s  subproto: %s  legacy: %d",
             server_url, subprotocol, s_legacy_mode);

    uint32_t backoff_ms = 1000;

    while (1) {
        ESP_LOGI(TAG, "Connecting to %s", server_url);

        if (ws_uri_uses_loopback(server_url)) {
            ESP_LOGE(TAG, "server_url points at loopback; on the ESP, 127.0.0.1/localhost is the device itself, not your WebSocket server");
        }

        bool uri_uses_tls = (strncmp(server_url, "wss://", 6) == 0);

        esp_websocket_client_config_t ws_cfg = {
            .uri                    = server_url,
            .subprotocol            = subprotocol,
            .transport              = uri_uses_tls ? WEBSOCKET_TRANSPORT_OVER_SSL
                                                   : WEBSOCKET_TRANSPORT_OVER_TCP,
            .crt_bundle_attach      = uri_uses_tls ? esp_crt_bundle_attach : NULL,
            .buffer_size            = 4096,
            .network_timeout_ms     = LP_NETWORK_TIMEOUT_MS,
            .ping_interval_sec      = 10,
            .disable_auto_reconnect = true,
        };

        s_client = esp_websocket_client_init(&ws_cfg);
        esp_websocket_register_events(s_client, WEBSOCKET_EVENT_ANY,
                                      ws_event_handler, NULL);
        esp_websocket_client_start(s_client);

        /* The client connects asynchronously. Wait for either a successful
         * connection followed by a later disconnect, or an initial connect timeout.
         */
        bool connected_once = false;
        TickType_t connect_deadline = xTaskGetTickCount() +
                                      pdMS_TO_TICKS(LP_NETWORK_TIMEOUT_MS + 2000);

        while (true) {
            if (esp_websocket_client_is_connected(s_client)) {
                connected_once = true;
                backoff_ms = 1000;
                if (!s_bridge_online_sent) {
                    send_bridge_online();
                }
#if !DISABLE_ZIGBEE
                drain_join_queue();
#endif
            } else if (connected_once) {
                break;
            } else if ((int32_t)(xTaskGetTickCount() - connect_deadline) >= 0) {
                ESP_LOGW(TAG, "WebSocket connect timed out");
                break;
            }

            vTaskDelay(pdMS_TO_TICKS(100));
        }

        esp_websocket_client_stop(s_client);
        esp_websocket_client_destroy(s_client);
        s_client    = NULL;
        s_connected = false;

        ESP_LOGW(TAG, "Reconnecting in %"PRIu32"ms", backoff_ms);
        vTaskDelay(pdMS_TO_TICKS(backoff_ms));
        backoff_ms = backoff_ms < 60000 ? backoff_ms * 2 : 60000;
    }
}
