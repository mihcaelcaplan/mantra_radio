// Teensy firmware update from the browser, over the AP:
//
//   GET  /update         a page: drop the firmware.hex PlatformIO builds
//                        (teensy/.pio/build/teensy41/firmware.hex). The page
//                        turns it into the raw flash image and POSTs it here.
//   POST /update         the raw image: saved to the `storage` partition,
//                        then the bridge task sends it to the Teensy with
//                        bridge::Master::startFirmware() (fw.* messages).
//   GET  /update/status  progress as JSON, polled by the page.
//
// The Teensy checks the image (crc, Teensy 4 boot header, updater id),
// installs it and reboots; the next handshake means it's done. If anything
// goes wrong the Teensy can always be flashed over USB.
#include "teensy_update.h"

#include <atomic>
#include <cstdio>
#include <cstring>

#include "bridge/crc32.h"
#include "bridge/master.h"
#include "esp_log.h"
#include "esp_partition.h"

namespace {

const char* TAG = "update";

const esp_partition_t* gPart = nullptr;     // `storage` (partitions.csv)
std::atomic<bridge::Master*> gMaster{nullptr};
std::atomic<bool> gUploading{false};
std::atomic<bool> gRequest{false};          // an image is stored and waits for the bridge task
uint32_t gSize = 0, gCrc = 0;               // written before gRequest (release)
uint8_t gBuf[4096];                         // httpd runs one handler at a time

extern const char kPage[];

bool readImage(uint32_t offset, uint8_t* out, size_t n, void*) {
  return esp_partition_read(gPart, offset, out, n) == ESP_OK;
}

esp_err_t sendText(httpd_req_t* req, const char* status, const char* text) {
  httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "text/plain");
  return httpd_resp_send(req, text, HTTPD_RESP_USE_STRLEN);
}

bool busy() {
  bridge::Master* m = gMaster.load();
  const bridge::Master::FwPhase p = m ? m->fwPhase() : bridge::Master::FwPhase::None;
  return gUploading.load() || gRequest.load() || p == bridge::Master::FwPhase::Sending ||
         p == bridge::Master::FwPhase::Installing;
}

esp_err_t handlePage(httpd_req_t* req) {
  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, kPage, HTTPD_RESP_USE_STRLEN);
}

esp_err_t handleUpload(httpd_req_t* req) {
  if (!gPart) return sendText(req, "500 Internal Server Error", "no `storage` partition\n");
  if (!gMaster.load()) return sendText(req, "503 Service Unavailable", "bridge not running (link test build?)\n");
  if (busy()) return sendText(req, "409 Conflict", "an update is already running\n");
  const size_t total = req->content_len;
  if (total == 0 || total > gPart->size) {
    char msg[96];
    std::snprintf(msg, sizeof(msg), "image is %u bytes; at most %u fit\n", unsigned(total), unsigned(gPart->size));
    return sendText(req, "413 Payload Too Large", msg);
  }

  gUploading = true;
  uint32_t crc = 0;
  for (size_t off = 0; off < total;) {  // sector by sector: erase, write
    const size_t want = total - off < sizeof(gBuf) ? total - off : sizeof(gBuf);
    size_t got = 0;
    for (int timeouts = 0; got < want;) {
      const int r = httpd_req_recv(req, reinterpret_cast<char*>(gBuf) + got, want - got);
      if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) continue;
      if (r <= 0) {
        gUploading = false;
        ESP_LOGW(TAG, "upload broke off at %u of %u bytes", unsigned(off + got), unsigned(total));
        return ESP_FAIL;  // closes the connection
      }
      got += r;
    }
    if (esp_partition_erase_range(gPart, off, sizeof(gBuf)) != ESP_OK ||
        esp_partition_write(gPart, off, gBuf, want) != ESP_OK) {
      gUploading = false;
      return sendText(req, "500 Internal Server Error", "could not write the ESP32's flash\n");
    }
    crc = bridge::crc32(gBuf, want, crc);
    off += want;
  }
  gSize = static_cast<uint32_t>(total);
  gCrc = crc;
  gRequest.store(true, std::memory_order_release);
  gUploading = false;
  ESP_LOGI(TAG, "stored %u bytes, crc %08x; sending to the Teensy", unsigned(total), unsigned(crc));
  return sendText(req, "200 OK", "stored, sending to the Teensy\n");
}

