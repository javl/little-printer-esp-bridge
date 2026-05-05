#include "zigbee.h"
#include "protocol.h"
#include "esp_log.h"
#include "esp_zigbee_core.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include <string.h>
#include <stdio.h>

static const char *TAG = "zigbee";

QueueHandle_t     g_join_queue       = NULL;
printer_event_cb_t g_printer_event_cb = NULL;

/* ZCL ACK synchronisation */
static EventGroupHandle_t s_zcl_events;
#define ZCL_ACK_BIT BIT0

static uint8_t  s_zcl_return_code = 0;
static uint8_t  s_zcl_seq         = 0;

/* Short-address table: simple linear scan (only ever one printer in practice) */
#define MAX_DEVICES 8
static struct { uint8_t eui64[8]; uint16_t short_addr; } s_addr_map[MAX_DEVICES];
static int s_addr_count = 0;

/* Pending link-key installs queued before stack is ready */
#define MAX_PENDING_KEYS 4
static struct { uint8_t eui64[8]; uint8_t key[16]; bool valid; } s_pending_keys[MAX_PENDING_KEYS];
static bool s_stack_ready = false;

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

/* ----- link key install ----- */

static void do_install_link_key(const uint8_t eui64_le[8], const uint8_t key[16])
{
    esp_zb_ieee_addr_t addr;
    memcpy(addr, eui64_le, 8);
    esp_zb_secur_link_key_exchange_set(addr, (uint8_t *)key);
    ESP_LOGI(TAG, "Link key installed for %02x%02x%02x%02x%02x%02x%02x%02x",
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
        do_install_link_key(eui64_le, key);
    } else {
        zigbee_preinstall_key(eui64_le, key);
    }
}

/* ----- incoming ZCL message ----- */

/*
 * Called by esp-zigbee-sdk when a ZCL frame arrives on cluster 0xFF00.
 * The SDK strips the APS/NWK headers; `message` contains the ZCL frame
 * starting at the ZCL frame control byte.
 *
 * ZCL manufacturer-specific frame layout (zigbee.py _build_zcl_frame):
 *   [0]   Frame control = 0x05
 *   [1-2] Manufacturer ID LE = 0x1002
 *   [3]   ZCL sequence
 *   [4]   Command ID = 0x01
 *   [5]   Block ID
 *   [6+]  Payload
 *
 * Device → bridge response (event) payload layout (_parse_device_event):
 *   [0-1]  event_code LE uint16
 *   [2-5]  cmd_id LE uint32
 *   [6-9]  payload_len LE uint32
 *   [10+]  event-specific data
 */
static esp_err_t zcl_incoming_handler(const esp_zb_zcl_custom_cluster_command_message_t *message)
{
    const uint8_t *p   = (const uint8_t *)message->data.value;
    size_t          len = message->data.size;

    /* Must be manufacturer-specific frame — check FC bit 2 */
    if (len < ZCL_HEADER_LEN || (p[0] & 0x04) == 0) return ESP_FAIL;

    /* Skip ZCL header to reach the device event payload */
    const uint8_t *payload     = p + ZCL_HEADER_LEN;
    size_t         payload_len = len - ZCL_HEADER_LEN;

    if (payload_len < 10) return ESP_FAIL;

    uint16_t event_code;
    memcpy(&event_code, payload, 2);

    if (event_code == EVENT_CMD_RESPONSE) {
        /* Byte 10 is return code (0x00 = success) */
        s_zcl_return_code = (payload_len > 10) ? payload[10] : 0xFF;
        xEventGroupSetBits(s_zcl_events, ZCL_ACK_BIT);
        ESP_LOGD(TAG, "ZCL ACK: return_code=0x%02x", s_zcl_return_code);
        return ESP_OK;
    }

    /* Forward heartbeat / did_print to ws_client via callback */
    if ((event_code == EVENT_HEARTBEAT || event_code == EVENT_DID_PRINT) && g_printer_event_cb) {
        /* Recover the EUI64 from the message source */
        esp_zb_ieee_addr_t src_addr;
        /* esp-zigbee-sdk provides source IEEE address in the ZDO/ZCL message context */
        memcpy(src_addr, message->info.src_address.u.ieee_addr, 8);
        g_printer_event_cb(src_addr, event_code, payload, payload_len);
    }
    return ESP_OK;
}

/* ----- send print job ----- */

