#include "zigbee.h"
#include "protocol.h"
#include "config.h"
#include "led_state.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_coex_i154.h"
#include "esp_coexist.h"
#include "esp_zigbee_attribute.h"
#include "aps/esp_zigbee_aps.h"
#include "esp_zigbee_cluster.h"
#include "esp_zigbee_core.h"
#include "zcl/esp_zigbee_zcl_basic.h"
#include "ezbee/zcl/zcl_core.h"
#include "ezbee/aps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "zigbee";

QueueHandle_t      g_join_queue       = NULL;
printer_event_cb_t g_printer_event_cb = NULL;

/* Two-phase per-block synchronization, mirroring the original Berg bridge
 * (api.pyc.py _blockingWrite): APS_SENT_BIT = MAC delivery confirm of all
 * fragments (original _pending_sent); ZCL_RESP_BIT = printer CMD_RESPONSE
 * (original _pending_response). The print loop waits SENT then RESP per block. */
static EventGroupHandle_t s_zcl_events        = NULL;
static SemaphoreHandle_t  s_network_ready_sem = NULL;
#define APS_SENT_BIT BIT0
#define ZCL_RESP_BIT BIT1

static uint8_t s_zcl_return_code   = 0xFF;  /* rc from last CMD_RESPONSE (payload[10]) */
static uint8_t s_aps_confirm_status = 0;    /* status from last APS data confirm (0=ok) */
/* Last ZCL sequence number received from the printer. The original bridge sends each
 * outgoing block with this value (framework.pyc.py _incomingZclSequenceNumber). */
static uint8_t s_incoming_zcl_seq = 0;
/* True only while zigbee_send_print_job is between sending a block and consuming its
 * CMD_RESPONSE. A CMD_RESPONSE arriving while false is a stale/duplicate delivery
 * (late ACK after a timeout, or an APS retry delivering a block twice) — the
 * suspected trigger of the rc=0x20 expected-block-counter desync. */
static volatile bool s_awaiting_cmd_response = false;

#define MAX_DEVICES 8
static struct { uint8_t eui64[8]; uint16_t short_addr; } s_addr_map[MAX_DEVICES];
static int s_addr_count = 0;

#define MAX_PENDING_KEYS 4
static struct { uint8_t eui64[8]; uint8_t key[16]; bool valid; } s_pending_keys[MAX_PENDING_KEYS];
static bool s_stack_ready = false;
static char s_extended_pan_id[17] = {0};

#define BASIC_STR_LEN_MAX 32

static bool parse_hex_key(const char *hex, uint8_t out[16])
{
    if (!hex || hex[0] == '\0') {
        return false;
    }

    if (strlen(hex) != 32) {
        ESP_LOGE(TAG, "Invalid Zigbee network key length: expected 32 hex chars");
        return false;
    }

    for (int i = 0; i < 16; i++) {
        char byte_str[3] = { hex[i * 2], hex[i * 2 + 1], '\0' };
        char *end = NULL;
        long value = strtol(byte_str, &end, 16);
        if (end != &byte_str[2] || value < 0 || value > 0xFF) {
            ESP_LOGE(TAG, "Invalid Zigbee network key hex at byte %d", i);
            return false;
        }
        out[i] = (uint8_t)value;
    }

    return true;
}

static uint32_t zigbee_channel_mask(uint8_t channel)
{
    return (channel >= 11 && channel <= 26) ? (1U << channel) : 0;
}

static void zigbee_make_zcl_string(uint8_t *dest, size_t dest_size, const char *src)
{
    size_t max_len = dest_size > 0 ? dest_size - 1 : 0;
    size_t copy_len = src ? strnlen(src, max_len) : 0;

    if (dest_size == 0) {
        return;
    }

    dest[0] = (uint8_t)copy_len;
    if (copy_len > 0) {
        memcpy(dest + 1, src, copy_len);
    }
    if (copy_len < max_len) {
        memset(dest + 1 + copy_len, 0, max_len - copy_len);
    }
}

static bool parse_extended_pan_id(const char *hex, esp_zb_ext_pan_id_t out)
{
    if (!hex || strlen(hex) != 16) {
        return false;
    }

    for (int i = 0; i < 8; i++) {
        char byte_str[3] = { hex[i * 2], hex[i * 2 + 1], '\0' };
        char *end = NULL;
        long value = strtol(byte_str, &end, 16);
        if (end != &byte_str[2] || value < 0 || value > 0xFF) {
            return false;
        }
        /* hex string is little-endian (LSB first); esp_zb_ext_pan_id_t is also LE */
        out[i] = (uint8_t)value;
    }

    return true;
}

static bool build_extended_pan_id(char out[17])
{
    /* Use fixed EPAN when configured (e.g. to match a previously-formed network).
     * TODO: remove ZIGBEE_EXTENDED_PAN_ID once printer is re-paired from scratch. */
    if (strlen(ZIGBEE_EXTENDED_PAN_ID) == 16) {
        memcpy(out, ZIGBEE_EXTENDED_PAN_ID, 17);
        return true;
    }

    uint8_t ieee_mac[8] = {0};
    esp_err_t err = esp_read_mac(ieee_mac, ESP_MAC_IEEE802154);

    if (err != ESP_OK) {
        uint8_t factory_mac[6] = {0};
        err = esp_efuse_mac_get_default(factory_mac);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to read hardware MAC for bridge ID: %s", esp_err_to_name(err));
            out[0] = '\0';
            return false;
        }

        /* LE format: 4 random-ish bytes (LSB first) then BERG suffix.
         * Use factory MAC bytes in reverse order as the LE prefix. */
        snprintf(out, 17, "%02x%02x%02x%02x%s",
                 factory_mac[5], factory_mac[4], factory_mac[3], factory_mac[2],
                 ZIGBEE_EXTENDED_PAN_ID_SUFFIX);
        return true;
    }

    /* LE format: 4 random-ish bytes (LSB first) then BERG suffix.
     * Use IEEE MAC bytes in reverse order as the LE prefix. */
    snprintf(out, 17, "%02x%02x%02x%02x%s",
             ieee_mac[7], ieee_mac[6], ieee_mac[5], ieee_mac[4],
             ZIGBEE_EXTENDED_PAN_ID_SUFFIX);
    return true;
}

