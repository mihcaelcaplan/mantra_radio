// See web_synth.h. Commands are handled on the httpd task, the same task as
// /set: it stays Master::set()'s and sendMidi()'s single producer.
#include "web_synth.h"

#include <cstdint>
#include <cstring>

#include "esp_log.h"
#include "sdkconfig.h"
#include "web_synth_cmd.h"

#if !CONFIG_HTTPD_WS_SUPPORT
#error "The synth page needs CONFIG_HTTPD_WS_SUPPORT (sdkconfig.defaults). If it's there, delete the stale sdkconfig.esp32dev and rebuild."
#endif

// web/synth.html, embedded by CMakeLists.txt (EMBED_TXTFILES) and
// platformio.ini (board_build.embed_txtfiles), NUL-terminated.
extern const char kSynthHtmlStart[] asm("_binary_synth_html_start");
extern const char kSynthHtmlEnd[] asm("_binary_synth_html_end");

namespace web_synth {
namespace {

const char* TAG = "web_synth";
std::atomic<bridge::Master*>* gMaster = nullptr;

esp_err_t handlePage(httpd_req_t* req) {
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  return httpd_resp_send(req, kSynthHtmlStart, kSynthHtmlEnd - kSynthHtmlStart - 1);  // without the NUL
}

esp_err_t handleWs(httpd_req_t* req) {
  if (req->method == HTTP_GET) {  // the upgrade handshake, done by httpd
    ESP_LOGI(TAG, "page connected (socket %d)", httpd_req_to_sockfd(req));
    return ESP_OK;
  }
  uint8_t buf[128];  // the longest command is ~60 bytes
  httpd_ws_frame_t f = {};
  f.payload = buf;
  esp_err_t err = httpd_ws_recv_frame(req, &f, 0);  // length only
  if (err != ESP_OK) return err;
  if (f.len >= sizeof(buf)) return ESP_FAIL;  // not from the page: drop the socket
  err = httpd_ws_recv_frame(req, &f, f.len);
  if (err != ESP_OK) return err;
  if (f.type != HTTPD_WS_TYPE_TEXT) return ESP_OK;
  buf[f.len] = 0;

  char reply[256];
  handle(reinterpret_cast<const char*>(buf), gMaster->load(), reply, sizeof(reply));
  if (!reply[0]) return ESP_OK;
  httpd_ws_frame_t out = {};
  out.type = HTTPD_WS_TYPE_TEXT;
  out.payload = reinterpret_cast<uint8_t*>(reply);
  out.len = std::strlen(reply);
  return httpd_ws_send_frame(req, &out);
}

}  // namespace

void registerHttp(httpd_handle_t server, std::atomic<bridge::Master*>* master) {
  gMaster = master;
  static httpd_uri_t page = {};
  page.uri = "/synth";
  page.method = HTTP_GET;
  page.handler = handlePage;
  static httpd_uri_t ws = {};
  ws.uri = "/synth/ws";
  ws.method = HTTP_GET;
  ws.handler = handleWs;
  ws.is_websocket = true;
  httpd_register_uri_handler(server, &page);
  httpd_register_uri_handler(server, &ws);
}

}  // namespace web_synth