bool zigbee_send_print_job(const uint8_t eui64_le[8],
                           const uint8_t **blocks, const size_t *block_sizes, int n_blocks)
{
    uint16_t short_addr = find_short_addr(eui64_le);
    if (short_addr == 0xFFFF) {
        ESP_LOGE(TAG, "No short addr for printer");
        return false;
    }

    /* Block ID cycles 0→1→...→255→1 (matching Python zigbee.py) */
    uint8_t block_id = 0;

    for (int i = 0; i < n_blocks; i++) {
        bool block_ok = false;
        for (int attempt = 0; attempt < 4 && !block_ok; attempt++) {
            if (attempt > 0) vTaskDelay(pdMS_TO_TICKS(1000));

            /* Build ZCL frame */
            uint8_t frame[MAX_BLOCK_SIZE + ZCL_HEADER_LEN];
            size_t frame_len = build_zcl_frame(block_id, blocks[i], block_sizes[i],
                                               s_zcl_seq, frame);

            /* Send via esp-zigbee-sdk — stack handles APS fragmentation */
            esp_zb_zcl_custom_cluster_cmd_req_t req = {
                .zcl_basic_cmd = {
                    .dst_addr_u.addr_short = short_addr,
                    .dst_endpoint          = ZB_ENDPOINT,
                    .src_endpoint          = ZB_ENDPOINT,
                },
                .address_mode     = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT,
                .profile_id       = PROFILE_ID,
                .cluster_id       = CLUSTER_ID,
                .custom_cmd_id    = ZCL_CMD_ID,
                .direction        = ESP_ZB_ZCL_CMD_DIRECTION_TO_SRV,
                .data.type        = ESP_ZB_ZCL_ATTR_TYPE_OCTET_STRING,
                .data.value       = frame,
                .data.size        = frame_len,
            };

            xEventGroupClearBits(s_zcl_events, ZCL_ACK_BIT);
            s_zcl_seq = (s_zcl_seq + 1) & 0xFF;

            esp_err_t err = esp_zb_zcl_custom_cluster_cmd_req(&req);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Block %d send error: %s (attempt %d)", i, esp_err_to_name(err), attempt + 1);
                continue;
            }

            /* Wait for ZCL ACK (printer response 0x80) */
            EventBits_t bits = xEventGroupWaitBits(s_zcl_events, ZCL_ACK_BIT,
                                                   pdTRUE, pdFALSE, pdMS_TO_TICKS(5000));
            if (!(bits & ZCL_ACK_BIT)) {
                ESP_LOGW(TAG, "Block %d ACK timeout (attempt %d)", i, attempt + 1);
                continue;
            }
            if (s_zcl_return_code != ZCL_RETURN_OK) {
                ESP_LOGW(TAG, "Block %d rejected (rc=0x%02x, attempt %d)",
                         i, s_zcl_return_code, attempt + 1);
                continue;
            }
            block_ok = true;
        }

        if (!block_ok) {
            ESP_LOGE(TAG, "Block %d failed after 4 attempts", i);
            return false;
        }

        block_id = (block_id == 255) ? 1 : (block_id + 1);
    }
    return true;
}

/* ----- app signal handler (join events) ----- */

void esp_zb_app_signal_handler(esp_zb_app_signal_t *signal_struct)
{
    esp_zb_app_signal_type_t sig = *signal_struct->p_app_signal;
    esp_err_t                err =  signal_struct->esp_err_status;

    switch (sig) {
    case ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT:
    case ESP_ZB_BDB_SIGNAL_STEERING:
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Zigbee coordinator started, PAN formed");
            s_stack_ready = true;
            /* Install any pre-queued keys */
            for (int i = 0; i < MAX_PENDING_KEYS; i++) {
                if (s_pending_keys[i].valid) {
                    do_install_link_key(s_pending_keys[i].eui64, s_pending_keys[i].key);
                    s_pending_keys[i].valid = false;
                }
            }
            /* Open network for joining */
            esp_zb_bdb_open_network(180);
        } else {
            ESP_LOGE(TAG, "Zigbee start failed: %s", esp_err_to_name(err));
        }
        break;

    case ESP_ZB_ZDO_SIGNAL_DEVICE_ANNCE: {
        /* Device announce: a device joined or rejoined */
        esp_zb_zdo_signal_device_annce_params_t *annce =
            (esp_zb_zdo_signal_device_annce_params_t *)esp_zb_app_signal_get_params(signal_struct);

        PrinterJoinEvent ev = { 0 };
        ev.node_id = annce->device_short_addr;
        memcpy(ev.eui64_le, annce->ieee_addr, 8);
        /* Device announce after accepted join: policy 0x00 */
        ev.policy_decision = 0x00;
        zigbee_register_short_addr(ev.eui64_le, ev.node_id);

        ESP_LOGI(TAG, "Device announce: node=0x%04x", ev.node_id);
        if (g_join_queue) {
            xQueueSend(g_join_queue, &ev, 0);
        }
        break;
    }

    case ESP_ZB_NWK_SIGNAL_PERMIT_JOIN_STATUS:
        ESP_LOGI(TAG, "Permit join: %s",
                 err == ESP_OK ? "open" : "closed");
        break;

    default:
        ESP_LOGD(TAG, "Unhandled signal: 0x%x", sig);
        break;
    }
}

