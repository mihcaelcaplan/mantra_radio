// The synth window shared by teensy_live and esp32_live. See synth_window.h.
#import <Cocoa/Cocoa.h>
#include <Carbon/Carbon.h>  // kVK_* key codes

#include <cmath>
#include <csignal>
#include <cstdio>
#include <vector>

#include "synth_window.h"

namespace msg = bridge::msg;

namespace {

SynthWindowBackend* backend = nullptr;

// ---- Sound settings: what the sliders hold, and sending them.

struct Sound {
  bool adsrOn = false;  // off: the voice's own envelopes
  float attack = 0.01f, decay = 0.3f, sustain = 0.7f, release = 0.5f;
  float cutoff = 19000.0f, resonance = 0.0f;  // 19 kHz: filter off
  float brightness = 0.5f;                    // 0.5: the voice as programmed
  float tune = 0.0f;
  float algorithm = 0.0f;  // 0: the voice's own (sent as -1)
  float feedback = -1.0f;  // -1: the voice's own
  float glide = 0.0f;
  bool mono = false;
  float lfoRate = 5.0f, vibrato = 0.0f, tremolo = 0.0f;  // one LFO: shared rate
  float chorusRate = 0.8f, chorusDepth = 0.0f;
  float tempo = 120.0f;  // arpeggiator and delay sync
  bool delaySync = true;
  float delayTime = 0.375f, delayLeft = 3.0f, delayRight = 4.0f;
  float delayFeedback = 0.35f, delayLevel = 0.0f;
  float reverbSize = 0.7f, reverbLevel = 0.0f;
  float volume = 0.5f;
  bool arpOn = false, arpLatch = false;
  float arpMode = 0.0f;  // msg::ArpModeWire
  float arpRate = 2.0f;  // index into kArpSteps: 1/16
  float arpOctaves = 1.0f, arpGate = 0.5f;
} sound;

// One bit per message: set when a control moves, cleared once the backend
// took it. Sending at most every 20 ms (and retrying when the backend has
// no room) means a fast slider drag can't lose its final value.
enum Group : uint32_t {
  kAdsr, kFilter, kBrightness, kTune, kAlgorithm, kFeedback, kGlide, kMono,
  kVibrato, kTremolo, kChorus, kDelay, kReverb, kVolume, kTempo, kArp, kArpLatch, kGroups
};
uint32_t dirty = (1u << kGroups) - 1;  // everything, at startup

// Arpeggiator rates, fastest first: step length in 16ths, and its name.
const float kArpSteps[] = {0.5f, 2.0f / 3.0f, 1.0f, 4.0f / 3.0f, 2.0f, 8.0f / 3.0f, 4.0f};
const char* const kArpRateNames[] = {"1/32", "1/16 T", "1/16", "1/8 T", "1/8", "1/4 T", "1/4"};
const char* const kArpModeNames[] = {"up", "down", "up-down", "random", "as played"};  // wire order

bool send(uint8_t type, uint8_t id, float a = 0, float b = 0, float c = 0, float d = 0) {
  msg::Param p;
  p.id = id;
  p.v[0] = a, p.v[1] = b, p.v[2] = c, p.v[3] = d;
  return backend->setting(type, p);
}

bool push(Group g) {
  const Sound& s = sound;
  const uint8_t S = msg::kSynthParam, F = msg::kFxParam;
  switch (g) {
    case kAdsr:
      return s.adsrOn ? send(S, msg::kSynthAdsr, s.attack, s.decay, s.sustain, s.release)
                      : send(S, msg::kSynthClearAdsr);
    case kFilter: return send(S, msg::kSynthFilter, s.cutoff, s.resonance);
    case kBrightness: return send(S, msg::kSynthBrightness, s.brightness);
    case kTune: return send(S, msg::kSynthTune, s.tune);
    case kAlgorithm: return send(S, msg::kSynthAlgorithm, s.algorithm < 1 ? -1.0f : s.algorithm);
    case kFeedback: return send(S, msg::kSynthFeedback, s.feedback);
    case kGlide: return send(S, msg::kSynthGlide, s.glide);
    case kMono: return send(S, msg::kSynthMono, s.mono ? 1.0f : 0.0f);
    case kVibrato: return send(S, msg::kSynthVibrato, s.lfoRate, s.vibrato);
    case kTremolo: return send(S, msg::kSynthTremolo, s.lfoRate, s.tremolo);
    case kChorus: return send(F, msg::kFxChorus, s.chorusRate, s.chorusDepth);
    case kDelay:
      return s.delaySync ? send(F, msg::kFxDelaySync, s.delayLeft, s.delayRight, s.delayFeedback, s.delayLevel)
                         : send(F, msg::kFxDelay, s.delayTime, s.delayFeedback, s.delayLevel);
    case kReverb: return send(F, msg::kFxReverb, s.reverbSize, s.reverbLevel);
    case kVolume: return send(msg::kEngineGain, 0, s.volume);
    case kTempo: return send(F, msg::kFxTempo, s.tempo);
    case kArp:
      return send(S, msg::kSynthArp, s.arpOn ? s.arpMode : -1.0f, kArpSteps[static_cast<int>(s.arpRate)],
                  s.arpOctaves, s.arpGate);
    case kArpLatch: return send(S, msg::kSynthArpLatch, s.arpLatch ? 1.0f : 0.0f);
    default: return true;
  }
}

void flushSettings() {
  for (uint32_t g = 0; g < kGroups; ++g)
    if ((dirty & (1u << g)) && push(static_cast<Group>(g))) dirty &= ~(1u << g);
}

// ---- Computer keyboard: physical key -> semitone above the octave's C.

int keyToSemitone(unsigned short code) {
  static const unsigned short keys[] = {
      kVK_ANSI_A, kVK_ANSI_W, kVK_ANSI_S, kVK_ANSI_E, kVK_ANSI_D, kVK_ANSI_F,
      kVK_ANSI_T, kVK_ANSI_G, kVK_ANSI_Y, kVK_ANSI_H, kVK_ANSI_U, kVK_ANSI_J,
      kVK_ANSI_K, kVK_ANSI_O, kVK_ANSI_L, kVK_ANSI_P, kVK_ANSI_Semicolon, kVK_ANSI_Quote};
  for (int i = 0; i < static_cast<int>(sizeof keys / sizeof keys[0]); ++i)
    if (keys[i] == code) return i;
  return -1;
}
constexpr int kKeys = 18;

void note(const midi::Event& e) {
  if (!backend->note(e)) std::fprintf(stderr, "note dropped: queue full\n");
}

// Playing state, main thread only.
struct Player {
  int octave = 4;  // C4 = MIDI 60 on the a key
  int velocity = 100;
  int held[kKeys];  // note each key is holding, -1 if none

