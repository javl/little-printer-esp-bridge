#pragma once
#include <stdint.h>
#include <stdbool.h>

void nvs_config_init(void);

/* Returns true if a paired device was found and eui64/key are populated. */
bool nvs_config_load_device(uint8_t eui64_out[8], uint8_t key_out[16]);

void nvs_config_save_device(const uint8_t eui64[8], const uint8_t key[16]);

/* Read current print_id, increment, persist, return the value to use. */
uint32_t nvs_config_next_print_id(void);
