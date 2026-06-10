#pragma once
#include <stdbool.h>

/* Bring up the STA stack once (idempotent). */
void wifi_sta_init_once(void);

/* Start connecting using credentials from NVS (non-blocking). */
void wifi_init_sta(void);

/* Block until connected; on permanent failure reboot (and, when the captive
 * portal is enabled, clear credentials to re-enter setup). */
void wifi_wait_connected(void);

/* Try the given credentials and block until connected or failed.
 * Returns true on success. Does not persist anything. */
bool wifi_connect_blocking(const char *ssid, const char *pass);
