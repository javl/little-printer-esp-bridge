#include "config.h"
#include "zigbee.h"
#include "nvs_config.h"
#include "protocol.h"
#include "led_state.h"
#include "captive_portal.h"
#include "improv_serial.h"
#if !DISABLE_WIFI
#include "wifi.h"
#include "ws_client.h"
#endif
#include "esp_log.h"
#include "esp_system.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include <stdlib.h>
#include <stdbool.h>

static const char *TAG = "main";


#if !DISABLE_WIFI
/* ----- printer event callback (zigbee → ws_client) ----- */

#if !DISABLE_ZIGBEE
static void on_printer_event(const uint8_t eui64_le[8], uint16_t event_code,
                              const uint8_t *payload, size_t payload_len)
{
    ws_client_send_printer_event(eui64_le, event_code, payload, payload_len);
}
#endif /* !DISABLE_ZIGBEE */

#endif /* !DISABLE_WIFI */

#if !DISABLE_ZIGBEE && DISABLE_WIFI
/* Debug-only callback: log printer events to serial when WiFi is disabled */
static void on_printer_event_debug(const uint8_t eui64_le[8], uint16_t event_code,
                                   const uint8_t *payload, size_t payload_len)
{
    ESP_LOGI(TAG, "PRINTER EVENT 0x%04x eui64=%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x len=%zu",
             event_code,
             eui64_le[7], eui64_le[6], eui64_le[5], eui64_le[4],
             eui64_le[3], eui64_le[2], eui64_le[1], eui64_le[0],
             payload_len);
    ESP_LOG_BUFFER_HEX(TAG, payload, payload_len);
}
#endif /* !DISABLE_ZIGBEE && DISABLE_WIFI */

/* ----- setup button task ----- */

#if ENABLE_CAPTIVE_PORTAL
static void setup_button_task(void *arg)
{
    int held_ticks = 0;
    for (;;) {
        if (gpio_get_level(SETUP_BUTTON_GPIO) == 0) {
            held_ticks++;
            if (held_ticks >= 10) {
                ESP_LOGW(TAG, "BOOT button held — clearing WiFi config and rebooting");
                led_state_set(LED_ERROR);
                vTaskDelay(pdMS_TO_TICKS(2500));
                nvs_config_clear_wifi();
                esp_restart();
            }
        } else {
            held_ticks = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
#endif /* ENABLE_CAPTIVE_PORTAL */

#if !DISABLE_WIFI
/* ----- print task ----- */

static void print_task(void *arg)
{
    PrintJob job;
    while (1) {
        if (xQueueReceive(g_print_queue, &job, portMAX_DELAY) != pdTRUE) continue;

        /* Split payload into 512-byte blocks */
        int max_blocks = (int)((job.payload_len + MAX_BLOCK_SIZE - 1) / MAX_BLOCK_SIZE);
        if (max_blocks < 1) max_blocks = 1;
        const uint8_t **block_offsets = malloc(max_blocks * sizeof(uint8_t *));
        size_t         *block_sizes   = malloc(max_blocks * sizeof(size_t));
        if (!block_offsets || !block_sizes) {
            ESP_LOGE(TAG, "OOM for block arrays");
            free(block_offsets);
            free(block_sizes);
            free(job.payload);
            ws_client_send_print_ack(job.command_id, job.eui64_le, false);
            continue;
        }
        int n_blocks = split_into_blocks(job.payload, job.payload_len,
                                         block_offsets, block_sizes, max_blocks);

        ESP_LOGI(TAG, "Sending %d block(s) to printer (cmd=%s)", n_blocks, job.command_id);

#if !DISABLE_ZIGBEE
        /* The original Berg Cloud bridge always waits for CMD_RESPONSE per block. */
        bool wait_for_ack = true;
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
        free(block_offsets);
        free(block_sizes);
        free(job.payload);
    }
}
#endif /* !DISABLE_WIFI */

/* ----- app_main ----- */

void app_main(void)
{
    vTaskDelay(pdMS_TO_TICKS(2000)); // delay to allow the serial monitor to reconnect after reset before logs start
    ESP_LOGI(TAG, "Firmware version: %s", FIRMWARE_VERSION);
    led_state_init();
    nvs_config_init();

    /* Improv serial provisioning is always available (server "Configure Wi-Fi"
     * button over USB), independent of the captive portal. */
    improv_serial_start();

#if ENABLE_CAPTIVE_PORTAL
    gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << SETUP_BUTTON_GPIO),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&btn_cfg);

    xTaskCreate(setup_button_task, "setup_btn", 2048, NULL, 2, NULL);

    if (!nvs_config_has_wifi()) {
        captive_portal_run(); /* does not return */
    }
#else
    /* No captive portal: wait for Improv to set credentials, then it reboots. */
    if (!nvs_config_has_wifi()) {
        ESP_LOGI(TAG, "No Wi-Fi config — waiting for Improv serial provisioning");
        led_state_set(LED_ERROR);
        while (1) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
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
    zigbee_init();
#endif

#if !DISABLE_ZIGBEE
    /* Register printer event callback — outside DISABLE_WIFI guard so
     * heartbeats are logged even when WiFi/WebSocket are disabled. */
#if !DISABLE_WIFI
    g_printer_event_cb = on_printer_event;
#else
    g_printer_event_cb = on_printer_event_debug;
#endif
#endif

#if !DISABLE_ZIGBEE
    /* Start Zigbee task before WiFi so network formation completes first.
     * Formation does a channel scan; WiFi radio contention prevents it. */
    xTaskCreate(zigbee_task, "zigbee", 8192, NULL, 5, NULL);
#endif

#if !DISABLE_WIFI
    /* Wait for Zigbee coordinator to be ready before bringing up WiFi. */
#if !DISABLE_ZIGBEE
    zigbee_wait_network_ready();
#endif
    wifi_init_sta();
    wifi_wait_connected();
    /* WebSocket task */
    xTaskCreate(ws_client_task, "ws_client", 8192, NULL, 4, NULL);
    /* Print delivery task */
    xTaskCreate(print_task,     "print",     4096, NULL, 3, NULL);
#endif
}
