#include "nvs_config.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include <string.h>

static const char *TAG = "nvs_config";
static const char *NS  = "lp_bridge";
static const char *ZB_STORAGE_PARTITION = "zb_storage";

static void init_nvs_partition(const char *partition_name)
{
    esp_err_t err;

    if (partition_name) {
        err = nvs_flash_init_partition(partition_name);
    } else {
        err = nvs_flash_init();
    }

    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        if (partition_name) {
            ESP_ERROR_CHECK(nvs_flash_erase_partition(partition_name));
            err = nvs_flash_init_partition(partition_name);
        } else {
            ESP_ERROR_CHECK(nvs_flash_erase());
            err = nvs_flash_init();
        }
    }

    ESP_ERROR_CHECK(err);
}

void nvs_config_init(void)
{
    init_nvs_partition(NULL);
    init_nvs_partition(ZB_STORAGE_PARTITION);
}

bool nvs_config_load_device(uint8_t eui64_out[8], uint8_t key_out[16])
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;

    size_t eui64_len = 8, key_len = 16;
    bool ok = (nvs_get_blob(h, "device_eui64", eui64_out, &eui64_len) == ESP_OK &&
               nvs_get_blob(h, "device_key",   key_out,   &key_len)   == ESP_OK);
    nvs_close(h);
    if (ok) {
        ESP_LOGI(TAG, "Loaded paired device from NVS");
        ESP_LOGI(TAG, "NVS device eui64=%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x",
                 eui64_out[7], eui64_out[6], eui64_out[5], eui64_out[4],
                 eui64_out[3], eui64_out[2], eui64_out[1], eui64_out[0]);
        ESP_LOGI(TAG, "NVS key first4=%02x%02x%02x%02x last4=%02x%02x%02x%02x",
                 key_out[0], key_out[1], key_out[2], key_out[3],
                 key_out[12], key_out[13], key_out[14], key_out[15]);
    }
    return ok;
}

void nvs_config_save_device(const uint8_t eui64[8], const uint8_t key[16])
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "device_eui64", eui64, 8);
    nvs_set_blob(h, "device_key",   key,   16);
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "Saved paired device to NVS");
}

uint32_t nvs_config_next_print_id(void)
{
    nvs_handle_t h;
    uint32_t id = 1;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return id;
    nvs_get_u32(h, "print_id", &id);
    uint32_t next = id + 1;
    nvs_set_u32(h, "print_id", next);
    nvs_commit(h);
    nvs_close(h);
    return id;
}
