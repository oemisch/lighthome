#pragma once
#include "esp_err.h"
#include <stddef.h>
#include <stdint.h>
typedef int hmac_key_id_t;
esp_err_t esp_hmac_calculate(hmac_key_id_t id,const void *msg,size_t size,uint8_t *out);