static void zigbee_apply_reference_bridge_settings(void)
{
    esp_zb_set_tx_power(ZIGBEE_TX_POWER_DBM);
    ESP_ERROR_CHECK(esp_zb_aps_set_fragment_max_window_size(ZIGBEE_FRAGMENT_WINDOW_SIZE));
    ESP_ERROR_CHECK(esp_zb_aps_set_fragment_interframe_delay(ZIGBEE_FRAGMENT_DELAY_MS));
    esp_zb_tc_policy_set_distributed_security(false);

    /* Match Python bridge ALLOW_PRECONFIGURED_KEY_JOINS policy:
     * do not require a full TC link-key exchange after joining.
     * Lets devices with pre-configured link keys join without
     * being asked to re-exchange their transport key. */
    esp_zb_secur_link_key_exchange_required_set(false);

    if (ZIGBEE_NETWORK_KEY_HEX[0] != '\0') {
        uint8_t network_key[16] = {0};
        ESP_ERROR_CHECK(parse_hex_key(ZIGBEE_NETWORK_KEY_HEX, network_key) ? ESP_OK : ESP_ERR_INVALID_ARG);
        ESP_ERROR_CHECK(esp_zb_secur_network_key_set(network_key));
        ESP_LOGI(TAG, "Using configured Zigbee network key");
    } else {
        ESP_LOGI(TAG, "Using stack default Zigbee network key");
    }
}

/* ----- address map ----- */

void zigbee_register_short_addr(const uint8_t eui64_le[8], uint16_t short_addr)
{
    for (int i = 0; i < s_addr_count; i++) {
        if (memcmp(s_addr_map[i].eui64, eui64_le, 8) == 0) {
            s_addr_map[i].short_addr = short_addr;
            return;
        }
    }
    if (s_addr_count < MAX_DEVICES) {
        memcpy(s_addr_map[s_addr_count].eui64, eui64_le, 8);
        s_addr_map[s_addr_count].short_addr = short_addr;
        s_addr_count++;
    }
}

static uint16_t find_short_addr(const uint8_t eui64_le[8])
{
    for (int i = 0; i < s_addr_count; i++) {
        if (memcmp(s_addr_map[i].eui64, eui64_le, 8) == 0)
            return s_addr_map[i].short_addr;
    }
    return 0xFFFF;
}

static bool find_eui64_by_short_addr(uint16_t short_addr, uint8_t eui64_out[8])
{
    for (int i = 0; i < s_addr_count; i++) {
        if (s_addr_map[i].short_addr == short_addr) {
            memcpy(eui64_out, s_addr_map[i].eui64, 8);
            return true;
        }
    }
    return false;
}

/* ----- link key install ----- */

static void do_install_link_key(const uint8_t eui64_le[8], const uint8_t key[16])
{
    /* Set global TC link key; only one printer in practice so global key is fine */
    ezb_secur_set_global_link_key(key);
    ESP_LOGI(TAG, "Global link key set for %02x%02x%02x%02x%02x%02x%02x%02x",
             eui64_le[0], eui64_le[1], eui64_le[2], eui64_le[3],
             eui64_le[4], eui64_le[5], eui64_le[6], eui64_le[7]);
}

void zigbee_preinstall_key(const uint8_t eui64_le[8], const uint8_t key[16])
{
    for (int i = 0; i < MAX_PENDING_KEYS; i++) {
        if (!s_pending_keys[i].valid) {
            memcpy(s_pending_keys[i].eui64, eui64_le, 8);
            memcpy(s_pending_keys[i].key,   key,      16);
            s_pending_keys[i].valid = true;
            return;
        }
    }
}

void zigbee_install_link_key(const uint8_t eui64_le[8], const uint8_t key[16])
{
    if (s_stack_ready) {
        esp_zb_lock_acquire(portMAX_DELAY);
        do_install_link_key(eui64_le, key);
        esp_zb_lock_release();
    } else {
        zigbee_preinstall_key(eui64_le, key);
    }
}

/* ----- APS data indication sniffer (fires for every incoming APS frame, before ZCL) ----- */

