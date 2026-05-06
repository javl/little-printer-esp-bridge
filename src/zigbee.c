#include "zigbee.h"
#include "protocol.h"
#include "config.h"
#include "led_state.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_coex_i154.h"
#include "esp_zigbee_attribute.h"
#include "aps/esp_zigbee_aps.h"
#include "esp_zigbee_cluster.h"
#include "esp_zigbee_core.h"
#include "zcl/esp_zigbee_zcl_basic.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "zigbee";

QueueHandle_t      g_join_queue       = NULL;
printer_event_cb_t g_printer_event_cb = NULL;

static EventGroupHandle_t s_zcl_events;
#define ZCL_ACK_BIT BIT0

static uint8_t s_zcl_return_code = 0;
static uint8_t s_zcl_seq         = 0;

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
        /* hex string is big-endian (MSB first); esp_zb_ext_pan_id_t is little-endian (LSB at [0]) */
        out[7 - i] = (uint8_t)value;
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

        /* Manual test override point: replace the final 4 bytes here if you want
         * to force a specific Extended PAN ID instead of using the MAC-derived suffix.
         */
        snprintf(out, 17, "%s%02x%02x%02x%02x",
                 ZIGBEE_EXTENDED_PAN_ID_PREFIX,
                 factory_mac[2], factory_mac[3], factory_mac[4], factory_mac[5]);
        return true;
    }

    /* Manual test override point: replace the final 4 bytes here if you want
     * to force a specific Extended PAN ID instead of using the MAC-derived suffix.
     */
    snprintf(out, 17, "%s%02x%02x%02x%02x",
             ZIGBEE_EXTENDED_PAN_ID_PREFIX,
             ieee_mac[4], ieee_mac[5], ieee_mac[6], ieee_mac[7]);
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
    if (callback_id != ESP_ZB_CORE_CMD_CUSTOM_CLUSTER_REQ_CB_ID)
        return ESP_OK;

    const esp_zb_zcl_custom_cluster_command_message_t *msg =
        (const esp_zb_zcl_custom_cluster_command_message_t *)message;

    if (msg->info.cluster != CLUSTER_ID)
        return ESP_OK;

    const uint8_t *payload     = (const uint8_t *)msg->data.value;
    size_t         payload_len = msg->data.size;

    if (payload_len < 2) return ESP_OK;

    uint16_t event_code;
    memcpy(&event_code, payload, 2);

    if (event_code == EVENT_CMD_RESPONSE) {
        s_zcl_return_code = (payload_len > 10) ? payload[10] : 0xFF;
        xEventGroupSetBits(s_zcl_events, ZCL_ACK_BIT);
        ESP_LOGI(TAG, "ZCL ACK rc=0x%02x", s_zcl_return_code);
        return ESP_OK;
    }

    if ((event_code == EVENT_HEARTBEAT || event_code == EVENT_DID_PRINT ||
         event_code == EVENT_DID_POWER_ON) && g_printer_event_cb) {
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
        g_printer_event_cb(src_eui64, event_code, payload, payload_len);
    }
    return ESP_OK;
}

/* ----- send print job ----- */