/*
 * Trust-center join callback — fires before the device sends a Device Announce.
 * Used to detect DENY_JOIN (no key yet) vs accepted joins.
 *
 * esp-zigbee-sdk exposes this via esp_zb_bdb_set_legacy_device_rejoin_cb or
 * the trust-center join handler registered through the security callbacks.
 * The exact API depends on SDK version; this uses the common pattern.
 */
static void tc_join_handler(esp_zb_zdp_status_t status,
                             uint16_t node_id,
                             esp_zb_ieee_addr_t ieee_addr,
                             uint8_t update_device_status)
{
    /*
     * update_device_status bits (Zigbee spec):
     *   0x00 = standard join (key accepted)
     *   0x02 = join denied (no key / wrong key)
     */
    uint8_t policy = (update_device_status & 0x02) ? DENY_JOIN : 0x00;

    PrinterJoinEvent ev = { 0 };
    ev.node_id = node_id;
    memcpy(ev.eui64_le, ieee_addr, 8);
    ev.policy_decision = policy;

    ESP_LOGI(TAG, "TC join: node=0x%04x policy=0x%02x", node_id, policy);

    if (policy == 0x00) {
        zigbee_register_short_addr(ev.eui64_le, node_id);
    }

    if (g_join_queue) {
        xQueueSend(g_join_queue, &ev, 0);
    }
}

/* ----- init ----- */

void zigbee_init(void)
{
    s_zcl_events = xEventGroupCreate();

    esp_zb_platform_config_t platform_cfg = {
        .radio_config = ESP_ZB_DEFAULT_RADIO_CONFIG(),
        .host_config  = ESP_ZB_DEFAULT_HOST_CONFIG(),
    };
    esp_zb_platform_config(&platform_cfg);

    esp_zb_cfg_t zb_cfg = {
        .esp_zb_role         = ESP_ZB_DEVICE_TYPE_COORDINATOR,
        .install_code_policy = false,
        .nwk_cfg.zczr_cfg.max_children = 10,
    };
    esp_zb_init(&zb_cfg);

    /* Custom cluster 0xFF00 on endpoint 1 with profile 0xC000 */
    esp_zb_attribute_list_t *attr_list = esp_zb_zcl_attr_list_create(CLUSTER_ID);

    esp_zb_cluster_list_t *cluster_list = esp_zb_zcl_cluster_list_create();
    esp_zb_cluster_list_add_custom_cluster(cluster_list, attr_list,
                                           ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
    esp_zb_cluster_list_add_custom_cluster(cluster_list, attr_list,
                                           ESP_ZB_ZCL_CLUSTER_CLIENT_ROLE);

    esp_zb_ep_list_t *ep_list = esp_zb_ep_list_create();
    esp_zb_endpoint_config_t ep_cfg = {
        .endpoint       = ZB_ENDPOINT,
        .app_profile_id = PROFILE_ID,
        .app_device_id  = 1,
        .app_device_version = 0,
    };
    esp_zb_ep_list_add_ep(ep_list, cluster_list, ep_cfg);
    esp_zb_device_register(ep_list);

    /* Register incoming ZCL handler for cluster 0xFF00 */
    esp_zb_zcl_custom_cluster_handlers_update(
        (esp_zb_zcl_custom_cluster_handler_t){
            .cluster_id       = CLUSTER_ID,
            .cluster_role     = ESP_ZB_ZCL_CLUSTER_SERVER_ROLE,
            .custom_cluster_cmd_handler = zcl_incoming_handler,
        }
    );

    /* Security: allow preconfigured key joins */
    esp_zb_secur_network_security_mode_set(ESP_ZB_SECURITY_MODE_CENTRALIZED);
    esp_zb_tc_policy_set_allow_joins(true);

    /* Register TC join callback */
    esp_zb_bdb_set_trust_center_callback(tc_join_handler);

    esp_zb_set_primary_network_channel_set(ESP_ZB_TRANSCEIVER_ALL_CHANNELS_MASK);
}

void zigbee_task(void *arg)
{
    zigbee_init();
    ESP_ERROR_CHECK(esp_zb_start(false));
    /* esp_zb_main_loop_iteration() processes one ZBOSS tick; run it in a tight loop */
    while (1) {
        esp_zb_main_loop_iteration();
    }
    vTaskDelete(NULL);
}

void zigbee_get_extended_pan_id(char out[17])
{
    esp_zb_ieee_addr_t ext_pan_id;
    esp_zb_get_extended_pan_id(ext_pan_id);
    for (int i = 0; i < 8; i++) {
        snprintf(&out[i * 2], 3, "%02x", ext_pan_id[i]);
    }
    out[16] = '\0';
}