  Player() {
    for (int& h : held) h = -1;
  }
  void releaseAll() {
    for (int& h : held)
      if (h >= 0) note(midi::Event::noteOff(0, static_cast<uint8_t>(h))), h = -1;
  }
} player;

// ---- Controls: a table of rows, each a slider or a checkbox on one field.

struct Control {
  const char* name;
  Group group;
  float* value = nullptr;  // slider
  float min = 0, max = 1;
  bool log = false;             // logarithmic travel (times, frequencies)
  float step = 0;               // round to this (0: continuous)
  const char* fmt = "%.2f";     // value display
  const char* atMin = nullptr;  // shown instead at the bottom of the travel
  const char* atMax = nullptr;  // and at the top
  bool* flag = nullptr;         // checkbox instead of a slider
  const char* const* names = nullptr;  // readout: names[value] (integer steps)
  Group also = kGroups;         // a second message the control feeds (the LFO rate)
  NSTextField* __strong readout = nil;
};

Control slider(const char* name, Group g, float* v, float min, float max, const char* fmt, bool log = false,
               float step = 0, const char* atMin = nullptr, const char* atMax = nullptr) {
  Control c;
  c.name = name, c.group = g, c.value = v, c.min = min, c.max = max, c.fmt = fmt, c.log = log, c.step = step;
  c.atMin = atMin, c.atMax = atMax;
  return c;
}
Control checkbox(const char* name, Group g, bool* f) {
  Control c;
  c.name = name, c.group = g, c.flag = f;
  return c;
}
Control choice(const char* name, Group g, float* v, const char* const* names, int count) {
  Control c = slider(name, g, v, 0.0f, static_cast<float>(count - 1), "%.0f", false, 1);
  c.names = names;
  return c;
}
Control header(const char* name) {
  Control c;
  c.name = name, c.group = kGroups;
  return c;
}

std::vector<Control> leftColumn, rightColumn;

void buildControls() {
  Sound& s = sound;
  Control lfoRate = slider("rate", kVibrato, &s.lfoRate, 0.1f, 20.0f, "%.2f Hz", true);
  lfoRate.also = kTremolo;
  leftColumn = {
      header("Envelope (carriers)"),
      checkbox("own ADSR (off: the voice's)", kAdsr, &s.adsrOn),
      slider("attack", kAdsr, &s.attack, 0.002f, 4.0f, "%.3f s", true),
      slider("decay", kAdsr, &s.decay, 0.01f, 6.0f, "%.2f s", true),
      slider("sustain", kAdsr, &s.sustain, 0.0f, 1.0f, "%.2f"),
      slider("release", kAdsr, &s.release, 0.01f, 8.0f, "%.2f s", true),
      header("Filter (24 dB/oct low-pass)"),
      slider("cutoff", kFilter, &s.cutoff, 40.0f, 19000.0f, "%.0f Hz", true, 0, nullptr, "off"),
      slider("resonance", kFilter, &s.resonance, 0.0f, 1.0f, "%.2f"),
      header("Tone"),
      slider("brightness", kBrightness, &s.brightness, 0.0f, 1.0f, "%.2f"),
      slider("tune", kTune, &s.tune, -12.0f, 12.0f, "%+.2f st"),
      slider("algorithm", kAlgorithm, &s.algorithm, 0.0f, 32.0f, "%.0f", false, 1, "voice"),
      slider("feedback", kFeedback, &s.feedback, -1.0f, 7.0f, "%.0f", false, 1, "voice"),
      slider("glide", kGlide, &s.glide, 0.0f, 2.0f, "%.2f s/oct", false, 0, "off"),
      checkbox("mono", kMono, &s.mono),
      header("Arpeggiator"),
      checkbox("on (press keys again after switching)", kArp, &s.arpOn),
      checkbox("latch (keeps going after release)", kArpLatch, &s.arpLatch),
      choice("mode", kArp, &s.arpMode, kArpModeNames, 5),
      choice("rate", kArp, &s.arpRate, kArpRateNames, 7),
      slider("octaves", kArp, &s.arpOctaves, 1.0f, 4.0f, "%.0f", false, 1),
      slider("gate", kArp, &s.arpGate, 0.05f, 1.0f, "%.2f"),
      slider("tempo", kTempo, &s.tempo, 40.0f, 240.0f, "%.0f bpm", false, 1),
  };
  rightColumn = {
      header("LFO (vibrato and tremolo share it)"),
      lfoRate,
      slider("vibrato", kVibrato, &s.vibrato, 0.0f, 1.0f, "%.2f", false, 0, "off"),
      slider("tremolo", kTremolo, &s.tremolo, 0.0f, 1.0f, "%.2f", false, 0, "off"),
      header("Chorus"),
      slider("rate", kChorus, &s.chorusRate, 0.05f, 5.0f, "%.2f Hz", true),
      slider("depth", kChorus, &s.chorusDepth, 0.0f, 1.0f, "%.2f", false, 0, "off"),
      header("Delay"),
      checkbox("sync to the arp tempo (off: time)", kDelay, &s.delaySync),
      slider("time", kDelay, &s.delayTime, 0.01f, 1.5f, "%.3f s", true),
      slider("left", kDelay, &s.delayLeft, 1.0f, 16.0f, "%.0f /16", false, 1),
      slider("right", kDelay, &s.delayRight, 1.0f, 16.0f, "%.0f /16", false, 1),
      slider("feedback", kDelay, &s.delayFeedback, 0.0f, 0.95f, "%.2f"),
      slider("level", kDelay, &s.delayLevel, 0.0f, 1.0f, "%.2f", false, 0, "off"),
      header("Reverb"),
      slider("size", kReverb, &s.reverbSize, 0.0f, 1.0f, "%.2f"),
      slider("level", kReverb, &s.reverbLevel, 0.0f, 1.0f, "%.2f", false, 0, "off"),
      header("Output"),
      slider("volume", kVolume, &s.volume, 0.0f, 1.0f, "%.2f"),
  };
}

// Slider travel 0..1 <-> value.
float toValue(const Control& c, double t) {
  float v = c.log ? c.min * std::pow(c.max / c.min, static_cast<float>(t))
                  : c.min + static_cast<float>(t) * (c.max - c.min);
  if (c.step > 0) v = std::round(v / c.step) * c.step;
  return v;
}
double toTravel(const Control& c, float v) {
  return c.log ? std::log(v / c.min) / std::log(c.max / c.min) : (v - c.min) / (c.max - c.min);
}

NSString* readoutText(const Control& c) {
  const float v = *c.value;
  if (c.names) return @(c.names[static_cast<int>(v)]);
  const float eps = (c.max - c.min) * 1e-4f;
  if (c.atMin && v <= c.min + eps) return @(c.atMin);
  if (c.atMax && v >= c.max - eps) return @(c.atMax);
  char buf[32];
  std::snprintf(buf, sizeof buf, c.fmt, v);
  return @(buf);
}

Control* controlForTag(NSInteger tag) {
  // Tags: left column 0.., right column 1000..
  if (tag >= 1000) return &rightColumn[static_cast<size_t>(tag - 1000)];
  return &leftColumn[static_cast<size_t>(tag)];
}

SynthWindowOptions options;

}  // namespace

