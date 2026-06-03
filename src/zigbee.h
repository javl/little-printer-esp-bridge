#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#define DENY_JOIN 0x02

typedef struct {
    uint16_t node_id;
    uint8_t  eui64_le[8];
    uint8_t  policy_decision;
} PrinterJoinEvent;

/* Populated by main.c; zigbee.c reads this to deliver join events. */
extern QueueHandle_t g_join_queue;

/*
 * Callback fired for printer heartbeat / did_print events.
 * eui64_le: 8-byte LE EUI64 of the printer.
 * event_code: EVENT_HEARTBEAT or EVENT_DID_PRINT.
 * payload: raw bytes starting from byte 0 of the ZCL payload (after ZCL header stripped).
 * payload_len: length of payload.
 */
typedef void (*printer_event_cb_t)(const uint8_t eui64_le[8], uint16_t event_code,
                                   const uint8_t *payload, size_t payload_len);

extern printer_event_cb_t g_printer_event_cb;

/* Start the Zigbee coordinator stack. Call before zigbee_task. */
void zigbee_init(void);

/* FreeRTOS task body — pass to xTaskCreate. */
void zigbee_task(void *arg);

/* Block until Zigbee coordinator is up (network formed or restored from NVS). */
void zigbee_wait_network_ready(void);

/* Install a per-device link key. eui64_le is 8 bytes, little-endian. */
void zigbee_install_link_key(const uint8_t eui64_le[8], const uint8_t key[16]);

/*
 * Send a print job (list of blocks) to a printer identified by its LE EUI64.
 * Blocks are 512-byte chunks of the pre-encoded print payload.
 * Returns true on success, false if any block fails after retries.
 */
bool zigbee_send_print_job(const uint8_t eui64_le[8],
                           const uint8_t **blocks, const size_t *block_sizes,
                           int n_blocks, bool wait_for_ack);

/* Register short address after a printer joins (called from join handler). */
void zigbee_register_short_addr(const uint8_t eui64_le[8], uint16_t short_addr);

/* Pre-install key for a known device before the Zigbee stack starts. */
void zigbee_preinstall_key(const uint8_t eui64_le[8], const uint8_t key[16]);

/* Return the extended PAN ID as a hex string (16 chars + null) if valid. */
bool zigbee_get_extended_pan_id(char out[17]);