static bool aps_data_indication_handler(const ezb_apsde_data_ind_t *ind)
{
    ESP_LOGI(TAG, "APS IND: src=0x%04x cluster=0x%04x profile=0x%04x "
             "src_ep=%d dst_ep=%d status=0x%02x sec_status=0x%02x lqi=%d asdu_len=%u",
             ind->src_address.u.short_addr,
             ind->cluster_id, ind->profile_id,
             ind->src_endpoint, ind->dst_endpoint,
             ind->status, ind->security_status, ind->lqi, ind->asdu_length);
    if (ind->asdu && ind->asdu_length > 0) {
        ESP_LOG_BUFFER_HEX(TAG, ind->asdu, ind->asdu_length);
    }

    /* The printer sends ZCL frames without APS security. The ZCL layer drops
     * APS-unsecured frames, so we parse and dispatch cluster 0xFF00 events here. */
    if (ind->status != 0 || ind->cluster_id != CLUSTER_ID || ind->profile_id != PROFILE_ID) {
        return false;
    }

    const uint8_t *asdu   = ind->asdu;
    uint16_t       asdu_len = ind->asdu_length;
    uint16_t       src_short = ind->src_address.u.short_addr;

    if (!asdu || asdu_len < 3) return false;

    uint8_t fc      = asdu[0];
    bool    mfr_spc = (fc & 0x04) != 0;
    bool    global  = (fc & 0x03) == 0x00;
    uint8_t hdr_len = mfr_spc ? 5 : 3;

    if (asdu_len <= hdr_len) return false;

    uint8_t cmd_id = asdu[hdr_len - 1];

    /* Track the printer's ZCL sequence number; the original bridge echoes it as the
     * seq of each outgoing block (_incomingZclSequenceNumber). seq is the byte before cmd_id. */
    s_incoming_zcl_seq = asdu[hdr_len - 2];

    /* ZCL Default Response (global cmd 0x0B): MAC-layer delivery only, not application ACK.
     * The printer sends this immediately on receipt; we wait for EVENT_CMD_RESPONSE (0xFFFF)
     * which the printer sends only after actually processing the block. */
    if (global && cmd_id == 0x0B && asdu_len >= (uint16_t)(hdr_len + 2)) {
        uint8_t rsp_to_cmd  = asdu[hdr_len];
        uint8_t status_code = asdu[hdr_len + 1];
        if (rsp_to_cmd == ZCL_CMD_ID) {
            ESP_LOGI(TAG, "← ZCL Default Response (APS-unsecured) status=0x%02x (MAC only, waiting for app ACK)", status_code);
        }
        return true;
    }

    /* Cluster-specific frame: printer events and cmd responses */
    const uint8_t *payload     = asdu + hdr_len;
    size_t         payload_len = asdu_len - hdr_len;

    if (payload_len < 2) return false;

    uint16_t event_code;
    memcpy(&event_code, payload, 2);

    if (event_code == EVENT_CMD_RESPONSE) {
        if (!s_awaiting_cmd_response) {
            ESP_LOGW(TAG, "← STALE ZCL CMD_RESPONSE (no block awaiting) rc=0x%02x len=%zu",
                     (payload_len > 10) ? payload[10] : 0xFF, payload_len);
            ESP_LOG_BUFFER_HEX(TAG, payload, payload_len);
            return true;
        }
        s_zcl_return_code = (payload_len > 10) ? payload[10] : 0xFF;
        xEventGroupSetBits(s_zcl_events, ZCL_RESP_BIT);
        ESP_LOGI(TAG, "← ZCL CMD_RESPONSE (APS-unsecured) rc=0x%02x len=%zu",
                 s_zcl_return_code, payload_len);
        return true;
    }

    if (event_code == EVENT_HEARTBEAT || event_code == EVENT_DID_PRINT ||
        event_code == EVENT_DID_POWER_ON) {
        uint8_t src_eui64[8] = {0};
        if (!find_eui64_by_short_addr(src_short, src_eui64)) {
            if (esp_zb_ieee_address_by_short(src_short, src_eui64) == ESP_OK) {
                zigbee_register_short_addr(src_eui64, src_short);
            } else {
                ESP_LOGW(TAG, "APS IND: EUI64 unknown for 0x%04x", src_short);
            }
        }
        ESP_LOGI(TAG, "← ZCL event 0x%04x (APS-unsecured) from 0x%04x", event_code, src_short);
        if (g_printer_event_cb) {
            g_printer_event_cb(src_eui64, event_code, payload, payload_len);
        }
        return true;
    }

    ESP_LOGW(TAG, "APS IND: unhandled event_code=0x%04x len=%zu from 0x%04x",
             event_code, payload_len, src_short);
    return false;
}

/* ----- raw ZCL frame sniffer (fires before cluster routing, after APS decrypt) ----- */

static bool zcl_raw_frame_handler(const ezb_zcl_raw_frame_t *f)
{
    ESP_LOGI(TAG, "RAW ZCL: cluster=0x%04x profile=0x%04x src_short=0x%04x src_ep=%d dst_ep=%d cmd=0x%02x mfr=0x%04x rssi=%d len=%u",
             f->header->cluster_id, f->header->profile_id,
             f->header->src_addr.u.short_addr,
             f->header->src_ep, f->header->dst_ep,
             f->header->cmd_id, f->header->manuf_code,
             f->header->rssi, f->payload_length);
    ESP_LOG_BUFFER_HEX(TAG, f->payload, f->payload_length);
    return false; /* don't consume — let stack continue routing */
}

/* ----- incoming ZCL handler ----- */

/*
 * Registered via esp_zb_core_action_handler_register.
 * The SDK strips the ZCL header; msg->data.value starts at the payload
 * AFTER the command ID byte.
 *
 * Printer → bridge event payload (_parse_device_event):
 *   [0-1]  event_code LE uint16
 *   [2-5]  cmd_id LE uint32
 *   [6-9]  payload_len LE uint32
 *   [10+]  event-specific data
 */