// ---- The window.

@interface KeyView : NSView
@property(strong) NSTextField* status;
@property(strong) NSTextField* backendStatus;
- (void)refresh;
@end

@implementation KeyView
- (BOOL)acceptsFirstResponder {
  return YES;
}
- (BOOL)isFlipped {
  return YES;  // lay out top-down
}

- (void)refresh {
  self.status.stringValue = [NSString
      stringWithFormat:@"keys:  a w s e d f t g y h u j k o l p ; '   (w e  t y u  o p = black keys)\n"
                        "octave %d (a = C%d)   z/x      velocity %d   c/v      space: all notes off   esc: quit",
                        player.octave, player.octave, player.velocity];
}

- (void)controlChanged:(id)sender {
  Control* c = controlForTag([sender tag]);
  if (c->flag) {
    *c->flag = [(NSButton*)sender state] == NSControlStateValueOn;
  } else {
    *c->value = toValue(*c, [(NSSlider*)sender doubleValue]);
    c->readout.stringValue = readoutText(*c);
  }
  dirty |= 1u << c->group;
  if (c->also != kGroups) dirty |= 1u << c->also;
  flushSettings();
}

- (void)keyDown:(NSEvent*)ev {
  if (ev.modifierFlags & NSEventModifierFlagCommand) {
    [super keyDown:ev];  // Cmd-Q and friends
    return;
  }
  if (ev.isARepeat) return;  // a held key is already sounding
  const unsigned short code = ev.keyCode;
  const int semi = keyToSemitone(code);
  if (semi >= 0) {
    if (player.held[semi] >= 0) return;
    const int n = 12 * (player.octave + 1) + semi;
    if (n > 127) return;
    player.held[semi] = n;
    note(midi::Event::noteOn(0, static_cast<uint8_t>(n), static_cast<uint8_t>(player.velocity)));
    return;
  }
  switch (code) {
    case kVK_ANSI_Z: player.octave = player.octave > 0 ? player.octave - 1 : 0; break;
    case kVK_ANSI_X: player.octave = player.octave < 8 ? player.octave + 1 : 8; break;
    case kVK_ANSI_C: player.velocity = player.velocity > 20 ? player.velocity - 20 : 1; break;
    case kVK_ANSI_V: player.velocity = player.velocity < 107 ? player.velocity + 20 : 127; break;
    case kVK_Space:
      player.releaseAll();
      note(midi::Event::cc(0, 123, 0));  // all notes off (and the arpeggiator's)
      break;
    case kVK_Escape: backend->quit();
    default: return;  // other keys: ignore quietly (no beep)
  }
  [self refresh];
}

