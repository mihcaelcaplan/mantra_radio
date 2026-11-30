// The bridge on the ESP32: bridge::Master (shared/bridge, the same code the
// host sim runs) over the SPI master, fed by a stand-in for A2DP.
// Not yet run on hardware.
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "bridge/master.h"
#include "esp_log.h"
#include "esp_spi_master.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace {

const char* TAG = "bridge";
constexpr double kRate = 44100.0;
constexpr size_t kHoldFrames = 8192;  // 32 KB, 186 ms (flow-control.md)

// Stand-in for A2DP until phase 2: a 440 Hz tone, delivered in real time.
class ToneSource {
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
EspSpiMaster gSpi;
ToneSource gTone;

[[maybe_unused]] void bridgeTask(void*) {  // unused in link-test builds
  bridge::Master::Config cfg;
  cfg.hold = gHold;
  cfg.holdFrames = kHoldFrames;
  cfg.timeoutMs = 5;  // short: a missing Teensy must not stall the loop
  cfg.build = "esp32";
  cfg.log = logLine;
  static bridge::Master master(gSpi, cfg);  // ~5 KB of buffers: keep off the task stack

  const double t0 = nowSec();
  double nextReport = 1.0;
  uint32_t lastTransfers = 0;
  for (;;) {
    const double t = nowSec() - t0;
    gTone.deliver(t, master);
    // Yield when idle (1 ms tick, sdkconfig.defaults) and after a failure,
    // so a transfer that fails fast can't starve the idle task's watchdog.
    if (master.poll(t) != bridge::Master::Result::Transferred) vTaskDelay(1);

    if (t >= nextReport) {
      nextReport += 1.0;
      const bridge::Master::Stats& s = master.stats();
      const bridge::msg::EngineStats* p = master.peerStats();
      ESP_LOGI(TAG, "%s  xfer/s %u  timeouts %u  hold %u (dropped %llu)  teensy fifo %u underruns %u",
               master.versionMismatch() ? "VERSION MISMATCH" : master.linked() ? "linked" : "no peer",
               unsigned(s.transfers - lastTransfers), unsigned(s.timeouts), unsigned(master.held()),
               (unsigned long long)s.holdDrops, p ? unsigned(p->fifoFill) : 0u, p ? unsigned(p->underruns) : 0u);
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
        const uint32_t ok = rep->ok - base.ok, crc = rep->crcErrors - base.crcErrors;
        const uint32_t pat = rep->patternErrors - base.patternErrors, mis = rep->missed - base.missed;
        const uint32_t dup = rep->duplicates - base.duplicates;
        std::snprintf(teensy, sizeof(teensy), "teensy ok %u crc %u pattern %u missed %u dup %u", unsigned(ok),
                      unsigned(crc), unsigned(pat), unsigned(mis), unsigned(dup));
        teensyOk = crc == 0 && pat == 0 && mis == 0 && ok + 2 >= sent * 95 / 100;
      } else {
        std::snprintf(teensy, sizeof(teensy), "teensy no report");
      }
      const bool espOk = rx.crcErrors == 0 && rx.patternErrors == 0 && rx.missed == 0 && rx.ok >= sent * 95 / 100;
      ESP_LOGI(TAG, "linktest %d MHz mode %d: %s  sent %u | %s | esp32 ok %u crc %u pattern %u missed %u dup %u%s",
               mhz, EspSpiMaster::kMode, teensyOk && espOk && sent > 0 ? "PASS" : "FAIL", unsigned(sent), teensy,
               unsigned(rx.ok), unsigned(rx.crcErrors), unsigned(rx.patternErrors), unsigned(rx.missed),
               unsigned(rx.duplicates),
               master.stats().timeouts > timeouts0 ? "  (READY timeouts)" : "");
    }
  }
}
#endif

}  // namespace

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
  xTaskCreatePinnedToCore(bridgeTask, "bridge", 6144, nullptr, 5, nullptr, 1);
#endif
}
