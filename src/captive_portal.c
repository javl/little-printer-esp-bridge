#include "captive_portal.h"
#include "nvs_config.h"
#include "led_state.h"
#include "config.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_system.h"
#include "esp_ota_ops.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

static const char *TAG = "captive_portal";

#define PORTAL_FORM_DONE_BIT BIT0
static EventGroupHandle_t s_portal_events;

/* ----- DNS hijack task ----- */

/* Minimal DNS header and answer structs for A-record replies. */
typedef struct __attribute__((__packed__)) {
    uint16_t id;
    uint16_t flags;
    uint16_t qd_count;
    uint16_t an_count;
    uint16_t ns_count;
    uint16_t ar_count;
} dns_header_t;

typedef struct __attribute__((__packed__)) {
    uint16_t ptr_offset;  /* name compression pointer */
    uint16_t type;
    uint16_t class;
    uint32_t ttl;
    uint16_t addr_len;
    uint32_t ip_addr;
} dns_answer_t;

static void dns_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGE(TAG, "DNS socket create failed");
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in bind_addr = {
        .sin_family      = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port        = htons(53),
    };
    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        ESP_LOGE(TAG, "DNS bind failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    static uint8_t buf[256];
    struct sockaddr_in src;
    socklen_t src_len = sizeof(src);

    while (1) {
        int len = recvfrom(sock, buf, sizeof(buf), 0,
                           (struct sockaddr *)&src, &src_len);
        if (len < (int)sizeof(dns_header_t)) continue;

        dns_header_t *hdr = (dns_header_t *)buf;
        /* Only handle standard queries (QR=0, OPCODE=0) */
        if (ntohs(hdr->flags) & 0x8000) continue;

        /* Build reply in-place: flip QR bit, set answer count to 1. */
        hdr->flags    = htons(0x8180);  /* QR=1 AA=1 RD=1 RA=1 */
        hdr->an_count = htons(1);

        /* Append answer after the original question section. */
        dns_answer_t ans = {
            .ptr_offset = htons(0xC000 | sizeof(dns_header_t)),
            .type       = htons(1),    /* A */
            .class      = htons(1),    /* IN */
            .ttl        = htonl(60),
            .addr_len   = htons(4),
            .ip_addr    = inet_addr("192.168.4.1"),
        };
        if (len + (int)sizeof(ans) <= (int)sizeof(buf)) {
            memcpy(buf + len, &ans, sizeof(ans));
            sendto(sock, buf, len + sizeof(ans), 0,
                   (struct sockaddr *)&src, src_len);
        }
    }
}

/* ----- URL decode ----- */

static void url_decode(char *dst, const char *src, size_t dst_max)
{
    size_t di = 0;
    for (size_t si = 0; src[si] && di < dst_max - 1; ) {
        if (src[si] == '%' && src[si+1] && src[si+2]) {
            char hex[3] = { src[si+1], src[si+2], '\0' };
            dst[di++] = (char)strtol(hex, NULL, 16);
            si += 3;
        } else if (src[si] == '+') {
            dst[di++] = ' ';
            si++;
        } else {
            dst[di++] = src[si++];
        }
    }
    dst[di] = '\0';
}

/* ----- Form field extractor ----- */

/* Extract a URL-encoded field from a POST body like "ssid=Foo&pass=Bar". */
static bool get_form_field(const char *body, const char *key,
                           char *out, size_t out_max)
{
    /* Build "key=" search string. */
    char needle[32];
    snprintf(needle, sizeof(needle), "%s=", key);

    const char *p = strstr(body, needle);
    if (!p) return false;
    p += strlen(needle);

    /* Copy until '&' or end of string. */
    char raw[256] = {0};
    size_t i = 0;
    while (*p && *p != '&' && i < sizeof(raw) - 1)
        raw[i++] = *p++;
    raw[i] = '\0';

    url_decode(out, raw, out_max);
    return true;
}

/* ----- HTML ----- */

/* Embedded at compile time from src/assets/ via EMBED_TXTFILES. */
extern const char _binary_form_html_start[];
extern const char _binary_success_html_start[];
extern const char _binary_update_html_start[];

/* ----- HTTP handlers ----- */

static esp_err_t portal_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, _binary_form_html_start, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t portal_post_handler(httpd_req_t *req)
{
    char body[512] = {0};
    int received = httpd_req_recv(req, body,
                                  req->content_len < sizeof(body) - 1
                                  ? req->content_len : sizeof(body) - 1);
    if (received <= 0) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    body[received] = '\0';

    char ssid[33]       = {0};
    char pass[65]       = {0};
    char url[129]       = LP_SERVER_URL;
    char subproto[65]   = LP_SUBPROTOCOL;

    if (!get_form_field(body, "ssid", ssid, sizeof(ssid)) || ssid[0] == '\0') {
        httpd_resp_set_type(req, "text/html");
        return httpd_resp_sendstr(req,
            "<html><body><p>SSID is required. "
            "<a href='/'>Go back</a></p></body></html>");
    }
    get_form_field(body, "pass", pass, sizeof(pass));

    char url_from_form[129] = {0};
    if (get_form_field(body, "url", url_from_form, sizeof(url_from_form))
            && url_from_form[0] != '\0')
        memcpy(url, url_from_form, sizeof(url));

    char sub_from_form[65] = {0};
    if (get_form_field(body, "sub", sub_from_form, sizeof(sub_from_form))
            && sub_from_form[0] != '\0')
        memcpy(subproto, sub_from_form, sizeof(subproto));

    /* Unchecked checkboxes are not sent in POST body; presence of "legacy=on" means checked. */
    uint8_t legacy_mode = (strstr(body, "legacy=on") != NULL) ? 1 : 0;

    nvs_config_save_wifi(ssid, pass, url, subproto, legacy_mode);

    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req, _binary_success_html_start);

    /* Signal the main loop to restart after the response flushes. */
    xEventGroupSetBits(s_portal_events, PORTAL_FORM_DONE_BIT);
    return ESP_OK;
}

