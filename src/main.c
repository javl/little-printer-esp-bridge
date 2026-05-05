#include "wifi.h"
#include "zigbee.h"
#include "ws_client.h"
#include "nvs_config.h"
#include "protocol.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include <stdlib.h>
#include <stdbool.h>

static const char *TAG = "main";

/* Shared queues — defined here, declared extern in zigbee.h / ws_client.h */
QueueHandle_t g_join_queue  = NULL;
QueueHandle_t g_print_queue = NULL;

/* ----- printer event callback (zigbee → ws_client) ----- */

static void on_printer_event(const uint8_t eui64_le[8], uint16_t event_code,
                              const uint8_t *payload, size_t payload_len)
{
    ws_client_send_printer_event(eui64_le, event_code, payload, payload_len);
}

/* ----- print task ----- */

static void print_task(void *arg)
{
    PrintJob job;
    while (1) {
        if (xQueueReceive(g_print_queue, &job, portMAX_DELAY) != pdTRUE) continue;

        /* Split payload into 512-byte blocks */
        const uint8_t *block_offsets[64];
        size_t         block_sizes[64];
        int n_blocks = split_into_blocks(job.payload, job.payload_len,
                                         block_offsets, block_sizes, 64);

        ESP_LOGI(TAG, "Sending %d block(s) to printer (cmd=%s)", n_blocks, job.command_id);

        bool ok = zigbee_send_print_job(job.eui64_le, block_offsets, block_sizes, n_blocks);

        if (ok) {
            ESP_LOGI(TAG, "Print job done (cmd=%s)", job.command_id);
        } else {
            ESP_LOGE(TAG, "Print job failed (cmd=%s)", job.command_id);
        }

        ws_client_send_print_ack(job.command_id, ok);
        free(job.payload);
    }
}

/* ----- app_main ----- */

void app_main(void)
{
    nvs_config_init();

    g_join_queue  = xQueueCreate(8, sizeof(PrinterJoinEvent));
    g_print_queue = xQueueCreate(4, sizeof(PrintJob));

    /* Preload known device key before Zigbee stack starts */
    uint8_t eui64[8], key[16];
    if (nvs_config_load_device(eui64, key)) {
        zigbee_preinstall_key(eui64, key);
    }

    /* Register printer event callback */
    g_printer_event_cb = on_printer_event;

    wifi_init_sta();
    wifi_wait_connected();

    /* Zigbee task: highest priority — stack needs timely iteration */
    xTaskCreate(zigbee_task,    "zigbee",    8192, NULL, 5, NULL);
    /* WebSocket task */
    xTaskCreate(ws_client_task, "ws_client", 8192, NULL, 4, NULL);
    /* Print delivery task */
    xTaskCreate(print_task,     "print",     4096, NULL, 3, NULL);
}
