/*
 * LED status indicator.
 * - ESP32-C6-DevKitC-1: WS2812 RGB LED on GPIO8 via RMT TX peripheral.
 * - Seeed XIAO ESP32-C6: simple active-low LED on GPIO15 via GPIO.
 *
 * WS2812 encoder logic adapted from ESP-IDF examples/peripherals/rmt/led_strip
 * (Apache-2.0 licence, Espressif Systems).
 */

#include "led_state.h"
#include "config.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#ifdef BOARD_SEEED_XIAO
#include "driver/gpio.h"
#else
#include "driver/rmt_tx.h"
#include "driver/rmt_encoder.h"
#endif

static const char *TAG = "led";

static atomic_int s_state = LED_WIFI_CONNECTING;

/* ------------------------------------------------------------------ */
/* Seeed XIAO: simple active-low GPIO LED                              */
/* ------------------------------------------------------------------ */

#ifdef BOARD_SEEED_XIAO

static void led_on(void)  { gpio_set_level(LED_STATUS_GPIO, 0); }
static void led_off(void) { gpio_set_level(LED_STATUS_GPIO, 1); }

static void led_task(void *arg)
{
    bool blink_on = false;
    for (;;) {
        led_state_t st = (led_state_t)atomic_load(&s_state);
        switch (st) {
        case LED_WIFI_CONNECTING:
            blink_on = !blink_on;
            if (blink_on) led_on(); else led_off();
            vTaskDelay(pdMS_TO_TICKS(500));
            break;
        case LED_ZIGBEE_UP:
        case LED_PRINTER_CONNECTED:
            led_on();
            vTaskDelay(pdMS_TO_TICKS(500));
            break;
        case LED_ERROR:
            blink_on = !blink_on;
            if (blink_on) led_on(); else led_off();
            vTaskDelay(pdMS_TO_TICKS(250));
            break;
        default:
            led_off();
            vTaskDelay(pdMS_TO_TICKS(500));
            break;
        }
    }
}

void led_state_init(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask  = (1ULL << LED_STATUS_GPIO),
        .mode          = GPIO_MODE_OUTPUT,
        .pull_up_en    = GPIO_PULLUP_DISABLE,
        .pull_down_en  = GPIO_PULLDOWN_DISABLE,
        .intr_type     = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io_conf));
    led_off();
    xTaskCreate(led_task, "led", 2048, NULL, 2, NULL);
    ESP_LOGI(TAG, "LED task started (GPIO%d, simple)", LED_STATUS_GPIO);
}

/* ------------------------------------------------------------------ */
/* DevKitC-1: WS2812 RGB via RMT                                       */
/* ------------------------------------------------------------------ */

#else  /* !BOARD_SEEED_XIAO */

#define WS2812_RESOLUTION_HZ  10000000UL   /* 10 MHz -> 0.1 us/tick */

typedef struct {
    rmt_encoder_t  base;
    rmt_encoder_t *bytes_encoder;
    rmt_encoder_t *copy_encoder;
    int            state;
    rmt_symbol_word_t reset_code;
} ws2812_encoder_t;

RMT_ENCODER_FUNC_ATTR
static size_t ws2812_encode(rmt_encoder_t *encoder,
                             rmt_channel_handle_t channel,
                             const void *data, size_t data_size,
                             rmt_encode_state_t *ret_state)
{
    ws2812_encoder_t *enc = __containerof(encoder, ws2812_encoder_t, base);
    rmt_encode_state_t session = RMT_ENCODING_RESET;
    rmt_encode_state_t state   = RMT_ENCODING_RESET;
    size_t symbols = 0;

    switch (enc->state) {
    case 0:
        symbols += enc->bytes_encoder->encode(enc->bytes_encoder, channel,
                                               data, data_size, &session);
        if (session & RMT_ENCODING_COMPLETE) enc->state = 1;
        if (session & RMT_ENCODING_MEM_FULL) { state |= RMT_ENCODING_MEM_FULL; goto out; }
        /* fall through */
    case 1:
        symbols += enc->copy_encoder->encode(enc->copy_encoder, channel,
                                              &enc->reset_code,
                                              sizeof(enc->reset_code), &session);
        if (session & RMT_ENCODING_COMPLETE) {
            enc->state = RMT_ENCODING_RESET;
            state |= RMT_ENCODING_COMPLETE;
        }
        if (session & RMT_ENCODING_MEM_FULL) { state |= RMT_ENCODING_MEM_FULL; goto out; }
    }
out:
    *ret_state = state;
    return symbols;
}

RMT_ENCODER_FUNC_ATTR
static esp_err_t ws2812_encoder_reset(rmt_encoder_t *encoder)
{
    ws2812_encoder_t *enc = __containerof(encoder, ws2812_encoder_t, base);
    rmt_encoder_reset(enc->bytes_encoder);
    rmt_encoder_reset(enc->copy_encoder);
    enc->state = RMT_ENCODING_RESET;
    return ESP_OK;
}

