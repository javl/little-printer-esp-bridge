#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

/*
 * Print job delivered from the server — handed off to the print task via g_print_queue.
 * Payload is allocated with malloc(); print task must free it after use.
 * print_task sends print_ack when done by calling ws_client_send_print_ack().
 */
typedef struct {
    uint8_t  eui64_le[8];
    char     command_id[64];
    uint8_t *payload;
    size_t   payload_len;
} PrintJob;

extern QueueHandle_t g_print_queue;

/* FreeRTOS task body — pass to xTaskCreate. Handles WebSocket connect + LP protocol. */
void ws_client_task(void *arg);

/*
 * Send a printer event (heartbeat / did_print) to the server.
 * Called from g_printer_event_cb (zigbee.c callback, any task context).
 */
void ws_client_send_printer_event(const uint8_t eui64_le[8], uint16_t event_code,
                                  const uint8_t *payload, size_t payload_len);

/* Send print_ack after print_task completes a job.
 * eui64_le is only used in LP_LEGACY_MODE (DeviceCommandResponse needs device_address). */
void ws_client_send_print_ack(const char *command_id, const uint8_t eui64_le[8], bool success);
