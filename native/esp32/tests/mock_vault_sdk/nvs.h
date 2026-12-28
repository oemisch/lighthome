#pragma once
#include "esp_err.h"
#include <stddef.h>
#define ESP_ERR_NVS_NOT_FOUND 1
#define NVS_READONLY 0
#define NVS_READWRITE 1
typedef int nvs_handle_t;
esp_err_t nvs_open_from_partition(const char *p,const char *n,int mode,nvs_handle_t *h);
esp_err_t nvs_get_blob(nvs_handle_t h,const char *k,void *out,size_t *size);
esp_err_t nvs_set_blob(nvs_handle_t h,const char *k,const void *in,size_t size);
esp_err_t nvs_erase_key(nvs_handle_t h,const char *k);
esp_err_t nvs_commit(nvs_handle_t h);
void nvs_close(nvs_handle_t h);
