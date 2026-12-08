// ESP32 hello world (ESP-IDF): logs to serial and serves a plain HTML page
// from its own open WiFi access point, "mantra radio xxxxxx" (last three bytes
// of the AP MAC, so several units on one bench can be told apart).
#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_mac.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "teensy_update.h"

#define AP_SSID_PREFIX "mantra radio"

void bridge_start(void);  // bridge_task.cpp: SPI link to the Teensy
void bridge_register_http(httpd_handle_t server);  // bridge_task.cpp: example /set, /status, /synth

static const char *TAG = "mantra";

static esp_err_t root_get(httpd_req_t *req) {
    static const char page[] =
        "<!doctype html><html><body><h1>hello world</h1>"
        "<p><a href=\"/synth\">Synth test page</a>: play the Teensy and move every sound setting</p>"
        "<p>Examples: <a href=\"/status\">status</a> &middot; <a href=\"/set\">settings</a></p>"
        "<p><a href=\"/update\">Update the Teensy firmware</a></p></body></html>";
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, page, HTTPD_RESP_USE_STRLEN);
}

static void start_ap(void) {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP));

    wifi_config_t ap_cfg = {
        .ap = {
            .channel = 1,
            .authmode = WIFI_AUTH_OPEN,  // no password
            .max_connection = 4,
        },
    };
    // Unique per unit, stable across reboots: "mantra radio a1b2c3".
    int n = snprintf((char *)ap_cfg.ap.ssid, sizeof(ap_cfg.ap.ssid), "%s %02x%02x%02x",
                     AP_SSID_PREFIX, mac[3], mac[4], mac[5]);
    ap_cfg.ap.ssid_len = (uint8_t)n;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "AP \"%s\" up at http://192.168.4.1/", (const char *)ap_cfg.ap.ssid);
}

static void start_http(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.lru_purge_enable = true;  // browsers hold idle keep-alive sockets; the synth page adds a WebSocket
    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &cfg));

    static const httpd_uri_t root = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = root_get,
    };
    httpd_register_uri_handler(server, &root);
    bridge_register_http(server);  // example endpoints, not the final control API
    teensy_update_register_http(server);  // /update: Teensy firmware from the browser
}

void app_main(void) {
    printf("hello world\n");

    esp_err_t err = nvs_flash_init();  // WiFi driver stores calibration in NVS
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    start_ap();
    start_http();
    bridge_start();
}
