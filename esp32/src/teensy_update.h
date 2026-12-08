// Teensy firmware update from the browser (teensy_update.cpp).
#pragma once

#include "esp_http_server.h"

#ifdef __cplusplus
namespace bridge {
class Master;
}
// From the bridge task, once per loop: starts an uploaded update on the
// master (which only that task may touch).
void teensy_update_poll(bridge::Master& master);
extern "C" {
#endif

// GET /update (the page), POST /update (the image), GET /update/status.
void teensy_update_register_http(httpd_handle_t server);

#ifdef __cplusplus
}
#endif
