#include "config.h"
#include "zigbee.h"
#include "nvs_config.h"
#include "protocol.h"
#include "led_state.h"
#if !DISABLE_WIFI
#include "wifi.h"
#include "ws_client.h"
#endif
#include "esp_coexist.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include <stdlib.h>
#include <stdbool.h>

#if !DISABLE_WIFI
static const char *TAG = "main";
#endif


#if !DISABLE_WIFI
/* ----- printer event callback (zigbee → ws_client) ----- */

#if !DISABLE_ZIGBEE
static void on_printer_event(const uint8_t eui64_le[8], uint16_t event_code,
                              const uint8_t *payload, size_t payload_len)
{
    ws_client_send_printer_event(eui64_le, event_code, payload, payload_len);
}
#endif /* !DISABLE_ZIGBEE */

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

#if !DISABLE_ZIGBEE
        /* LP command byte at payload[2]: 0x01=personality/face (no ZCL ACK), 0x11=regular print */
        uint8_t lp_cmd = (job.payload_len > 2) ? job.payload[2] : 0x11;
        bool wait_for_ack = (lp_cmd != 0x01);
        bool ok = zigbee_send_print_job(job.eui64_le, block_offsets, block_sizes, n_blocks, wait_for_ack);
#else
        bool ok = true; /* Zigbee disabled: fake success */
        ESP_LOGW(TAG, "Zigbee disabled — print job not delivered (cmd=%s)", job.command_id);
#endif

        if (ok) {
            ESP_LOGI(TAG, "Print job done (cmd=%s)", job.command_id);
        } else {
            ESP_LOGE(TAG, "Print job failed (cmd=%s)", job.command_id);
        }

        ws_client_send_print_ack(job.command_id, job.eui64_le, ok);
        free(job.payload);
    }
}
#endif /* !DISABLE_WIFI */

/* ----- app_main ----- */

void app_main(void)
{
    vTaskDelay(pdMS_TO_TICKS(2000)); // small delay to allow the serial monitor to connect before logs start
    led_state_init();
    nvs_config_init();

#if !DISABLE_WIFI && !DISABLE_ZIGBEE
    esp_coex_wifi_i154_enable();
#endif

#if !DISABLE_ZIGBEE
    g_join_queue  = xQueueCreate(8, sizeof(PrinterJoinEvent));
#endif
#if !DISABLE_WIFI
    g_print_queue = xQueueCreate(4, sizeof(PrintJob));
#endif

#if !DISABLE_ZIGBEE
    /* Preload known device key before Zigbee stack starts */
    uint8_t eui64[8], key[16];
    if (nvs_config_load_device(eui64, key)) {
        zigbee_preinstall_key(eui64, key);
    }
#endif

#if !DISABLE_WIFI
    /* Register printer event callback */
#if !DISABLE_ZIGBEE
    g_printer_event_cb = on_printer_event;
#endif

    wifi_init_sta();
    wifi_wait_connected();
#endif

#if !DISABLE_ZIGBEE
    /* Zigbee task: highest priority — stack needs timely iteration */
    xTaskCreate(zigbee_task,    "zigbee",    8192, NULL, 5, NULL);
#endif
#if !DISABLE_WIFI
    /* WebSocket task */
    xTaskCreate(ws_client_task, "ws_client", 8192, NULL, 4, NULL);
    /* Print delivery task */
    xTaskCreate(print_task,     "print",     4096, NULL, 3, NULL);
#endif
}