static esp_err_t core_action_handler(esp_zb_core_action_callback_id_t callback_id,
                                     const void *message)
{
    ESP_LOGI(TAG, "core_action_handler: callback_id=0x%x", (unsigned)callback_id);

    /* ZCL Default Response: printer ZCL stack sends this (general frame, cmd 0x0B)
     * when dis_default_resp=0 and no cluster-specific response is generated.
     * Routes to DEFAULT_RESP_CB_ID, NOT to REQ_CB_ID. */
    if (callback_id == ESP_ZB_CORE_CMD_DEFAULT_RESP_CB_ID) {
        const esp_zb_zcl_cmd_default_resp_message_t *resp =
            (const esp_zb_zcl_cmd_default_resp_message_t *)message;
        ESP_LOGI(TAG, "ZCL Default Response: resp_to_cmd=0x%02x status=0x%02x (MAC only, not app ACK)",
                 resp->resp_to_cmd, resp->status_code);
        /* Do not set ZCL_RESP_BIT here — this is a MAC-level default response, not the
         * printer's application ACK. Wait for EVENT_CMD_RESPONSE (cmd response 0x0080). */
        return ESP_OK;
    }

    if (callback_id != ESP_ZB_CORE_CMD_CUSTOM_CLUSTER_REQ_CB_ID &&
        callback_id != ESP_ZB_CORE_CMD_CUSTOM_CLUSTER_RESP_CB_ID) {
        ESP_LOGW(TAG, "core_action_handler: unhandled callback_id=0x%x", (unsigned)callback_id);
        return ESP_OK;
    }

    const esp_zb_zcl_custom_cluster_command_message_t *msg =
        (const esp_zb_zcl_custom_cluster_command_message_t *)message;

    ESP_LOGI(TAG, "Custom cluster msg: cluster=0x%04x profile=0x%04x src_short=0x%04x dst_ep=%d cb_type=%s",
             msg->info.cluster, msg->info.profile,
             msg->info.src_address.u.short_addr, msg->info.dst_endpoint,
             callback_id == ESP_ZB_CORE_CMD_CUSTOM_CLUSTER_REQ_CB_ID ? "REQ" : "RESP");

    if (msg->info.cluster != CLUSTER_ID) {
        ESP_LOGW(TAG, "Custom cluster: cluster 0x%04x != expected 0x%04x, ignoring",
                 msg->info.cluster, CLUSTER_ID);
        return ESP_OK;
    }

    const uint8_t *payload     = (const uint8_t *)msg->data.value;
    size_t         payload_len = msg->data.size;

    ESP_LOGI(TAG, "Payload len=%zu event_code_candidate=0x%04x", payload_len,
             payload_len >= 2 ? (uint16_t)(payload[0] | ((uint16_t)payload[1] << 8)) : 0xFFFFu);
    ESP_LOG_BUFFER_HEX(TAG, payload, payload_len);

    if (payload_len < 2) return ESP_OK;

    uint16_t event_code;
    memcpy(&event_code, payload, 2);

    if (event_code == EVENT_CMD_RESPONSE) {
        if (!s_awaiting_cmd_response) {
            ESP_LOGW(TAG, "STALE ZCL CMD_RESPONSE (no block awaiting) rc=0x%02x len=%zu",
                     (payload_len > 10) ? payload[10] : 0xFF, payload_len);
            return ESP_OK;
        }
        s_zcl_return_code = (payload_len > 10) ? payload[10] : 0xFF;
        xEventGroupSetBits(s_zcl_events, ZCL_RESP_BIT);
        ESP_LOGI(TAG, "ZCL CMD_RESPONSE rc=0x%02x", s_zcl_return_code);
        return ESP_OK;
    }

    if (event_code == EVENT_HEARTBEAT || event_code == EVENT_DID_PRINT ||
        event_code == EVENT_DID_POWER_ON) {
        /* The SDK typically provides only a short address in ZCL callbacks.
         * Look up the EUI64 from the address map so the server gets the correct
         * device_address (it was registered there on DEVICE_ANNCE). */
        uint8_t src_eui64[8] = {0};
        uint16_t src_short = msg->info.src_address.u.short_addr;
        if (!find_eui64_by_short_addr(src_short, src_eui64)) {
            /* Short addr not in map — SDK may have provided IEEE addr directly */
            memcpy(src_eui64, msg->info.src_address.u.ieee_addr, 8);
            ESP_LOGW(TAG, "Short addr 0x%04x not in map, using raw addr field", src_short);
        }
        ESP_LOGI(TAG, "← ZCL event 0x%04x from node 0x%04x", event_code, src_short);
        if (g_printer_event_cb) {
            g_printer_event_cb(src_eui64, event_code, payload, payload_len);
        } else {
            ESP_LOGW(TAG, "g_printer_event_cb is NULL — event dropped");
        }
    } else {
        ESP_LOGW(TAG, "Unknown event_code=0x%04x from 0x%04x len=%zu",
                 event_code, msg->info.src_address.u.short_addr, payload_len);
    }
    return ESP_OK;
}

/* ----- APS data confirm (MAC-delivery confirmation) ----- */

/*
 * Fires when an outgoing APS frame finishes delivery (after any APS retries),
 * carrying the final MAC-delivery status. Equivalent to the original bridge's
 * messageSentHandler → _pending_sent. The print loop waits for this BEFORE the
 * printer's CMD_RESPONSE so a block's APS transaction is fully settled before the
 * next block is sent (prevents retransmission duplicates → rc=0x20 desync).
 * Only our custom-cluster block sends matter here; ignore other clusters' confirms.
 */
static void aps_data_confirm_handler(const ezb_apsde_data_confirm_t *confirm)
{
    if (confirm->cluster_id != CLUSTER_ID || confirm->profile_id != PROFILE_ID) {
        return;
    }
    static bool first = true;
    if (first) {
        ESP_LOGI(TAG, "APS data-confirm callback active (status=0x%02x)", confirm->status);
        first = false;
    }
    s_aps_confirm_status = confirm->status;
    xEventGroupSetBits(s_zcl_events, APS_SENT_BIT);
}

/* ----- send print job ----- */

static bool do_send_block(uint16_t short_addr, uint8_t block_id,
                           const uint8_t *data, size_t data_size)
{
    /* Send via the raw APSDE-DATA request (not the high-level ZCL custom-cluster API):
     * only this path triggers ezb_apsde_data_confirm_handler — the MAC-delivery confirm
     * we wait on, equivalent to the original bridge's ezspSendUnicast + messageSentHandler.
     *
     * Build the ZCL frame exactly as the original api.pyc.py _blockingWrite:
     *   [FC=0x05][mfr_id LE][seq][cmd=0x01][block_id][data...]
     * seq = the last ZCL sequence number received from the printer
     * (original _incomingZclSequenceNumber), not an independent counter.
     *
     * tx_options ACK_TX|FRAG_PERMITTED == EMBER_APS_OPTION_RETRY|EMBER_APS_OPTION_FRAGMENT. */
    uint8_t frame[ZCL_HEADER_LEN + MAX_BLOCK_SIZE];
    size_t  frame_len = build_zcl_frame(block_id, data, data_size, s_incoming_zcl_seq, frame);

    ezb_apsde_data_req_t req = {
        .dst_address  = { .addr_mode = EZB_ADDR_MODE_SHORT, .u.short_addr = short_addr },
        .src_endpoint = ZB_ENDPOINT,
        .dst_endpoint = ZB_ENDPOINT,
        .cluster_id   = CLUSTER_ID,
        .profile_id   = PROFILE_ID,
        .radius       = 0,   /* 0 = stack default max radius (original leaves radius unset) */
        .tx_options   = EZB_APSDE_TX_OPT_ACK_TX | EZB_APSDE_TX_OPT_FRAG_PERMITTED,
        .asdu_length  = frame_len,
        .asdu         = frame,
    };

    esp_zb_lock_acquire(portMAX_DELAY);
    ezb_err_t err = ezb_apsde_data_request(&req);
    esp_zb_lock_release();

    return err == EZB_ERR_NONE;
}

