// Transport test double only. The real ESP-IDF build uses the installed SDK headers.
#pragma once
#include <stdint.h>
#include <stddef.h>

#define ESP_OK 0
#define ESP_ZB_ZCL_ADDR_TYPE_SHORT 0
#define ESP_ZB_ZCL_STATUS_SUCCESS 0
#define ESP_ZB_ZCL_ATTR_TYPE_BOOL 0x10
#define ESP_ZB_ZCL_ATTR_TYPE_U8 0x20
#define ESP_ZB_ZCL_ATTR_TYPE_U16 0x21
#define ESP_ZB_ZCL_ATTR_TYPE_16BITMAP 0x19
#define ESP_ZB_ZCL_ATTR_TYPE_8BIT_ENUM 0x30
#define ESP_ZB_ZCL_CLUSTER_ID_ON_OFF 6
#define ESP_ZB_ZCL_CLUSTER_ID_LEVEL_CONTROL 8
#define ESP_ZB_ZCL_CLUSTER_ID_COLOR_CONTROL 0x300
#define ESP_ZB_ZCL_ATTR_ON_OFF_ON_OFF_ID 0
#define ESP_ZB_ZCL_ATTR_LEVEL_CONTROL_CURRENT_LEVEL_ID 0
#define ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_TEMPERATURE_ID 7
#define ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_MODE_ID 8
#define ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_CAPABILITIES_ID 0x400a
#define ESP_ZB_ZCL_ATTR_COLOR_CONTROL_CURRENT_X_ID 3
#define ESP_ZB_ZCL_ATTR_COLOR_CONTROL_CURRENT_Y_ID 4
#define ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_TEMP_PHYSICAL_MIN_MIREDS_ID 0x400b
#define ESP_ZB_ZCL_ATTR_COLOR_CONTROL_COLOR_TEMP_PHYSICAL_MAX_MIREDS_ID 0x400c
#define ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT 2
#define ESP_ZB_ZCL_CMD_ON_OFF_ON_ID 1
#define ESP_ZB_ZCL_CMD_ON_OFF_OFF_ID 0

typedef uint8_t esp_zb_ieee_addr_t[8];
typedef uint8_t esp_zb_zcl_attr_type_t;
typedef struct { union {uint16_t addr_short;} dst_addr_u; uint8_t dst_endpoint, src_endpoint; } esp_zb_zcl_basic_cmd_t;
typedef struct { esp_zb_zcl_basic_cmd_t zcl_basic_cmd; uint8_t address_mode, on_off_cmd_id; } esp_zb_zcl_on_off_cmd_t;
typedef struct { esp_zb_zcl_basic_cmd_t zcl_basic_cmd; uint8_t address_mode, level; uint16_t transition_time; } esp_zb_zcl_move_to_level_cmd_t;
typedef struct { esp_zb_zcl_basic_cmd_t zcl_basic_cmd; uint8_t address_mode; uint16_t color_temperature, transition_time; } esp_zb_zcl_color_move_to_color_temperature_cmd_t;
typedef struct { esp_zb_zcl_basic_cmd_t zcl_basic_cmd; uint8_t address_mode; uint16_t color_x, color_y, transition_time; } esp_zb_zcl_color_move_to_color_cmd_t;
typedef struct { esp_zb_zcl_basic_cmd_t zcl_basic_cmd; uint8_t address_mode; uint16_t clusterID; uint8_t attr_number; uint16_t *attr_field; } esp_zb_zcl_read_attr_cmd_t;

typedef struct esp_zb_zcl_read_attr_resp_variable_s {
    uint8_t status;
    struct { uint16_t id; struct { uint8_t type; uint16_t size; void *value; } data; } attribute;
    struct esp_zb_zcl_read_attr_resp_variable_s *next;
} esp_zb_zcl_read_attr_resp_variable_t;

typedef struct {
    struct {
        uint8_t status;
        struct { uint8_t tsn; } header;
        struct { uint8_t addr_type; union { uint16_t short_addr; } u; } src_address;
        uint8_t src_endpoint, dst_endpoint;
        uint16_t cluster;
    } info;
    esp_zb_zcl_read_attr_resp_variable_t *variables;
} esp_zb_zcl_cmd_read_attr_resp_message_t;

uint16_t esp_zb_address_short_by_ieee(esp_zb_ieee_addr_t address);
int esp_zb_ieee_address_by_short(uint16_t short_addr, uint8_t *ieee_addr);
uint8_t esp_zb_zcl_on_off_cmd_req(esp_zb_zcl_on_off_cmd_t *req);
uint8_t esp_zb_zcl_level_move_to_level_cmd_req(esp_zb_zcl_move_to_level_cmd_t *req);
uint8_t esp_zb_zcl_level_move_to_level_with_onoff_cmd_req(esp_zb_zcl_move_to_level_cmd_t *req);
uint8_t esp_zb_zcl_color_move_to_color_temperature_cmd_req(esp_zb_zcl_color_move_to_color_temperature_cmd_t *req);
uint8_t esp_zb_zcl_color_move_to_color_cmd_req(esp_zb_zcl_color_move_to_color_cmd_t *req);
uint8_t esp_zb_zcl_read_attr_cmd_req(esp_zb_zcl_read_attr_cmd_t *req);
void esp_zb_scheduler_alarm(void (*callback)(uint8_t), uint8_t param, uint32_t time);
