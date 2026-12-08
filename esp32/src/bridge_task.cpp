// The bridge on the ESP32: bridge::Master (shared/bridge, the same code the
// host sim runs) over the SPI master, fed by A2DP (or the tone stand-in, env esp32dev_tone).
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "a2dp_sink.h"
#include "bridge/master.h"
#include "bridge/settings_text.h"
#include "esp_http_server.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_spi_master.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "teensy_update.h"
#include "web_synth.h"

namespace {

const char* TAG = "bridge";
constexpr double kRate = 44100.0;
constexpr size_t kHoldFrames = 8192;  // 32 KB, 186 ms (flow-control.md)

// Stand-in for A2DP (env esp32dev_tone): a 440 Hz tone, in real time, for
// bench audio without a phone.
class [[maybe_unused]] ToneSource {
 public:
  // Frames that have "arrived" by time t, pushed into the master.
  void deliver(double t, bridge::Master& m) {
    const uint64_t due = static_cast<uint64_t>(t * kRate);
    int16_t frame[2];
    while (arrived_ < due) {
      frame[0] = frame[1] = static_cast<int16_t>(8000.0f * std::sin(phase_));
      phase_ += kInc;
      if (phase_ > 2.0f * float(M_PI)) phase_ -= 2.0f * float(M_PI);
      m.pushAudio(frame, 1);
      ++arrived_;
    }
  }

