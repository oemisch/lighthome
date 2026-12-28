#pragma once
#include <stdbool.h>
typedef int esp_efuse_block_t;
#define EFUSE_BLK_KEY0 4
#define EFUSE_BLK_KEY_MAX 10
#define ESP_EFUSE_KEY_PURPOSE_HMAC_UP 8
int esp_efuse_get_key_purpose(esp_efuse_block_t b);
bool esp_efuse_get_key_dis_read(esp_efuse_block_t b);
bool esp_efuse_get_key_dis_write(esp_efuse_block_t b);
