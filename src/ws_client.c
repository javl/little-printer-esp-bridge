#include "ws_client.h"
#include "zigbee.h"
#include "protocol.h"
#include "nvs_config.h"
#include "config.h"
#include "esp_websocket_client.h"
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

static esp_websocket_client_handle_t s_client   = NULL;
static bool                          s_connected = false;
static char                          s_bridge_addr[17] = {0};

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
        esp_websocket_client_send_text(s_client, text, strlen(text), pdMS_TO_TICKS(2000));
        free(text);
    }
}

/* ----- LP protocol outbound ----- */

static void send_bridge_online(void)
{
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "type",             "bridge_online");
    cJSON_AddStringToObject(msg, "bridge_address",   s_bridge_addr);
    cJSON_AddStringToObject(msg, "firmware_version", FIRMWARE_VERSION);
    ws_send_json(msg);
    ESP_LOGI(TAG, "→ bridge_online");
}

static void send_join_request(const uint8_t eui64_le[8])
{
    char be[17];
    eui64_to_be(eui64_le, be);
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "type",           "printer_join_request");
    cJSON_AddStringToObject(msg, "bridge_address", s_bridge_addr);
    cJSON_AddStringToObject(msg, "device_address", be);
    ws_send_json(msg);
    ESP_LOGI(TAG, "→ printer_join_request for %s", be);
}

static void send_printer_connected(const uint8_t eui64_le[8])
{
    char be[17];
    eui64_to_be(eui64_le, be);
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "type",           "printer_connected");
    cJSON_AddStringToObject(msg, "bridge_address", s_bridge_addr);
    cJSON_AddStringToObject(msg, "device_address", be);
    ws_send_json(msg);
    ESP_LOGI(TAG, "→ printer_connected for %s", be);
}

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
    cJSON_AddStringToObject(msg, "type",           "printer_event");
    cJSON_AddStringToObject(msg, "bridge_address", s_bridge_addr);
    cJSON_AddStringToObject(msg, "device_address", be);
    cJSON_AddStringToObject(msg, "payload",        b64);
    ws_send_json(msg);
}

/* ----- LP protocol inbound ----- */

static void handle_add_key(cJSON *data)
{
    cJSON *dev = cJSON_GetObjectItem(data, "device_address");
    cJSON *key = cJSON_GetObjectItem(data, "key");
    cJSON *cmd = cJSON_GetObjectItem(data, "command_id");
    if (!dev || !key) return;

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
    zigbee_install_link_key(eui64_le, key_bytes);

    /* Save paired device to NVS */
    nvs_config_save_device(eui64_le, key_bytes);

    cJSON *ack = cJSON_CreateObject();
    cJSON_AddStringToObject(ack, "type",       "key_ack");
    if (cmd && cmd->valuestring)
        cJSON_AddStringToObject(ack, "command_id", cmd->valuestring);
    cJSON_AddBoolToObject(ack, "success", true);
    ws_send_json(ack);
}

static void handle_print(cJSON *data)
{
    cJSON *dev     = cJSON_GetObjectItem(data, "device_address");
    cJSON *payload = cJSON_GetObjectItem(data, "payload");
    cJSON *cmd     = cJSON_GetObjectItem(data, "command_id");
    if (!dev || !payload) return;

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
    if (cmd && cmd->valuestring)
        strlcpy(job.command_id, cmd->valuestring, sizeof(job.command_id));
    job.payload     = raw;
    job.payload_len = raw_len;

    ESP_LOGI(TAG, "← print (cmd=%s) %zu bytes for %s",
             job.command_id, raw_len, dev->valuestring);

    if (xQueueSend(g_print_queue, &job, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGE(TAG, "print_queue full, dropping job");
        free(raw);
        /* Send failure ack immediately if we can't queue */
        cJSON *ack = cJSON_CreateObject();
        cJSON_AddStringToObject(ack, "type", "print_ack");
        if (cmd && cmd->valuestring)
            cJSON_AddStringToObject(ack, "command_id", cmd->valuestring);
        cJSON_AddBoolToObject(ack, "success", false);
        ws_send_json(ack);
    }
    /* Success ack is sent by print_task via ws_client_send_print_ack() */
}

void ws_client_send_print_ack(const char *command_id, bool success)
{
    cJSON *ack = cJSON_CreateObject();
    cJSON_AddStringToObject(ack, "type", "print_ack");
    if (command_id && *command_id)
        cJSON_AddStringToObject(ack, "command_id", command_id);
    cJSON_AddBoolToObject(ack, "success", success);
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
    if (type && type->valuestring) {
        if (strcmp(type->valuestring, "add_key") == 0) {
            handle_add_key(data);
        } else if (strcmp(type->valuestring, "print") == 0) {
            handle_print(data);
        } else {
            ESP_LOGD(TAG, "Unhandled type: %s", type->valuestring);
        }
    }
    cJSON_Delete(data);
}

/* ----- join queue drain ----- */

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

/* ----- WebSocket event handler ----- */

static void ws_event_handler(void *arg, esp_event_base_t base,
                             int32_t event_id, void *event_data)
{
    esp_websocket_event_data_t *d = (esp_websocket_event_data_t *)event_data;

    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "WebSocket connected");
        s_connected = true;
        send_bridge_online();
        break;

    case WEBSOCKET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "WebSocket disconnected");
        s_connected = false;
        break;

    case WEBSOCKET_EVENT_DATA:
        if (d->op_code == 1 && d->data_len > 0) { /* text frame */
            dispatch_message(d->data_ptr, d->data_len);
        }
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
    /* Wait until bridge_addr is populated by zigbee stack */
    vTaskDelay(pdMS_TO_TICKS(2000));
    zigbee_get_extended_pan_id(s_bridge_addr);

    uint32_t backoff_ms = 1000;

    while (1) {
        ESP_LOGI(TAG, "Connecting to %s", LP_SERVER_URL);

        esp_websocket_client_config_t ws_cfg = {
            .uri         = LP_SERVER_URL,
            .subprotocol = LP_SUBPROTOCOL,
        };
        s_client = esp_websocket_client_init(&ws_cfg);
        esp_websocket_register_events(s_client, WEBSOCKET_EVENT_ANY,
                                      ws_event_handler, NULL);
        esp_websocket_client_start(s_client);

        /* Poll while connected: drain join queue and yield */
        while (true) {
            if (!esp_websocket_client_is_connected(s_client)) break;
            drain_join_queue();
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
