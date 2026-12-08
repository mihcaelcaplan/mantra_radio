// The synth page's commands (esp32/src/web/synth.html), one per WebSocket
// text frame, applied to bridge::Master. Plain C++, no ESP-IDF: the
// firmware (web_synth.cpp) and the host's web_live run this same code.
//
//   set NAME V1,V2,..   Master::set(); names and values as bridge/settings_text.h
//                       (the /set endpoint's). Replies "busy NAME" if the queue
//                       is full (the page sends its latest value again), or
//                       "err NAME: reason" if it doesn't parse.
//   on NOTE VEL         note on, channel 1   \  Master::sendMidi(); reply
//   off NOTE            note off             |  "drop" if it couldn't be
//   cc NUM VAL          controller           /  queued (link down, queue full)
//   ?                   reply "status TEXT": the link, one line
//
// Single producer, like Master::set(): call from the one task that owns the
// Master's queues (on the ESP32, the httpd task, which also runs /set).
#pragma once

#include <cstddef>

namespace bridge {
class Master;
}

namespace web_synth {

// cmd: one command, NUL-terminated. m may be null (bridge not running).
// Writes the reply into reply (empty: none).
void handle(const char* cmd, bridge::Master* m, char* reply, size_t cap);

}  // namespace web_synth
