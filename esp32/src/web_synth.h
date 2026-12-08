// The synth test page on the ESP32's web server: the macOS synth window
// (teensy/host/synth_window.mm) in a browser, playing the Teensy over the
// bridge. GET /synth serves the page (web/synth.html, embedded in the
// firmware); /synth/ws is its WebSocket, one command per text frame
// (web_synth_cmd.h).
#pragma once

#include <atomic>

#include "esp_http_server.h"

namespace bridge {
class Master;
}

namespace web_synth {

// master: set once the bridge task is up (null until then, or for good in
// link-test builds).
void registerHttp(httpd_handle_t server, std::atomic<bridge::Master*>* master);

}  // namespace web_synth