bool zigbee_send_print_job(const uint8_t eui64_le[8],
                           const uint8_t **blocks, const size_t *block_sizes,
                           int n_blocks, bool wait_for_ack)
{
    uint16_t short_addr = find_short_addr(eui64_le);
    if (short_addr == 0xFFFF) {
        ESP_LOGE(TAG, "No short addr for printer");
        return false;
    }

    /* Faithful reproduction of the original Berg bridge api.pyc.py _blockingWrite.
     *
     * Per block, up to 4 attempts (APP_MAX_WRITE_ATTEMPTS) 1.0s apart (APP_RETRY_DELAY):
     *   1. send the block (block_id byte + <=512 data) as a fragmented unicast;
     *   2. wait for the APS delivery confirm (APS_SENT_BIT, 5s) FIRST — the original
     *      _pending_sent. Waiting for the whole APS transaction (incl. retries) to
     *      settle before the next block is what prevents retransmissions of a slow
     *      block from arriving as duplicates and desyncing the printer's expected-
     *      block counter (the rc=0x20 cascade);
     *   3. then wait for the printer CMD_RESPONSE (ZCL_RESP_BIT, 5s) — _pending_response.
     *   4. rc=0x00 -> accepted. Any other rc (0x20 INVALID_SEQUENCE, 0x80 INVALID_SIZE,
     *      0xE0 QUEUE_FULL) or timeout -> retry the SAME block (never advance).
     * After 4 failed attempts, abort the whole job (the original returns the error
     * code and stops; the server is then free to decide what to do). */
    uint8_t block_id = 0;

    for (int i = 0; i < n_blocks; i++) {
        bool    block_ok = false;
        uint8_t last_rc  = 0xFF;

        for (int attempt = 0; attempt < 4 && !block_ok; attempt++) {
            if (attempt > 0) {
                vTaskDelay(pdMS_TO_TICKS(1000));   /* APP_RETRY_DELAY */
            }

            xEventGroupClearBits(s_zcl_events, APS_SENT_BIT | ZCL_RESP_BIT);
            s_zcl_return_code = 0xFF;
            s_awaiting_cmd_response = true;

            if (!do_send_block(short_addr, block_id, blocks[i], block_sizes[i])) {
                s_awaiting_cmd_response = false;
                ESP_LOGW(TAG, "Block %d/%d send failed (attempt %d)", i + 1, n_blocks, attempt + 1);
                continue;
            }

            if (!wait_for_ack) { s_awaiting_cmd_response = false; block_ok = true; break; }

            /* Phase 1: MAC delivery confirm (original _pending_sent, 5s) */
            EventBits_t sent = xEventGroupWaitBits(s_zcl_events, APS_SENT_BIT,
                                                   pdFALSE, pdFALSE, pdMS_TO_TICKS(5000));
            if (!(sent & APS_SENT_BIT)) {
                s_awaiting_cmd_response = false;
                ESP_LOGW(TAG, "Block %d/%d delivery-confirm timeout (attempt %d)",
                         i + 1, n_blocks, attempt + 1);
                continue;  /* retry same block */
            }

            /* Phase 2: printer application response (original _pending_response, 5s) */
            EventBits_t resp = xEventGroupWaitBits(s_zcl_events, ZCL_RESP_BIT,
                                                   pdTRUE, pdFALSE, pdMS_TO_TICKS(5000));
            s_awaiting_cmd_response = false;
            if (!(resp & ZCL_RESP_BIT)) {
                ESP_LOGW(TAG, "Block %d/%d response timeout (attempt %d)",
                         i + 1, n_blocks, attempt + 1);
                continue;  /* retry same block */
            }

            last_rc = s_zcl_return_code;
            if (last_rc == ZCL_RETURN_OK) {
                ESP_LOGI(TAG, "Block %d/%d ok", i + 1, n_blocks);
                block_ok = true;
            } else {
                /* rc 0x20/0x80/0xE0: resend the SAME block (matches original) */
                ESP_LOGW(TAG, "Block %d/%d rc=0x%02x (attempt %d)",
                         i + 1, n_blocks, last_rc, attempt + 1);
            }
        }

        if (!block_ok) {
            ESP_LOGE(TAG, "Block %d/%d failed after 4 attempts (last rc=0x%02x), aborting print",
                     i + 1, n_blocks, last_rc);
            return false;
        }

        block_id = (block_id == 255) ? 1 : (block_id + 1);
    }

    return true;
}

/* ----- app signal handler ----- */

