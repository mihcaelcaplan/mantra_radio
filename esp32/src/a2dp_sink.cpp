#include "a2dp_sink.h"

#include <atomic>
#include <cstring>

#include "esp_a2dp_api.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"

namespace a2dp {
namespace {

const char* TAG = "a2dp";
constexpr uint32_t kAcceptedRate = 44100;  // the engine's rate; 48k: open question
constexpr size_t kRingBytes = 16 * 1024;   // ~93 ms: hand-off only, the hold buffer is in Master

// The PCM callback runs in Bluedroid's task; the bridge task drains the
// ring. A FreeRTOS byte ring is safe between the two.
RingbufHandle_t gRing = nullptr;
std::atomic<bool> gConnected{false}, gStreaming{false};
std::atomic<uint32_t> gRate{0}, gRejected{0}, gOverflow{0};

uint32_t sbcRate(uint8_t sf) {
  if (sf & ESP_A2D_SBC_CIE_SF_44K) return 44100;
  if (sf & ESP_A2D_SBC_CIE_SF_48K) return 48000;
  if (sf & ESP_A2D_SBC_CIE_SF_32K) return 32000;
  if (sf & ESP_A2D_SBC_CIE_SF_16K) return 16000;
  return 0;
}

void onPcm(const uint8_t* buf, uint32_t len) {
  if (gRate.load() != kAcceptedRate) {
    gRejected += len;
    return;
  }
  if (xRingbufferSend(gRing, buf, len, 0) != pdTRUE) gOverflow += len;  // never block the BT stack
}

void onA2dp(esp_a2d_cb_event_t event, esp_a2d_cb_param_t* p) {
  switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT:
      gConnected = p->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED;
      if (!gConnected) gStreaming = false;
      ESP_LOGI(TAG, "connection: %s", gConnected ? "connected" : "disconnected");
      // Visible again once the phone leaves; hidden while connected.
      esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE,
                               gConnected ? ESP_BT_NON_DISCOVERABLE : ESP_BT_GENERAL_DISCOVERABLE);
      break;
    case ESP_A2D_AUDIO_STATE_EVT:
      gStreaming = p->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED;
      ESP_LOGI(TAG, "audio: %s", gStreaming ? "started" : "stopped");
      break;
    case ESP_A2D_AUDIO_CFG_EVT: {
      if (p->audio_cfg.mcc.type != ESP_A2D_MCT_SBC) break;
      const uint32_t rate = sbcRate(p->audio_cfg.mcc.cie.sbc_info.samp_freq);
      gRate = rate;
      if (rate == kAcceptedRate)
        ESP_LOGI(TAG, "SBC %u Hz: accepted", unsigned(rate));
      else
        ESP_LOGE(TAG, "SBC %u Hz: unsupported, audio dropped (the engine runs at 44.1 kHz; "
                      "48 kHz is an open question)", unsigned(rate));
      break;
    }
    default:
      break;
  }
}

void onGap(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t* p) {
  switch (event) {
    case ESP_BT_GAP_AUTH_CMPL_EVT:
      if (p->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) ESP_LOGI(TAG, "paired with %s", p->auth_cmpl.device_name);
      else ESP_LOGW(TAG, "pairing failed: %d", p->auth_cmpl.stat);
      break;
    case ESP_BT_GAP_CFM_REQ_EVT:  // SSP numeric comparison: accept (no display yet)
      esp_bt_gap_ssp_confirm_reply(p->cfm_req.bda, true);
      break;
    case ESP_BT_GAP_PIN_REQ_EVT: {  // legacy pairing: fixed PIN 0000
      esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
      esp_bt_gap_pin_reply(p->pin_req.bda, true, 4, pin);
      break;
    }
    default:
      break;
  }
}

}  // namespace

bool start(const char* name) {
  gRing = xRingbufferCreate(kRingBytes, RINGBUF_TYPE_BYTEBUF);
  if (!gRing) {
    ESP_LOGE(TAG, "no memory for the PCM ring");
    return false;
  }
  esp_err_t err;
  ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));  // Classic only
  esp_bt_controller_config_t bt = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
  if ((err = esp_bt_controller_init(&bt)) != ESP_OK || (err = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT)) != ESP_OK) {
    ESP_LOGE(TAG, "controller: %s", esp_err_to_name(err));
    return false;
  }
  esp_bluedroid_config_t bd = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
  if ((err = esp_bluedroid_init_with_cfg(&bd)) != ESP_OK || (err = esp_bluedroid_enable()) != ESP_OK) {
    ESP_LOGE(TAG, "bluedroid: %s", esp_err_to_name(err));
    return false;
  }
  esp_bt_sp_param_t spType = ESP_BT_SP_IOCAP_MODE;
  esp_bt_io_cap_t ioCap = ESP_BT_IO_CAP_NONE;  // just works
  esp_bt_gap_set_security_param(spType, &ioCap, sizeof(ioCap));
  esp_bt_gap_register_callback(onGap);
  esp_bt_gap_set_device_name(name);

  esp_a2d_register_callback(onA2dp);
  esp_a2d_sink_register_data_callback(onPcm);  // decoded PCM (internal SBC decoder)
  if ((err = esp_a2d_sink_init()) != ESP_OK) {
    ESP_LOGE(TAG, "sink init: %s", esp_err_to_name(err));
    return false;
  }
  esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
  ESP_LOGI(TAG, "A2DP sink \"%s\" discoverable", name);
  return true;
}

size_t read(int16_t* out, size_t maxFrames) {
  // A byte ring can split a wrapped region anywhere, not only on a 4-byte
  // frame boundary, so keep a partial frame for the next call.
  static uint8_t carry[4];
  static size_t carryN = 0;
  if (!gRing || maxFrames == 0) return 0;
  uint8_t* dst = reinterpret_cast<uint8_t*>(out);
  const size_t cap = maxFrames * 4;
  std::memcpy(dst, carry, carryN);
  size_t have = carryN;
  for (int piece = 0; piece < 2 && have < cap; ++piece) {
    size_t got = 0;
    void* p = xRingbufferReceiveUpTo(gRing, &got, 0, cap - have);
    if (!p) break;
    std::memcpy(dst + have, p, got);
    vRingbufferReturnItem(gRing, p);
    have += got;
  }
  const size_t frames = have / 4;
  carryN = have % 4;
  std::memcpy(carry, dst + frames * 4, carryN);
  return frames;
}

Status status() {
  Status s;
  s.connected = gConnected;
  s.streaming = gStreaming;
  s.sampleRate = gRate;
  s.rejectedBytes = gRejected;
  s.overflowBytes = gOverflow;
  return s;
}

}  // namespace a2dp