bool zigbee_send_print_job(const uint8_t eui64_le[8],
                           const uint8_t **blocks, const size_t *block_sizes,
                           int n_blocks, bool wait_for_ack)
{
    uint16_t short_addr = find_short_addr(eui64_le);
    if (short_addr == 0xFFFF) {
        ESP_LOGE(TAG, "No short addr for printer");
        return false;
    }

    uint8_t block_id = 0;

    /* Raise 802.15.4 coexistence priority so WiFi doesn't grab the radio
     * during the ZCL ACK window. Restored to MIDDLE after the job. */
    esp_coex_ieee802154_txrx_pti_set(IEEE802154_HIGH);

    for (int i = 0; i < n_blocks; i++) {
        bool block_ok = false;
        for (int attempt = 0; attempt < 4 && !block_ok; attempt++) {
            if (attempt > 0) vTaskDelay(pdMS_TO_TICKS(1000));

            /* Build payload: [block_id, data...]; SDK adds ZCL header */
            uint8_t payload[1 + MAX_BLOCK_SIZE];
            payload[0] = block_id;
            memcpy(payload + 1, blocks[i], block_sizes[i]);
            size_t payload_len = 1 + block_sizes[i];

            esp_zb_zcl_custom_cluster_cmd_req_t req = {
                .zcl_basic_cmd = {
                    .dst_addr_u.addr_short = short_addr,
                    .dst_endpoint          = ZB_ENDPOINT,
                    .src_endpoint          = ZB_ENDPOINT,
                },
                .address_mode    = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT,
                .profile_id      = PROFILE_ID,
                .cluster_id      = CLUSTER_ID,
                .manuf_specific  = 1,
                .direction       = ESP_ZB_ZCL_CMD_DIRECTION_TO_SRV,
                .dis_default_resp = 0,
                .manuf_code      = MANUFACTURER_ID,
                .custom_cmd_id   = ZCL_CMD_ID,
                .data.type       = ESP_ZB_ZCL_ATTR_TYPE_OCTET_STRING,
                .data.value      = payload,
                .data.size       = payload_len,
            };

            xEventGroupClearBits(s_zcl_events, ZCL_ACK_BIT);
            s_zcl_seq = (s_zcl_seq + 1) & 0xFF;

            esp_zb_lock_acquire(portMAX_DELAY);
            uint8_t tsn = esp_zb_zcl_custom_cluster_cmd_req(&req);
            esp_zb_lock_release();

            if (tsn == ESP_ZB_ZCL_INVALID_TSN) {
                ESP_LOGW(TAG, "Block %d send failed (attempt %d)", i, attempt + 1);
                continue;
            }

            if (wait_for_ack) {
                EventBits_t bits = xEventGroupWaitBits(s_zcl_events, ZCL_ACK_BIT,
                                                       pdTRUE, pdFALSE, pdMS_TO_TICKS(2000));
                if (!(bits & ZCL_ACK_BIT)) {
                    ESP_LOGW(TAG, "Block %d ACK timeout (attempt %d)", i, attempt + 1);
                    continue;
                }
                if (s_zcl_return_code != ZCL_RETURN_OK) {
                    ESP_LOGW(TAG, "Block %d rejected rc=0x%02x (attempt %d)",
                             i, s_zcl_return_code, attempt + 1);
                    continue;
                }
            }
            block_ok = true;
        }

        if (!block_ok) {
            ESP_LOGE(TAG, "Block %d failed after 4 attempts", i);
            esp_coex_ieee802154_txrx_pti_set(IEEE802154_MIDDLE);
            return false;
        }

        block_id = (block_id == 255) ? 1 : (block_id + 1);
    }

    esp_coex_ieee802154_txrx_pti_set(IEEE802154_MIDDLE);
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
            ESP_LOGI(TAG, "Network formed, starting steering");
            esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_STEERING);
        } else {
            ESP_LOGE(TAG, "Formation failed: %s", esp_err_to_name(err));
        }
        break;

    case ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT:
    case ESP_ZB_BDB_SIGNAL_STEERING:
        if (err == ESP_OK) {
#ifdef FORCE_FACTORY_RESET
            if (sig == ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT) {
                ESP_LOGW(TAG, "FORCE_FACTORY_RESET set — wiping Zigbee NVS and rebooting...");
                esp_zb_factory_reset(); /* does not return */
            }
#endif
            /* After NVS restore (DEVICE_REBOOT), the stack uses the stored EPAN/channel.
             * Any esp_zb_set_extended_pan_id() / esp_zb_set_primary_network_channel_set()
             * calls in zigbee_init() are IGNORED for restored networks.
             * Verify the actual running EPAN starts with the BERG prefix.
             * If not, wipe Zigbee NVS and reboot so the next startup forms fresh. */
            if (sig == ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT) {
                esp_zb_ext_pan_id_t running_epan = {0};
                esp_zb_get_extended_pan_id(running_epan);
                /* Build running_hex in big-endian (MSB first) to match ZIGBEE_EXTENDED_PAN_ID string.
                 * running_epan[] is little-endian (LSB at [0]), so iterate in reverse. */
                char running_hex[17] = {0};
                for (int i = 0; i < 8; i++) {
                    snprintf(running_hex + i * 2, 3, "%02x", running_epan[7 - i]);
                }
                uint8_t running_ch = esp_zb_get_current_channel();
                ESP_LOGI(TAG, "Restored network: EPAN=%s channel=%u", running_hex, running_ch);

                /* When a full EPAN is configured, validate all 16 chars.
                 * When using MAC-derived EPAN, validate only the BERG prefix. */
                const char *epan_check = (strlen(ZIGBEE_EXTENDED_PAN_ID) == 16)
                                         ? ZIGBEE_EXTENDED_PAN_ID
                                         : ZIGBEE_EXTENDED_PAN_ID_PREFIX;
                bool epan_ok = (strncasecmp(running_hex, epan_check,
                                            strlen(epan_check)) == 0);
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
            led_state_set(LED_ZIGBEE_UP);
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

        ESP_LOGI(TAG, "Device update: node=0x%04x status=0x%02x tc_action=0x%02x",
                 update->short_addr, update->status, update->tc_action);

        /* status=0x01 = UNSECURED_JOIN: new device joining for the first time.
         * With link_key_exchange_required=false, tc_action is always 0x00 (allow)
         * even when no link key is installed yet. The printer still can't decrypt
         * the transport key until we install its link key, so trigger
         * printer_join_request here so the server sends add_key before the
         * printer retries. Keep the DENY check as a belt-and-suspenders fallback. */
        if (update->status == 0x01 || update->tc_action == ESP_ZB_ZDO_TC_ACTION_DENY) {
            PrinterJoinEvent ev = { 0 };
            ev.node_id = update->short_addr;
            memcpy(ev.eui64_le, update->long_addr, 8);
            ev.policy_decision = DENY_JOIN;
            ESP_LOGI(TAG, "Queueing join_request: node=0x%04x (status=0x%02x tc_action=0x%02x)",
                     ev.node_id, update->status, update->tc_action);
            if (g_join_queue) xQueueSend(g_join_queue, &ev, 0);
        }
        break;
    }

    case ESP_ZB_NWK_SIGNAL_PERMIT_JOIN_STATUS:
        ESP_LOGI(TAG, "Permit join: %s", err == ESP_OK ? "open" : "closed");
        break;

    case ESP_ZB_NWK_SIGNAL_DEVICE_ASSOCIATED: {
        /* Fires at MAC/NWK level when any device (even with wrong key) tries to associate.
         * Logging this helps diagnose why printer may fail before ZDO DEVICE_ANNCE. */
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
        /* Log at INFO during debugging so we can see ALL stack activity */
        ESP_LOGI(TAG, "Unhandled signal: 0x%x err=%s", sig, esp_err_to_name(err));
        break;
    }
}

/* ----- init ----- */

void zigbee_init(void)
{
    uint32_t channel_mask = zigbee_channel_mask(ZIGBEE_PRIMARY_CHANNEL);

    s_zcl_events = xEventGroupCreate();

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
    zigbee_init();
    ESP_ERROR_CHECK(esp_zb_start(false));
    esp_zb_stack_main_loop();
    vTaskDelete(NULL);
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
