#pragma once
#include <stdint.h>
#include <stdbool.h>

void nvs_config_init(void);

/* Returns true if a paired device was found and eui64/key are populated. */
bool nvs_config_load_device(uint8_t eui64_out[8], uint8_t key_out[16]);

void nvs_config_save_device(const uint8_t eui64[8], const uint8_t key[16]);

/* Read current print_id, increment, persist, return the value to use. */
uint32_t nvs_config_next_print_id(void);

/* Returns true if wifi_ssid exists in NVS (provisioning was done). */
bool nvs_config_has_wifi(void);

/* Load WiFi + server config from NVS. Returns false if ssid is missing.
 * Buffers must be at least 33 / 65 / 129 / 65 bytes.
 * legacy_mode_out may be NULL. */
bool nvs_config_load_wifi(char ssid[33], char pass[65],
                          char server_url[129], char subprotocol[65],
                          uint8_t *legacy_mode_out);

/* Save WiFi + server config to NVS. */
void nvs_config_save_wifi(const char *ssid, const char *pass,
                          const char *server_url, const char *subprotocol,
                          uint8_t legacy_mode);

/* Erase only the WiFi/server keys, leaving device pairing keys intact. */
void nvs_config_clear_wifi(void);