 private:
  static constexpr float kInc = 2.0f * float(M_PI) * 440.0f / float(kRate);
  uint64_t arrived_ = 0;
  float phase_ = 0;
};

void logLine(const char* line, void*) { ESP_LOGI(TAG, "%s", line); }

double nowSec() { return esp_timer_get_time() / 1e6; }

int16_t gHold[2 * kHoldFrames];  // static: 32 KB, no heap churn
std::atomic<bridge::Master*> gMaster{nullptr};  // for the example HTTP endpoints; set once by the bridge task
EspSpiMaster gSpi;
#ifdef BRIDGE_TONE
ToneSource gTone;
#else
int16_t gPcm[2 * 512];  // one hand-off chunk from the A2DP ring
#endif

[[maybe_unused]] void bridgeTask(void*) {  // unused in link-test builds
  bridge::Master::Config cfg;
  cfg.hold = gHold;
  cfg.holdFrames = kHoldFrames;
  cfg.timeoutMs = 5;  // short: a missing Teensy must not stall the loop
  cfg.build = "esp32";
  cfg.log = logLine;
  static bridge::Master master(gSpi, cfg);  // ~5 KB of buffers: keep off the task stack
  gMaster = &master;

  const double t0 = nowSec();
  double nextReport = 1.0;
  uint32_t lastTransfers = 0;
  for (;;) {
    const double t = nowSec() - t0;
#ifdef BRIDGE_TONE
    gTone.deliver(t, master);
#else
    for (size_t n; (n = a2dp::read(gPcm, 512)) > 0;) master.pushAudio(gPcm, n);
#endif
    teensy_update_poll(master);  // starts an update uploaded at /update
    // Yield when idle (1 ms tick, sdkconfig.defaults) and after a failure,
    // so a transfer that fails fast can't starve the idle task's watchdog.
    if (master.poll(t) != bridge::Master::Result::Transferred) vTaskDelay(1);

    if (t >= nextReport) {
      nextReport += 1.0;
      const bridge::Master::Stats& s = master.stats();
      const bridge::msg::EngineStats* p = master.peerStats();
      ESP_LOGI(TAG, "%s  xfer/s %u  timeouts %u  hold %u (dropped %llu)  teensy fifo %u underruns %u  heap %u (min %u)",
               master.versionMismatch() ? "VERSION MISMATCH" : master.linked() ? "linked" : "no peer",
               unsigned(s.transfers - lastTransfers), unsigned(s.timeouts), unsigned(master.held()),
               (unsigned long long)s.holdDrops, p ? unsigned(p->fifoFill) : 0u, p ? unsigned(p->underruns) : 0u,
               unsigned(esp_get_free_heap_size()), unsigned(esp_get_minimum_free_heap_size()));
#ifndef BRIDGE_TONE
      const a2dp::Status a = a2dp::status();
      ESP_LOGI(TAG, "a2dp: %s%s  %u Hz  rejected %u B  ring overflow %u B", a.connected ? "connected" : "idle",
               a.streaming ? ", streaming" : "", unsigned(a.sampleRate), unsigned(a.rejectedBytes),
               unsigned(a.overflowBytes));
#endif
      lastTransfers = s.transfers;
    }
  }
}

#ifdef BRIDGE_LINK_TEST
// Bench bring-up (docs/bring-up.md): no audio. Sweeps the SPI clock, 3 s
// per step, with full-width link.test frames both ways, and prints one
// PASS/FAIL line per step. Mode is fixed per build (BRIDGE_SPI_MODE).
void linkTestTask(void*) {
  bridge::Master::Config cfg;
  cfg.hold = gHold;
  cfg.holdFrames = kHoldFrames;
  cfg.timeoutMs = 5;
  cfg.log = logLine;
  cfg.linkTest = true;
  static bridge::Master master(gSpi, cfg);

  static const int kStepsMHz[] = {1, 5, 10, 20};
  constexpr double kStepSec = 3.0;
  for (;;) {
    for (int mhz : kStepsMHz) {
      gSpi.setClock(mhz * 1000 * 1000);
      master.resetLinkTest();
      bridge::msg::LinkTestCounters base;  // the slave's counters run on: diff them
      bool haveBase = false;
      uint32_t timeouts0 = master.stats().timeouts;
      const double t0 = nowSec();
      uint32_t n = 0;
      while (nowSec() - t0 < kStepSec) {
        if (master.poll(nowSec()) != bridge::Master::Result::Transferred) vTaskDelay(1);
        else if (++n % 50 == 0) vTaskDelay(1);  // let the idle task feed the watchdog
        if (!haveBase && master.linkTestReport()) {
          base = *master.linkTestReport();
          haveBase = true;
        }
      }

      const uint32_t sent = master.linkTestSent();
      const bridge::msg::LinkTestCounters& rx = master.linkTestReceived();
      const bridge::msg::LinkTestCounters* rep = master.linkTestReport();
      char teensy[96];
      bool teensyOk = false;
      if (rep && haveBase) {
        bridge::msg::LinkTestCounters d;  // this step only
        d.ok = rep->ok - base.ok;
        d.crcErrors = rep->crcErrors - base.crcErrors;
        d.patternErrors = rep->patternErrors - base.patternErrors;
        d.missed = rep->missed - base.missed;
        d.duplicates = rep->duplicates - base.duplicates;
        std::snprintf(teensy, sizeof(teensy), "teensy ok %u crc %u pattern %u missed %u dup %u", unsigned(d.ok),
                      unsigned(d.crcErrors), unsigned(d.patternErrors), unsigned(d.missed),
                      unsigned(d.duplicates));
        teensyOk = bridge::msg::linkTestPass(d, sent);
      } else {
        std::snprintf(teensy, sizeof(teensy), "teensy no report");
      }
      const bool espOk = bridge::msg::linkTestPass(rx, sent);
      ESP_LOGI(TAG, "linktest %d MHz mode %d: %s  sent %u | %s | esp32 ok %u crc %u pattern %u missed %u dup %u%s",
               mhz, EspSpiMaster::kMode, teensyOk && espOk ? "PASS" : "FAIL", unsigned(sent), teensy,
               unsigned(rx.ok), unsigned(rx.crcErrors), unsigned(rx.patternErrors), unsigned(rx.missed),
               unsigned(rx.duplicates),
               master.stats().timeouts > timeouts0 ? "  (READY timeouts)" : "");
    }
  }
}
#endif

// ---- EXAMPLE endpoints, for the bench and as a usage example of
// Master::set(). Not the final control API (that's still to be designed).
//   GET /set                           list the settings
//   GET /set?param=filter&v=1200,0.3   queue one (bridge/settings_text.h)
//   GET /status                        link, settings and Bluetooth state

void urlDecode(char* s) {
  char* o = s;
  for (; *s; ++s) {
    if (*s == '%' && s[1] && s[2]) {
      char hex[3] = {s[1], s[2], 0};
      *o++ = static_cast<char>(std::strtol(hex, nullptr, 16));
      s += 2;
    } else {
      *o++ = *s == '+' ? ' ' : *s;
    }
  }
  *o = 0;
}

esp_err_t sendText(httpd_req_t* req, const char* status, const char* text) {
  httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "text/plain");
  return httpd_resp_send(req, text, HTTPD_RESP_USE_STRLEN);
}

