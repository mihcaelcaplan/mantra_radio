// The synth window shared by the macOS live apps: a computer-keyboard piano
// and a slider for every sound setting. macOS only (Cocoa).
//
// It plays nothing itself. Notes and settings go to a backend:
//   teensy_live            -> straight into SynthSource (as USB MIDI would)
//   esp32_live             -> bridge::Master, over the bridge to teensy_live
// Settings leave the window in wire form (bridge/protocol.h: synth.param,
// fx.param, engine.gain), so both paths carry exactly the same values.
//
// Keys go by position (the usual DAW "musical typing" layout on a US
// keyboard), so any layout works:
//   a w s e d f t g y h u j k o l p ; '   notes, C up to F
//   z / x  octave down / up      c / v  velocity down / up
//   space  all notes off         Esc, Cmd-Q or close  quit
// Notes start on key-down and stop on key-up. Leaving the window releases
// them, since its key-ups would go elsewhere.
#pragma once

#include <cstdint>
#include <string>

#include "bridge/protocol.h"
#include "midi_event.h"

// Main thread only, like the board's loop().
class SynthWindowBackend {
 public:
  virtual ~SynthWindowBackend() = default;
  // A note or controller. False if it couldn't be queued (it's dropped).
  virtual bool note(const midi::Event& e) = 0;
  // A setting: type msg::kSynthParam or kFxParam with p.id, or
  // msg::kEngineGain with the volume in p.v[0]. False if there's no room
  // now; the window sends the latest value again shortly.
  virtual bool setting(uint8_t type, const bridge::msg::Param& p) = 0;
  // A status line under the keyboard help, refreshed a few times a second.
  virtual std::string status() { return {}; }
  // Stop audio, print stats, exit the process. Every way out calls this.
  [[noreturn]] virtual void quit() = 0;
};

struct SynthWindowOptions {
  const char* title = "Teensy synth";
  float volume = 0.5f;  // the volume slider's starting value
};

// Opens the window and runs the app on the main thread. Never returns:
// Esc, Cmd-Q, closing the window, Ctrl-C and SIGTERM all end in quit().
[[noreturn]] void runSynthWindow(SynthWindowBackend& backend, const SynthWindowOptions& options);