/* ----- OTA handlers ----- */

static esp_err_t ota_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, _binary_update_html_start, HTTPD_RESP_USE_STRLEN);
}

#define OTA_BUF_SIZE 4096

static esp_err_t ota_post_handler(httpd_req_t *req)
{
    const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
    if (!update_partition) {
        ESP_LOGE(TAG, "No OTA partition found");
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "No OTA partition");
    }

    esp_ota_handle_t update_handle = 0;
    esp_err_t err = esp_ota_begin(update_partition, OTA_SIZE_UNKNOWN, &update_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "OTA begin failed");
    }

    char *buf = malloc(OTA_BUF_SIZE);
    if (!buf) {
        esp_ota_abort(update_handle);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "Out of memory");
    }

    int remaining = req->content_len;
    ESP_LOGI(TAG, "OTA: receiving %d bytes", remaining);

    while (remaining > 0) {
        int recv_len = httpd_req_recv(req, buf,
                                      remaining < OTA_BUF_SIZE ? remaining : OTA_BUF_SIZE);
        if (recv_len <= 0) {
            free(buf);
            esp_ota_abort(update_handle);
            ESP_LOGE(TAG, "OTA receive failed");
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                       "Receive failed");
        }
        err = esp_ota_write(update_handle, buf, recv_len);
        if (err != ESP_OK) {
            free(buf);
            esp_ota_abort(update_handle);
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                       "OTA write failed");
        }
        remaining -= recv_len;
    }
    free(buf);

    err = esp_ota_end(update_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "OTA validation failed");
    }

    err = esp_ota_set_boot_partition(update_partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "Set boot partition failed");
    }

    ESP_LOGI(TAG, "OTA complete, rebooting");
    httpd_resp_sendstr(req, "OK");
    xEventGroupSetBits(s_portal_events, PORTAL_FORM_DONE_BIT);
    return ESP_OK;
}

/* Redirect all unknown URIs to the setup page — catches captive portal probes. */
static esp_err_t portal_404_handler(httpd_req_t *req, httpd_err_code_t err)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, "Redirect", HTTPD_RESP_USE_STRLEN);
}

/* ----- HTTP server ----- */

static void portal_start_httpd(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.lru_purge_enable  = true;
    cfg.stack_size        = 8192;
    cfg.recv_wait_timeout = 30;

    httpd_handle_t server = NULL;
    if (httpd_start(&server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server");
        return;
    }

    static const httpd_uri_t get_root = {
        .uri     = "/",
        .method  = HTTP_GET,
        .handler = portal_get_handler,
    };
    static const httpd_uri_t post_save = {
        .uri     = "/save",
        .method  = HTTP_POST,
        .handler = portal_post_handler,
    };
    static const httpd_uri_t get_update = {
        .uri     = "/update",
        .method  = HTTP_GET,
        .handler = ota_get_handler,
    };
    static const httpd_uri_t post_update = {
        .uri     = "/update",
        .method  = HTTP_POST,
        .handler = ota_post_handler,
    };
    httpd_register_uri_handler(server, &get_root);
    httpd_register_uri_handler(server, &post_save);
    httpd_register_uri_handler(server, &get_update);
    httpd_register_uri_handler(server, &post_update);
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, portal_404_handler);
}

/* ----- SoftAP init ----- */

static void portal_wifi_init_ap(void)
{
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);

    wifi_config_t ap_cfg = {
        .ap = {
            .ssid           = "LittlePrinter-Setup",
            .ssid_len       = sizeof("LittlePrinter-Setup") - 1,
            .channel        = 1,
            .authmode       = WIFI_AUTH_OPEN,
            .max_connection = 4,
        },
    };
    esp_wifi_set_mode(WIFI_MODE_AP);
    esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    esp_wifi_start();
    ESP_LOGI(TAG, "SoftAP started: SSID=LittlePrinter-Setup  IP=192.168.4.1");
}

/* ----- Public entry point ----- */

void captive_portal_run(void)
{
    ESP_LOGI(TAG, "Entering setup mode");
    s_portal_events = xEventGroupCreate();

    led_state_set(LED_ERROR);  /* solid red: awaiting provisioning */

    portal_wifi_init_ap();
    xTaskCreate(dns_task, "dns_portal", 4096, NULL, 5, NULL);
    portal_start_httpd();

    ESP_LOGI(TAG, "Connect to WiFi 'LittlePrinter-Setup' and open http://192.168.4.1/");

    xEventGroupWaitBits(s_portal_events, PORTAL_FORM_DONE_BIT,
                        pdFALSE, pdFALSE, portMAX_DELAY);

    vTaskDelay(pdMS_TO_TICKS(1000));  /* let HTTP response flush */
    esp_restart();
}