static esp_err_t ws2812_encoder_del(rmt_encoder_t *encoder)
{
    ws2812_encoder_t *enc = __containerof(encoder, ws2812_encoder_t, base);
    rmt_del_encoder(enc->bytes_encoder);
    rmt_del_encoder(enc->copy_encoder);
    free(enc);
    return ESP_OK;
}

static esp_err_t ws2812_encoder_new(rmt_encoder_handle_t *ret)
{
    esp_err_t rc = ESP_OK;
    ws2812_encoder_t *enc = rmt_alloc_encoder_mem(sizeof(*enc));
    if (!enc) return ESP_ERR_NO_MEM;

    enc->base.encode = ws2812_encode;
    enc->base.del    = ws2812_encoder_del;
    enc->base.reset  = ws2812_encoder_reset;
    enc->state       = 0;

    /* WS2812 bit timings (0.1 us/tick at 10 MHz) */
    rmt_bytes_encoder_config_t bcfg = {
        .bit0 = { .level0=1, .duration0=3, .level1=0, .duration1=9 },  /* T0H=0.3us T0L=0.9us */
        .bit1 = { .level0=1, .duration0=9, .level1=0, .duration1=3 },  /* T1H=0.9us T1L=0.3us */
        .flags.msb_first = 1,
    };
    rc = rmt_new_bytes_encoder(&bcfg, &enc->bytes_encoder);
    if (rc != ESP_OK) { ESP_LOGE(TAG, "bytes encoder failed: %s", esp_err_to_name(rc)); goto err; }

    rmt_copy_encoder_config_t ccfg = {};
    rc = rmt_new_copy_encoder(&ccfg, &enc->copy_encoder);
    if (rc != ESP_OK) { ESP_LOGE(TAG, "copy encoder failed: %s", esp_err_to_name(rc)); goto err; }

    /* Reset pulse: 50 us low = 500 ticks; split across two halves */
    enc->reset_code = (rmt_symbol_word_t){
        .level0=0, .duration0=250,
        .level1=0, .duration1=250,
    };
    *ret = &enc->base;
    return ESP_OK;
err:
    if (enc->bytes_encoder) rmt_del_encoder(enc->bytes_encoder);
    if (enc->copy_encoder)  rmt_del_encoder(enc->copy_encoder);
    free(enc);
    return rc;
}

static rmt_channel_handle_t s_chan = NULL;
static rmt_encoder_handle_t s_enc = NULL;

static const rmt_transmit_config_t s_tx_cfg = { .loop_count = 0 };

static void send_grb(uint8_t r, uint8_t g, uint8_t b)
{
    /* Scale to configured brightness */
    r = (uint32_t)r * LED_BRIGHTNESS / 100;
    g = (uint32_t)g * LED_BRIGHTNESS / 100;
    b = (uint32_t)b * LED_BRIGHTNESS / 100;

    uint8_t grb[3] = { g, r, b };   /* WS2812 colour order: GRB */
    rmt_transmit(s_chan, s_enc, grb, sizeof(grb), &s_tx_cfg);
    rmt_tx_wait_all_done(s_chan, portMAX_DELAY);
}

static void led_task(void *arg)
{
    bool blink_on = false;
    for (;;) {
        led_state_t st = (led_state_t)atomic_load(&s_state);
        switch (st) {
        case LED_WIFI_CONNECTING:
            blink_on = !blink_on;
            if (blink_on) send_grb(0,   0,   255);   /* blue */
            else          send_grb(0,   0,   0);      /* off  */
            vTaskDelay(pdMS_TO_TICKS(500));
            break;

        case LED_ZIGBEE_UP:
            send_grb(255, 120, 0);                    /* orange */
            vTaskDelay(pdMS_TO_TICKS(500));
            break;

        case LED_PRINTER_CONNECTED:
            send_grb(0,   255, 0);                    /* green */
            vTaskDelay(pdMS_TO_TICKS(500));
            break;

        case LED_ERROR:
            send_grb(255, 0,   0);                    /* red */
            vTaskDelay(pdMS_TO_TICKS(500));
            break;
        }
    }
}

void led_state_init(void)
{
    rmt_tx_channel_config_t tx_cfg = {
        .clk_src           = RMT_CLK_SRC_DEFAULT,
        .gpio_num          = LED_STATUS_GPIO,
        .mem_block_symbols = 64,
        .resolution_hz     = WS2812_RESOLUTION_HZ,
        .trans_queue_depth = 4,
    };
    ESP_ERROR_CHECK(rmt_new_tx_channel(&tx_cfg, &s_chan));
    ESP_ERROR_CHECK(ws2812_encoder_new(&s_enc));
    ESP_ERROR_CHECK(rmt_enable(s_chan));

    /* Turn off LED on startup */
    send_grb(0, 0, 0);

    xTaskCreate(led_task, "led", 2048, NULL, 2, NULL);
    ESP_LOGI(TAG, "LED task started (GPIO%d)", LED_STATUS_GPIO);
}

#endif  /* BOARD_SEEED_XIAO */

/* ------------------------------------------------------------------ */
/* Public API (shared)                                                 */
/* ------------------------------------------------------------------ */

void led_state_set(led_state_t state)
{
    atomic_store(&s_state, (int)state);
}