void esp_zb_app_signal_handler(esp_zb_app_signal_t *signal_struct)
{
    esp_zb_app_signal_type_t sig = *signal_struct->p_app_signal;
    esp_err_t                err =  signal_struct->esp_err_status;

    switch (sig) {
    case ESP_ZB_ZDO_SIGNAL_SKIP_STARTUP:
        ESP_LOGI(TAG, "Stack ready, starting initialization");
        esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_INITIALIZATION);
        break;

    case ESP_ZB_BDB_SIGNAL_DEVICE_FIRST_START:
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Factory new, forming network");
            esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_FORMATION);
        } else {
            ESP_LOGE(TAG, "First start failed: %s", esp_err_to_name(err));
        }
        break;

    case ESP_ZB_BDB_SIGNAL_FORMATION:
        if (err == ESP_OK) {
            uint8_t ch = esp_zb_get_current_channel();
            uint16_t pan_id = esp_zb_get_pan_id();
            esp_zb_ext_pan_id_t epan = {0};
            esp_zb_get_extended_pan_id(epan);
            char epan_hex[17];
            for (int i = 0; i < 8; i++) snprintf(epan_hex + i * 2, 3, "%02x", epan[i]);
            ESP_LOGI(TAG, "Network formed: PAN=0x%04x EPAN=%s channel=%u", pan_id, epan_hex, ch);
            memcpy(s_extended_pan_id, epan_hex, 16);
            s_extended_pan_id[16] = '\0';
            esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_STEERING);
        } else {
            ESP_LOGE(TAG, "Formation failed: %s", esp_err_to_name(err));
        }
        break;

    case ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT:
    case ESP_ZB_BDB_SIGNAL_STEERING:
        if (err == ESP_OK) {
#if FORCE_FACTORY_RESET
            if (sig == ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT) {
                ESP_LOGW(TAG, "FORCE_FACTORY_RESET set — wiping Zigbee NVS and rebooting...");
                esp_zb_factory_reset(); /* does not return */
            }
#endif
            /* After NVS restore (DEVICE_REBOOT), the stack uses the stored EPAN/channel.
             * Any esp_zb_set_extended_pan_id() / esp_zb_set_primary_network_channel_set()
             * calls in zigbee_init() are IGNORED for restored networks.
             * Verify the actual running EPAN ends with the BERG suffix (LE format).
             * If not, wipe Zigbee NVS and reboot so the next startup forms fresh. */
            if (sig == ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT) {
                esp_zb_ext_pan_id_t running_epan = {0};
                esp_zb_get_extended_pan_id(running_epan);
                /* Build running_hex in little-endian (LSB first) to match ZIGBEE_EXTENDED_PAN_ID string.
                 * running_epan[] is also LE (LSB at [0]), so iterate forward. */
                char running_hex[17] = {0};
                for (int i = 0; i < 8; i++) {
                    snprintf(running_hex + i * 2, 3, "%02x", running_epan[i]);
                }
                uint8_t running_ch = esp_zb_get_current_channel();
                ESP_LOGI(TAG, "Restored network: EPAN=%s channel=%u", running_hex, running_ch);

                /* When a full EPAN is configured, validate all 16 chars.
                 * When using MAC-derived EPAN, validate only the BERG suffix (chars 8-15 in LE). */
                bool epan_ok;
                if (strlen(ZIGBEE_EXTENDED_PAN_ID) == 16) {
                    epan_ok = (strncasecmp(running_hex, ZIGBEE_EXTENDED_PAN_ID, 16) == 0);
                } else {
                    epan_ok = (strncasecmp(running_hex + 8, ZIGBEE_EXTENDED_PAN_ID_SUFFIX, 8) == 0);
                }
                bool ch_ok   = (running_ch == ZIGBEE_PRIMARY_CHANNEL);
                if (!epan_ok || !ch_ok) {
                    ESP_LOGW(TAG,
                             "Stored network mismatch (epan_ok=%d ch_ok=%d)."
                             " Erasing Zigbee NVS and rebooting to re-form...",
                             epan_ok, ch_ok);
                    esp_zb_factory_reset(); /* erases zb_storage NVS and reboots — does not return */
                }
                /* Update s_extended_pan_id from what is actually running */
                memcpy(s_extended_pan_id, running_hex, 16);
                s_extended_pan_id[16] = '\0';
            }

            ESP_LOGI(TAG, "Coordinator started (EPAN=%s channel=%d permit_join=0x%02x)",
                     s_extended_pan_id[0] ? s_extended_pan_id : "<unavailable>",
                     ZIGBEE_PRIMARY_CHANNEL, ZIGBEE_PERMIT_JOIN_DURATION);
            s_stack_ready = true;
            if (s_network_ready_sem) xSemaphoreGive(s_network_ready_sem);
            led_state_set(LED_ZIGBEE_UP);
            esp_coex_ieee802154_txrx_pti_set(IEEE802154_HIGH);
            for (int i = 0; i < MAX_PENDING_KEYS; i++) {
                if (s_pending_keys[i].valid) {
                    do_install_link_key(s_pending_keys[i].eui64, s_pending_keys[i].key);
                    s_pending_keys[i].valid = false;
                }
            }
            esp_zb_bdb_open_network(ZIGBEE_PERMIT_JOIN_DURATION);
        } else {
            ESP_LOGE(TAG, "Zigbee start failed: %s", esp_err_to_name(err));
        }
        break;

    case ESP_ZB_ZDO_SIGNAL_DEVICE_ANNCE: {
        esp_zb_zdo_signal_device_annce_params_t *annce =
            (esp_zb_zdo_signal_device_annce_params_t *)
            esp_zb_app_signal_get_params(signal_struct->p_app_signal);

        PrinterJoinEvent ev = { 0 };
        ev.node_id = annce->device_short_addr;
        memcpy(ev.eui64_le, annce->ieee_addr, 8);
        ev.policy_decision = 0x00;
        zigbee_register_short_addr(ev.eui64_le, ev.node_id);

        ESP_LOGI(TAG, "Device announce: node=0x%04x", ev.node_id);
        if (g_join_queue) xQueueSend(g_join_queue, &ev, 0);
        break;
    }

    case ESP_ZB_ZDO_SIGNAL_DEVICE_UPDATE: {
        esp_zb_zdo_signal_device_update_params_t *update =
            (esp_zb_zdo_signal_device_update_params_t *)
            esp_zb_app_signal_get_params(signal_struct->p_app_signal);

        const char *status_str =
            (update->status == 0x00) ? "SECURE_REJOIN" :
            (update->status == 0x01) ? "UNSECURE_JOIN" :
            (update->status == 0x02) ? "DEVICE_LEFT"   :
            (update->status == 0x03) ? "TC_REJOIN"     : "?";
        ESP_LOGI(TAG, "Device update: node=0x%04x status=0x%02x(%s) tc_action=0x%02x",
                 update->short_addr, update->status, status_str, update->tc_action);

        /* Register short↔EUI64 mapping immediately; DEVICE_ANNCE may not follow for
         * SECURE_REJOIN after coordinator restart. Skip DEVICE_LEFT (0x02). */
        if (update->status != 0x02) {
            zigbee_register_short_addr(update->long_addr, update->short_addr);
        }

        /* UNSECURE_JOIN (0x01): new device — trigger printer_join_request so server
        * sends add_key before the printer retries. Also catch explicit DENY. */
        if (update->status == 0x01 || update->tc_action == ESP_ZB_ZDO_TC_ACTION_DENY) {
            PrinterJoinEvent ev = { 0 };
            ev.node_id = update->short_addr;
            memcpy(ev.eui64_le, update->long_addr, 8);
            ev.policy_decision = DENY_JOIN;
            ESP_LOGI(TAG, "Queueing join_request: node=0x%04x (status=0x%02x tc_action=0x%02x)",
                ev.node_id, update->status, update->tc_action);
            if (g_join_queue) xQueueSend(g_join_queue, &ev, 0);
        }
        /* DEVICE_LEFT (0x02): printer explicitly left — warn so we can see it in logs */
        if (update->status == 0x02) {
            ESP_LOGW(TAG, "Printer left network: node=0x%04x", update->short_addr);
        }
        /* TC_REJOIN (0x03): printer rejoining via TC — DEVICE_ANNCE will follow */
        if (update->status == 0x03) {
            ESP_LOGI(TAG, "Printer rejoining via TC: node=0x%04x", update->short_addr);
        }
        break;
    }

    case ESP_ZB_ZDO_SIGNAL_LEAVE_INDICATION: {
        /* A child/neighbour sent a Leave command (explicit depart). */
        esp_zb_zdo_signal_leave_indication_params_t *leave =
            (esp_zb_zdo_signal_leave_indication_params_t *)
            esp_zb_app_signal_get_params(signal_struct->p_app_signal);
        if (leave) {
            ESP_LOGW(TAG, "Device leave indication: node=0x%04x rejoin=%d "
                     "eui64=%02x%02x%02x%02x%02x%02x%02x%02x",
                     leave->short_addr, leave->rejoin,
                     leave->device_addr[7], leave->device_addr[6],
                     leave->device_addr[5], leave->device_addr[4],
                     leave->device_addr[3], leave->device_addr[2],
                     leave->device_addr[1], leave->device_addr[0]);
        } else {
            ESP_LOGW(TAG, "Device leave indication (no params)");
        }
        break;
    }

    case ESP_ZB_ZDO_DEVICE_UNAVAILABLE: {
        /* Stack could not reach device (no MAC/APS ACK, no response to addr request). */
        esp_zb_zdo_device_unavailable_params_t *unavail =
            (esp_zb_zdo_device_unavailable_params_t *)
            esp_zb_app_signal_get_params(signal_struct->p_app_signal);
        if (unavail) {
            ESP_LOGW(TAG, "Device unavailable: node=0x%04x "
                     "eui64=%02x%02x%02x%02x%02x%02x%02x%02x",
                     unavail->short_addr,
                     unavail->long_addr[7], unavail->long_addr[6],
                     unavail->long_addr[5], unavail->long_addr[4],
                     unavail->long_addr[3], unavail->long_addr[2],
                     unavail->long_addr[1], unavail->long_addr[0]);
        }
        break;
    }

    case ESP_ZB_ZDO_SIGNAL_DEVICE_AUTHORIZED: {
        /* Fires after TC completes (or fails) link-key exchange for a joining device. */
        esp_zb_zdo_signal_device_authorized_params_t *auth =
            (esp_zb_zdo_signal_device_authorized_params_t *)
            esp_zb_app_signal_get_params(signal_struct->p_app_signal);
        if (auth) {
            ESP_LOGI(TAG, "Device authorized: node=0x%04x auth_type=%d auth_status=%d",
                     auth->short_addr, auth->authorization_type, auth->authorization_status);
        }
        break;
    }

    case ESP_ZB_NWK_SIGNAL_PERMIT_JOIN_STATUS:
        ESP_LOGI(TAG, "Permit join: %s", err == ESP_OK ? "open" : "closed");
        break;

    case ESP_ZB_NWK_SIGNAL_DEVICE_ASSOCIATED: {
        /* Fires at MAC/NWK level when any device (even with wrong key) tries to associate. */
        esp_zb_zdo_signal_device_annce_params_t *assoc =
            (esp_zb_zdo_signal_device_annce_params_t *)
            esp_zb_app_signal_get_params(signal_struct->p_app_signal);
        if (assoc) {
            ESP_LOGI(TAG, "NWK device associated: node=0x%04x err=%s",
                     assoc->device_short_addr, esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "NWK device associated (no params) err=%s", esp_err_to_name(err));
        }
        break;
    }

    default:
        ESP_LOGI(TAG, "Unhandled signal: 0x%x err=%s", sig, esp_err_to_name(err));
        break;
    }
}

