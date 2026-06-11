#include "wifi.h"
#include "config.h"
#include "led_state.h"
#include "nvs_config.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_coex_i154.h"
#include "esp_coexist.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include <string.h>

static const char *TAG = "wifi";
static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1
#define MAX_RETRY          10

static int  s_retry  = 0;
static bool s_inited = false;

static void event_handler(void *arg, esp_event_base_t event_base,
                           int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_retry < MAX_RETRY) {
            esp_wifi_connect();
            s_retry++;
            ESP_LOGI(TAG, "Retrying WiFi (%d/%d)...", s_retry, MAX_RETRY);
        } else {
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
            ESP_LOGE(TAG, "WiFi connection failed");
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&e->ip_info.ip));
        s_retry = 0;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

/* One-time STA stack bring-up. Safe to call more than once. */
void wifi_sta_init_once(void)
{
    if (s_inited) return;

    s_wifi_event_group = xEventGroupCreate();
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(sta_netif, LP_HOSTNAME);

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);
    esp_coex_wifi_i154_enable();

    esp_event_handler_instance_t inst_any_id, inst_got_ip;
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                        &event_handler, NULL, &inst_any_id);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                        &event_handler, NULL, &inst_got_ip);

    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_start();
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    s_inited = true;
}

/* Apply credentials and kick off a (non-blocking) connect attempt. */
static void wifi_apply_and_connect(const char *ssid, const char *pass)
{
    wifi_config_t wifi_cfg = {
        .sta = {
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    strlcpy((char *)wifi_cfg.sta.ssid,     ssid, sizeof(wifi_cfg.sta.ssid));
    strlcpy((char *)wifi_cfg.sta.password, pass, sizeof(wifi_cfg.sta.password));

    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    s_retry = 0;
    esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg);
    esp_wifi_connect();
    ESP_LOGI(TAG, "Connecting to %s...", ssid);
}

void wifi_init_sta(void)
{
    wifi_sta_init_once();

    char ssid[33]     = WIFI_SSID;
    char pass[65]     = WIFI_PASS;
    char url_tmp[129], sub_tmp[65];
    nvs_config_load_wifi(ssid, pass, url_tmp, sub_tmp, NULL);

    wifi_apply_and_connect(ssid, pass);
}

bool wifi_connect_blocking(const char *ssid, const char *pass)
{
    wifi_sta_init_once();
    wifi_apply_and_connect(ssid, pass);

    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                                           WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                           pdFALSE, pdFALSE, portMAX_DELAY);
    if (bits & WIFI_CONNECTED_BIT) return true;

    /* Stop retrying so the radio goes idle until the next attempt. */
    esp_wifi_disconnect();
    return false;
}

void wifi_wait_connected(void)
{
    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                                           WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                           pdFALSE, pdFALSE, portMAX_DELAY);
    if (bits & WIFI_FAIL_BIT) {
#if ENABLE_CAPTIVE_PORTAL
        ESP_LOGE(TAG, "WiFi failed — clearing credentials and restarting into setup");
        nvs_config_clear_wifi();
#else
        /* No captive portal: keep credentials and reboot to retry. A genuinely
         * wrong password can be re-set over USB via Improv (always listening). */
        ESP_LOGE(TAG, "WiFi failed — rebooting to retry (credentials kept)");
#endif
        led_state_set(LED_ERROR);
        vTaskDelay(pdMS_TO_TICKS(2000));
        esp_restart();
    }
}
