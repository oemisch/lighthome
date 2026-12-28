#pragma once

#include "esp_http_server.h"

// Dispatch is called only on the opt-in mTLS listener's HTTP server task.
esp_err_t lh_mobile_handle(httpd_req_t *request);
void lh_mobile_https_register_console(void);