const char* phaseName(bridge::Master::FwPhase p) {
  switch (p) {
    case bridge::Master::FwPhase::Sending: return "sending";
    case bridge::Master::FwPhase::Installing: return "installing";
    case bridge::Master::FwPhase::Done: return "done";
    case bridge::Master::FwPhase::Failed: return "failed";
    default: return "idle";
  }
}

esp_err_t handleStatus(httpd_req_t* req) {
  // Read while the bridge task runs: display values, a moment stale at worst.
  bridge::Master* m = gMaster.load();
  char build[17] = {};
  if (m) {
    const char* b = m->peer().build;
    for (size_t i = 0; i < 16 && b[i]; ++i) build[i] = (b[i] >= 0x20 && b[i] < 0x7F && b[i] != '"' && b[i] != '\\') ? b[i] : '?';
  }
  const char* phase = gUploading.load() ? "uploading" : gRequest.load() ? "queued" : m ? phaseName(m->fwPhase()) : "idle";
  char json[384];
  std::snprintf(json, sizeof(json),
                "{\"phase\":\"%s\",\"acked\":%u,\"size\":%u,\"error\":\"%s\",\"linked\":%s,\"teensy\":\"%s\"}", phase,
                m ? unsigned(m->fwAcked()) : 0u, m ? unsigned(m->fwSize()) : 0u,
                m && m->fwPhase() == bridge::Master::FwPhase::Failed ? m->fwFailure() : "",
                m && m->linked() ? "true" : "false", build);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

// The page. Parses Intel HEX in the browser (records 00, 01, 02, 04), so
// the ESP32 only ever sees the raw image from 0x60000000.
const char kPage[] = R"HTML(<!doctype html>
<html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>mantra radio: Teensy firmware</title>
<style>
body{font:16px/1.4 system-ui,sans-serif;max-width:34em;margin:2em auto;padding:0 1em;color:#222}
#drop{border:2px dashed #999;border-radius:8px;padding:2.5em 1em;text-align:center;cursor:pointer}
#drop.over{border-color:#06c;background:#eef5ff}
progress{width:100%;height:1.2em;margin-top:1em}
#msg{margin-top:.6em;white-space:pre-wrap}
.err{color:#b00}.ok{color:#080}
small{color:#666}
</style></head><body>
<h1>Teensy firmware</h1>
<p><small>Drop <code>teensy/.pio/build/teensy41/firmware.hex</code>. If anything goes wrong, flash over USB as usual.</small></p>
<div id="drop">Drop firmware.hex here, or click to choose<input id="file" type="file" accept=".hex" hidden></div>
<progress id="bar" max="1" value="0" hidden></progress>
<div id="msg"></div>
<p><a href="/">back</a></p>
<script>
const ID = "mantra-radio teensy41 fw-update v1";
const drop = document.getElementById('drop'), file = document.getElementById('file');
const bar = document.getElementById('bar'), msg = document.getElementById('msg');
let polling = null;

function say(text, cls) { msg.textContent = text; msg.className = cls || ''; }

function parseHex(text) {
  const chunks = []; let base = 0, lo = Infinity, hi = 0;
  for (const raw of text.split(/\r?\n/)) {
    const line = raw.trim();
    if (!line) continue;
    if (line[0] !== ':') throw 'not an Intel HEX file';
    const b = line.slice(1).match(/../g).map(h => parseInt(h, 16));
    let sum = 0; for (const x of b) sum += x;
    if (sum & 0xff) throw 'bad checksum in the .hex';
    const n = b[0], addr = (b[1] << 8) | b[2], type = b[3], data = b.slice(4, 4 + n);
    if (type === 0) {
      const a = base + addr; chunks.push([a, data]);
      lo = Math.min(lo, a); hi = Math.max(hi, a + n);
    } else if (type === 1) break;
    else if (type === 2) base = ((data[0] << 8) | data[1]) << 4;
    else if (type === 4) base = (((data[0] << 8) | data[1]) << 16) >>> 0;
  }
  if (lo !== 0x60000000) throw 'not a Teensy 4 image (starts at 0x' + lo.toString(16) + ')';
  const img = new Uint8Array(hi - lo).fill(0xff);
  for (const [a, d] of chunks) img.set(d, a - lo);
  return img;
}

function hasId(img) {
  const id = new TextEncoder().encode(ID);
  outer: for (let i = 0; i + id.length <= img.length; i++) {
    if (img[i] !== id[0]) continue;
    for (let j = 1; j < id.length; j++) if (img[i + j] !== id[j]) continue outer;
    return true;
  }
  return false;
}

async function send(f) {
  let img;
  try {
    img = parseHex(await f.text());
    if (!hasId(img)) throw 'this firmware has no updater in it: it could only be updated over USB afterwards';
  } catch (e) { say(String(e), 'err'); return; }
  say('uploading ' + img.length + ' bytes to the ESP32...');
  bar.hidden = false; bar.max = img.length; bar.value = 0;
  const xhr = new XMLHttpRequest();
  xhr.open('POST', '/update');
  xhr.setRequestHeader('Content-Type', 'application/octet-stream');
  xhr.upload.onprogress = e => { bar.value = e.loaded; };
  xhr.onload = () => {
    if (xhr.status !== 200) { say('upload failed: ' + xhr.responseText, 'err'); return; }
    bar.value = 0; poll();
  };
  xhr.onerror = () => say('upload failed: connection lost', 'err');
  xhr.send(img);
}

async function poll() {
  clearTimeout(polling);
  let s;
  try { s = await (await fetch('/update/status')).json(); }
  catch (e) { polling = setTimeout(poll, 1000); return; }
  if (s.size) { bar.hidden = false; bar.max = s.size; bar.value = s.acked; }
  switch (s.phase) {
    case 'uploading': say('uploading to the ESP32...'); break;
    case 'queued': say('stored; starting the transfer to the Teensy...'); break;
    case 'sending': say('sending to the Teensy: ' + s.acked + ' of ' + s.size + ' bytes'); break;
    case 'installing': say('the Teensy is installing and rebooting...'); break;
    case 'done': say('done: the Teensy is back (' + s.teensy + ')', 'ok'); return;
    case 'failed': say('failed: ' + s.error, 'err'); return;
    default: say(s.linked ? 'Teensy linked (' + s.teensy + ')' : 'no Teensy linked'); return;
  }
  polling = setTimeout(poll, 400);
}

drop.onclick = () => file.click();
file.onchange = () => file.files[0] && send(file.files[0]);
drop.ondragover = e => { e.preventDefault(); drop.classList.add('over'); };
drop.ondragleave = () => drop.classList.remove('over');
drop.ondrop = e => {
  e.preventDefault(); drop.classList.remove('over');
  if (e.dataTransfer.files[0]) send(e.dataTransfer.files[0]);
};
poll();
</script></body></html>
)HTML";

}  // namespace

void teensy_update_poll(bridge::Master& master) {
  gMaster.store(&master);
  if (gRequest.load(std::memory_order_acquire)) {
    master.startFirmware(gSize, gCrc, readImage, nullptr);  // on failure, its phase says why
    gRequest.store(false);
  }
}

extern "C" void teensy_update_register_http(httpd_handle_t server) {
  gPart = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "storage");
  if (!gPart) ESP_LOGE(TAG, "no `storage` partition: Teensy updates disabled");

  static httpd_uri_t page = {};
  page.uri = "/update";
  page.method = HTTP_GET;
  page.handler = handlePage;
  static httpd_uri_t upload = {};
  upload.uri = "/update";
  upload.method = HTTP_POST;
  upload.handler = handleUpload;
  static httpd_uri_t status = {};
  status.uri = "/update/status";
  status.method = HTTP_GET;
  status.handler = handleStatus;
  httpd_register_uri_handler(server, &page);
  httpd_register_uri_handler(server, &upload);
  httpd_register_uri_handler(server, &status);
}