- (void)keyUp:(NSEvent*)ev {
  const int semi = keyToSemitone(ev.keyCode);
  if (semi >= 0 && player.held[semi] >= 0) {
    // The note it started, even if the octave changed since.
    note(midi::Event::noteOff(0, static_cast<uint8_t>(player.held[semi])));
    player.held[semi] = -1;
  }
}
@end

@interface AppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property(strong) NSWindow* window;
@property(strong) KeyView* view;
@property(strong) NSTimer* timer;
@property(strong) NSTimer* statusTimer;
@end

@implementation AppDelegate
// Adds one column of controls to `view`, top-down from y. Tags index the column.
- (void)addColumn:(std::vector<Control>&)col x:(CGFloat)x y:(CGFloat)y tagBase:(NSInteger)base view:(KeyView*)view {
  const CGFloat rowH = 24, nameW = 78, sliderW = 170, readW = 86;
  NSFont* small = [NSFont systemFontOfSize:12];
  for (size_t i = 0; i < col.size(); ++i) {
    Control& c = col[i];
    const NSInteger tag = base + static_cast<NSInteger>(i);
    if (c.group == kGroups) {  // header
      y += 6;
      NSTextField* h = [NSTextField labelWithString:@(c.name)];
      h.font = [NSFont boldSystemFontOfSize:12];
      h.frame = NSMakeRect(x, y, nameW + sliderW + readW, rowH - 4);
      [view addSubview:h];
    } else if (c.flag) {
      NSButton* b = [NSButton checkboxWithTitle:@(c.name) target:view action:@selector(controlChanged:)];
      b.font = small;
      b.tag = tag;
      b.state = *c.flag ? NSControlStateValueOn : NSControlStateValueOff;
      b.refusesFirstResponder = YES;  // keep the keys on the keyboard view
      b.frame = NSMakeRect(x + nameW, y, sliderW + readW, rowH - 4);
      [view addSubview:b];
    } else {
      NSTextField* name = [NSTextField labelWithString:@(c.name)];
      name.font = small;
      name.alignment = NSTextAlignmentRight;
      name.frame = NSMakeRect(x, y + 2, nameW - 8, rowH - 6);
      [view addSubview:name];

      NSSlider* sl = [NSSlider sliderWithValue:toTravel(c, *c.value) minValue:0 maxValue:1 target:view
                                        action:@selector(controlChanged:)];
      sl.tag = tag;
      sl.continuous = YES;
      sl.controlSize = NSControlSizeSmall;
      sl.refusesFirstResponder = YES;
      sl.frame = NSMakeRect(x + nameW, y, sliderW, rowH - 4);
      [view addSubview:sl];

      NSTextField* r = [NSTextField labelWithString:readoutText(c)];
      r.font = [NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightRegular];
      r.frame = NSMakeRect(x + nameW + sliderW + 8, y + 2, readW, rowH - 6);
      [view addSubview:r];
      c.readout = r;
    }
    y += rowH;
  }
}

