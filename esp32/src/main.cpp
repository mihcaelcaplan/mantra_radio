// ESP32 hello world: prints to serial and serves a plain HTML page
// from its own open WiFi access point, "mantra radio".
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>

static const char *AP_SSID = "mantra radio";

WebServer server(80);

void handleRoot() {
  server.send(200, "text/html",
              "<!doctype html><html><body><h1>hello world</h1></body></html>");
}

void setup() {
  Serial.begin(115200);
  Serial.println("hello world");

  WiFi.softAP(AP_SSID);  // open network, no password
  Serial.printf("AP \"%s\" up at http://%s/\n", AP_SSID,
                WiFi.softAPIP().toString().c_str());

  server.on("/", handleRoot);
  server.begin();
}

void loop() {
  server.handleClient();
}