/* ----- init ----- */

void zigbee_init(void)
{
    uint32_t channel_mask = zigbee_channel_mask(ZIGBEE_PRIMARY_CHANNEL);

    s_zcl_events        = xEventGroupCreate();
    s_network_ready_sem = xSemaphoreCreateBinary();

    esp_zb_platform_config_t platform_cfg = {
        .radio_config = { .radio_mode = ZB_RADIO_MODE_NATIVE },
        .host_config  = { .host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE },
    };
    esp_zb_platform_config(&platform_cfg);

    esp_zb_cfg_t zb_cfg = {
        .esp_zb_role         = ESP_ZB_DEVICE_TYPE_COORDINATOR,
        .install_code_policy = false,
        .nwk_cfg.zczr_cfg.max_children = 10,
    };
    esp_zb_init(&zb_cfg);
    zigbee_apply_reference_bridge_settings();

    esp_zb_ext_pan_id_t ext_pan_id = {0};
    if (build_extended_pan_id(s_extended_pan_id) &&
        parse_extended_pan_id(s_extended_pan_id, ext_pan_id)) {
        esp_zb_set_extended_pan_id(ext_pan_id);
        ESP_LOGI(TAG, "Using Extended PAN ID %s", s_extended_pan_id);
    } else {
        ESP_LOGE(TAG, "Failed to derive Extended PAN ID from hardware MAC");
    }

    esp_zb_core_action_handler_register(core_action_handler);
    ezb_zcl_raw_command_handler_register(zcl_raw_frame_handler);
    ezb_apsde_data_indication_handler_register(aps_data_indication_handler);
    ezb_apsde_data_confirm_handler_register(aps_data_confirm_handler);

    esp_zb_basic_cluster_cfg_t basic_cfg = {
        .zcl_version = ESP_ZB_ZCL_BASIC_ZCL_VERSION_DEFAULT_VALUE,
        .power_source = ESP_ZB_ZCL_BASIC_POWER_SOURCE_DC_SOURCE,
    };
    esp_zb_attribute_list_t *basic_srv = esp_zb_basic_cluster_create(&basic_cfg);
    esp_zb_attribute_list_t *basic_cli = esp_zb_zcl_attr_list_create(ESP_ZB_ZCL_CLUSTER_ID_BASIC);
    esp_zb_attribute_list_t *attr_srv = esp_zb_zcl_attr_list_create(CLUSTER_ID);
    esp_zb_attribute_list_t *attr_cli = esp_zb_zcl_attr_list_create(CLUSTER_ID);

    uint8_t manufacturer_name[BASIC_STR_LEN_MAX + 1] = {0};
    uint8_t model_identifier[BASIC_STR_LEN_MAX + 1] = {0};
    uint8_t sw_build_id[BASIC_STR_LEN_MAX + 1] = {0};
    zigbee_make_zcl_string(manufacturer_name, sizeof(manufacturer_name), "Berg");
    zigbee_make_zcl_string(model_identifier, sizeof(model_identifier), "Little Printer Bridge");
    zigbee_make_zcl_string(sw_build_id, sizeof(sw_build_id), FIRMWARE_VERSION);

    ESP_ERROR_CHECK(esp_zb_basic_cluster_add_attr(basic_srv,
                    ESP_ZB_ZCL_ATTR_BASIC_MANUFACTURER_NAME_ID, manufacturer_name));
    ESP_ERROR_CHECK(esp_zb_basic_cluster_add_attr(basic_srv,
                    ESP_ZB_ZCL_ATTR_BASIC_MODEL_IDENTIFIER_ID, model_identifier));
    ESP_ERROR_CHECK(esp_zb_basic_cluster_add_attr(basic_srv,
                    ESP_ZB_ZCL_ATTR_BASIC_SW_BUILD_ID, sw_build_id));

    esp_zb_cluster_list_t *cluster_list = esp_zb_zcl_cluster_list_create();
    esp_zb_cluster_list_add_basic_cluster(cluster_list, basic_srv,
                                          ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
    esp_zb_cluster_list_add_basic_cluster(cluster_list, basic_cli,
                                          ESP_ZB_ZCL_CLUSTER_CLIENT_ROLE);
    esp_zb_cluster_list_add_custom_cluster(cluster_list, attr_srv,
                                           ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
    esp_zb_cluster_list_add_custom_cluster(cluster_list, attr_cli,
                                           ESP_ZB_ZCL_CLUSTER_CLIENT_ROLE);

    esp_zb_ep_list_t *ep_list = esp_zb_ep_list_create();
    esp_zb_endpoint_config_t ep_cfg = {
        .endpoint           = ZB_ENDPOINT,
        .app_profile_id     = PROFILE_ID,
        .app_device_id      = 1,
        .app_device_version = 0,
    };
    esp_zb_ep_list_add_ep(ep_list, cluster_list, ep_cfg);
    esp_zb_device_register(ep_list);

    esp_zb_secur_network_security_enable(true);
    ESP_ERROR_CHECK(channel_mask ? ESP_OK : ESP_ERR_INVALID_ARG);
    esp_zb_set_primary_network_channel_set(channel_mask);
    esp_zb_set_secondary_network_channel_set(channel_mask);

    ESP_LOGI(TAG, "Zigbee init: channel=%d mask=0x%08lx tx_power=%d frag_window=%d frag_delay_ms=%d basic+custom clusters on ep=%d",
             ZIGBEE_PRIMARY_CHANNEL, (unsigned long)channel_mask, ZIGBEE_TX_POWER_DBM,
             ZIGBEE_FRAGMENT_WINDOW_SIZE, ZIGBEE_FRAGMENT_DELAY_MS, ZB_ENDPOINT);
}

void zigbee_task(void *arg)
{
    ESP_ERROR_CHECK(esp_zb_start(false));
    esp_zb_stack_main_loop();
    vTaskDelete(NULL);
}

void zigbee_wait_network_ready(void)
{
    xSemaphoreTake(s_network_ready_sem, portMAX_DELAY);
    xSemaphoreGive(s_network_ready_sem);
}

bool zigbee_get_extended_pan_id(char out[17])
{
    esp_zb_ext_pan_id_t ext_pan_id;

    if (!s_extended_pan_id[0] && !build_extended_pan_id(s_extended_pan_id)) {
        out[0] = '\0';
        return false;
    }

    if (!parse_extended_pan_id(s_extended_pan_id, ext_pan_id)) {
        out[0] = '\0';
        return false;
    }

    memcpy(out, s_extended_pan_id, 16);
    out[16] = '\0';
    return true;
}