- (void)applicationDidFinishLaunching:(NSNotification*)n {
  buildControls();
  NSRect frame = NSMakeRect(0, 0, 720, 710);
  self.window = [[NSWindow alloc] initWithContentRect:frame
                                            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                      NSWindowStyleMaskMiniaturizable
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  self.window.title = @(options.title);
  self.window.delegate = self;

  KeyView* view = [[KeyView alloc] initWithFrame:frame];
  NSTextField* status = [NSTextField labelWithString:@""];
  status.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
  status.frame = NSMakeRect(20, 12, 680, 34);
  [view addSubview:status];
  view.status = status;
  NSTextField* bs = [NSTextField labelWithString:@""];
  bs.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
  bs.textColor = NSColor.secondaryLabelColor;
  bs.frame = NSMakeRect(20, 48, 680, 16);
  [view addSubview:bs];
  view.backendStatus = bs;
  [view refresh];
  [self addColumn:leftColumn x:16 y:70 tagBase:0 view:view];
  [self addColumn:rightColumn x:366 y:70 tagBase:1000 view:view];
  self.view = view;

  self.window.contentView = view;
  [self.window center];
  [self.window makeKeyAndOrderFront:nil];
  [self.window makeFirstResponder:view];
  if (@available(macOS 14, *)) {
    [NSApp activate];
  } else {
    [NSApp activateIgnoringOtherApps:YES];
  }

  // Retries settings the backend had no room for.
  self.timer = [NSTimer scheduledTimerWithTimeInterval:0.02 repeats:YES block:^(NSTimer*) { flushSettings(); }];
  KeyView* __weak weakView = view;
  self.statusTimer = [NSTimer scheduledTimerWithTimeInterval:0.25
                                                     repeats:YES
                                                       block:^(NSTimer*) {
                                                         weakView.backendStatus.stringValue =
                                                             @(backend->status().c_str());
                                                       }];
}

// Key-ups go to whichever window has focus, so let go of everything here.
- (void)windowDidResignKey:(NSNotification*)n {
  player.releaseAll();
}
- (void)windowWillClose:(NSNotification*)n {
  backend->quit();
}
// Cmd-Q. AppKit's own terminate waits ~10 s before exiting a process
// started from a terminal, so skip it.
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)app {
  backend->quit();
}
@end