esp_err_t handleSet(httpd_req_t* req) {
  char query[128] = {}, name[24] = {}, values[80] = {};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "param", name, sizeof(name)) != ESP_OK) {
    static char help[1400];
    size_t n = 0;
    int len = 0;
    const bridge::text::Entry* t = bridge::text::table(n);
    len += std::snprintf(help + len, sizeof(help) - len, "usage: /set?param=NAME&v=V1,V2,...\n\n");
    for (size_t i = 0; i < n && len < int(sizeof(help)); ++i)
      len += std::snprintf(help + len, sizeof(help) - len, "%-11s %s\n", t[i].name, t[i].help);
    return sendText(req, "200 OK", help);
  }
  httpd_query_key_value(query, "v", values, sizeof(values));  // optional (clearadsr)
  urlDecode(name);
  urlDecode(values);

  bridge::Master* m = gMaster.load();
  if (!m) return sendText(req, "503 Service Unavailable", "bridge not running (link test build?)\n");
  bridge::Master::Setting s;
  const char* err = "";
  char msg[256];  // name (24) + values (80) + text: sized for -Werror=format-truncation
  if (!bridge::text::parse(name, values, s, err)) {
    std::snprintf(msg, sizeof(msg), "%s: %s (see /set)\n", name, err);
    return sendText(req, "400 Bad Request", msg);
  }
  if (!m->set(s)) return sendText(req, "503 Service Unavailable", "settings queue full, try again\n");
  std::snprintf(msg, sizeof(msg), "queued %s %s (link %s; %u acked so far)\n", name, values,
                m->linked() ? "up" : "down: sent after the handshake", unsigned(m->settingsAcked()));
  return sendText(req, "200 OK", msg);
}

esp_err_t handleStatus(httpd_req_t* req) {
  // Reads Master from the httpd task while the bridge task updates it: fine
  // for a display page (values may be a moment stale), nothing is written.
  char msg[512];
  size_t len = 0;
  auto add = [&](const char* fmt, auto... args) {  // guarded: never runs past msg
    if (len >= sizeof(msg)) return;
    const int n = std::snprintf(msg + len, sizeof(msg) - len, fmt, args...);
    if (n > 0) len = len + size_t(n) < sizeof(msg) ? len + size_t(n) : sizeof(msg) - 1;
  };
  bridge::Master* m = gMaster.load();
  if (m) {
    const bridge::Master::Stats& s = m->stats();
    const bridge::msg::EngineStats* p = m->peerStats();
    add("link: %s\ntransfers %u  timeouts %u  bad replies %u\nhold %u frames  dropped %llu\n"
        "settings acked %u  pending %u\n",
        m->versionMismatch() ? "VERSION MISMATCH" : m->linked() ? "up" : "down", unsigned(s.transfers),
        unsigned(s.timeouts), unsigned(s.badReplies), unsigned(m->held()), (unsigned long long)s.holdDrops,
        unsigned(m->settingsAcked()), unsigned(m->settingsPending()));
    if (p)
      add("teensy fifo %u  underruns %u  drift -%u/+%u  cpu %.1f%%\n", unsigned(p->fifoFill),
          unsigned(p->underruns), unsigned(p->dropped), unsigned(p->repeated), p->cpuX100 / 100.0);
  } else {
    add("bridge not running (link test build?)\n");
  }
#if !defined(BRIDGE_TONE) && !defined(BRIDGE_LINK_TEST)
  const a2dp::Status a = a2dp::status();
  add("bluetooth: %s%s  %u Hz\n", a.connected ? "connected" : "idle", a.streaming ? ", streaming" : "",
      unsigned(a.sampleRate));
#endif
  add("heap free %u  min %u\n", unsigned(esp_get_free_heap_size()), unsigned(esp_get_minimum_free_heap_size()));
  return sendText(req, "200 OK", msg);
}

}  // namespace

// Called by main.c's start_http(). Example endpoints: see above; and the
// synth test page (web_synth.h), on the same httpd task.
extern "C" void bridge_register_http(httpd_handle_t server) {
  static httpd_uri_t set = {};
  set.uri = "/set";
  set.method = HTTP_GET;
  set.handler = handleSet;
  static httpd_uri_t status = {};
  status.uri = "/status";
  status.method = HTTP_GET;
  status.handler = handleStatus;
  httpd_register_uri_handler(server, &set);
  httpd_register_uri_handler(server, &status);
  web_synth::registerHttp(server, &gMaster);  // /synth: the synth test page
}

extern "C" void bridge_start(void) {
  if (!gSpi.begin(EspSpiMaster::Pins{})) {
    ESP_LOGE(TAG, "SPI master init failed; bridge not started");
    return;
  }
  // Core 1: away from WiFi (core 0), and later Bluetooth.
#ifdef BRIDGE_LINK_TEST
  ESP_LOGW(TAG, "link test build: no audio, sweeping the SPI clock (mode %d)", EspSpiMaster::kMode);
  xTaskCreatePinnedToCore(linkTestTask, "linktest", 6144, nullptr, 5, nullptr, 1);
#else
#ifndef BRIDGE_TONE
  if (!a2dp::start("mantra radio")) ESP_LOGE(TAG, "A2DP sink failed to start; bridge runs without audio");
#endif
  xTaskCreatePinnedToCore(bridgeTask, "bridge", 6144, nullptr, 5, nullptr, 1);
#endif
}
