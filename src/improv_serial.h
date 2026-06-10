#pragma once

/* Improv Wi-Fi Serial provisioning (https://www.improv-wifi.com/serial/).
 *
 * Listens on the USB Serial/JTAG port for Improv RPC packets sent by a browser
 * (improv-wifi-serial-sdk, the "Configure Wi-Fi" button on the server's flash
 * page). On receiving Wi-Fi credentials it stores them in NVS and reboots so
 * the normal STA path picks them up. Runs alongside the captive portal; either
 * provisioning method works.
 *
 * Server URL / subprotocol are not set via Improv — the compile-time defaults
 * in config.h are used. Use the captive portal for advanced settings. */
void improv_serial_start(void);