void runSynthWindow(SynthWindowBackend& b, const SynthWindowOptions& o) {
  backend = &b;
  options = o;
  sound.volume = o.volume;
  flushSettings();  // the sliders' starting values, before the first note

  @autoreleasepool {
    // Ctrl-C / kill from the terminal: quit at once, on the main thread.
    static dispatch_source_t signals[2];
    const int sigs[2] = {SIGINT, SIGTERM};
    for (int i = 0; i < 2; ++i) {
      std::signal(sigs[i], SIG_IGN);
      signals[i] = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, sigs[i], 0, dispatch_get_main_queue());
      dispatch_source_set_event_handler(signals[i], ^{ backend->quit(); });
      dispatch_resume(signals[i]);
    }

    NSApplication* app = [NSApplication sharedApplication];
    app.activationPolicy = NSApplicationActivationPolicyRegular;  // a plain binary gets a window and focus

    // Minimal menu, so Cmd-Q quits.
    NSMenu* bar = [NSMenu new];
    NSMenuItem* appItem = [NSMenuItem new];
    [bar addItem:appItem];
    NSMenu* appMenu = [NSMenu new];
    [appMenu addItemWithTitle:@"Quit" action:@selector(terminate:) keyEquivalent:@"q"];
    appItem.submenu = appMenu;
    app.mainMenu = bar;

    static AppDelegate* delegate = [AppDelegate new];
    app.delegate = delegate;
    [app run];
  }
  b.quit();
}
