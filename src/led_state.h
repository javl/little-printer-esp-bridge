#pragma once

typedef enum {
    LED_WIFI_CONNECTING = 0,   /* blink blue  — no WiFi or no WS connection */
    LED_ZIGBEE_UP,             /* solid orange — WS connected, no printer */
    LED_PRINTER_CONNECTED,     /* solid green  — WS connected + printer online */
    LED_ERROR,                 /* solid red */
} led_state_t;

/* Initialise RMT channel and start LED task. Call once from app_main. */
void led_state_init(void);

/* Change the current LED state. Safe to call from any task or ISR context. */
void led_state_set(led_state_t state);
