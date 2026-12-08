# Host simulation

Plan: run both firmwares, and the SPI bridge between them, as normal programs on a laptop. No emulators.

- **Today:** the Teensy side runs on host. `make -C teensy/host test` runs the engine, effects and synth tests; `teensy_sim` plays the engine through ffplay (see "Running the Teensy sim"). The bridge core has its own tests: `make -C shared/bridge test`.
- **ESP32 on host:** `esp32/host` has `esp32_sim` (the bridge master, with WAV or sine audio arriving smoothly or in bursts) and `dummy_peer` (a stand-in Teensy running the real engine), connected by the bridge's socket transport. `make -C esp32/host check` runs both; `make -C esp32/host run BURST=60` shows bursty arrival.
- **Both sides on host:** `teensy_sim --bridge` runs the real Teensy dispatcher, so `esp32_sim` can talk to it instead of `dummy_peer` (see "ESP32 sim against teensy_sim" below).
- **Next:** the real SPI link on the bench.
- **Where to go next:** the [bridge overview](bridge.md) for the link itself, and [bridge transport](bridge/transport.md) for the `Transport` interfaces and the loopback and socket implementations.

## Why

- No emulator runs the Teensy 4.1 well, and none model the SGTL5000 audio shield.
- Both firmwares are plain C++. Only a few small layers depend on the hardware.
- Turnaround is fast. Debuggers, sanitizers and unit tests all work as usual.

## Shape

```
 esp32 firmware                          teensy firmware
 ┌──────────────┐                        ┌──────────────┐
 │ app logic    │                        │ audio engine │
 │   bridge  ───┼──── Transport ─────────┼─── bridge    │
 └──────────────┘                        └──────────────┘
   on hardware: SPI master                 on hardware: SPI slave
   on host:     socket / in-memory queue   on host:     socket / in-memory queue
```

- **Bridge:** framing, message types, CRC and flow control in plain C++, shared by both sides. It talks only to a small `Transport` interface.
- **Transport:** one version backed by real SPI, one backed by a socket or in-memory queue. See [bridge transport](bridge/transport.md).
- **ESP32 on host:** a WAV file stands in for Bluetooth audio. Real sockets run the web server.
- **Teensy on host:** the audio engine (`teensy/lib/engine`) is plain C++ and doesn't use the Teensy Audio library, so it runs unchanged. On the board, a small `AudioStream` node in `teensy/src/main.cpp` calls it from the audio interrupt. On host, `teensy/host/main.cpp` calls it on a simulated I2S clock (see below).

## Audio out: cut at I2S

On the board, the Teensy sends audio to the SGTL5000 codec over I2S, and sets volume and similar controls over I2C. The simulator cuts the signal at the same place:

- **I2S output:** a host version of `AudioOutputI2S` writes the exact frames the codec would get to stdout or a pipe: raw PCM, 16-bit signed little-endian, stereo interleaved, 44.1 kHz, in 128-sample blocks. Everything upstream of I2S is the real code.
- **I2C control:** a stub `AudioControlSGTL5000` logs calls like `volume()` and applies the gain in software.
- **Player:** any raw-PCM player will do, for example:

  ```sh
  ./teensy_sim | ffplay -f s16le -ar 44100 -ch_layout stereo -nodisp -
  # or: ./teensy_sim | play -t raw -r 44100 -e signed -b 16 -c 2 -
  ```

  Add `| tee out.raw` before the player to keep a recording for tests.

## Running the Teensy sim

```sh
make -C teensy/host test        # engine unit tests (ASan + UBSan)
make -C teensy/host run         # 440 Hz tone through ffplay
teensy/host/build/teensy_sim --in song.wav --ppm 200 \
  | ffplay -f s16le -ar 44100 -ch_layout stereo -nodisp -
```

| Option        | Meaning                                                          |
|---------------|------------------------------------------------------------------|
| `--in FILE`   | Stream source: WAV or raw PCM (s16le, stereo, 44.1 kHz) stands in for the bridge |
| `--bridge PATH` | Be the Teensy end of the bridge on a Unix socket, running the real dispatcher (`teensy/lib/bridge_slave`). The ESP32 sim then drives source, audio and MIDI. Not with `--in` or `--fast`. |
| `--source NAME` | Starting source with `--bridge`: `synth` (default), `stream`, `tone` or `silence`. The ESP32 can change it. |
| `--virtual` | With `--bridge`: run on the master's `sim.clock` (`esp32_sim --virtual`) instead of the wall clock, and exit when it disconnects. The result then doesn't depend on machine load. |
| `--ppm N`     | Run the producer clock N ppm fast (or slow, if negative)        |
| `--tone HZ`   | Tone frequency when there's no `--in` (default 440)             |
| `--volume V`  | Stub codec volume, 0..1 (default 0.5)                           |
| `--seconds S` | Stop after S seconds                                            |
| `--fast`      | Don't pace output in real time, for tests and recordings        |

Stats print to stderr at exit: underruns, frames dropped or repeated for drift, and frames the fifo couldn't fit.

## Playing the synth live (macOS)

`teensy_live` plays the Teensy's synth on the Mac's speakers, from the computer keyboard or any MIDI device. It opens a window with a slider for every sound setting: envelope, filter, tone, LFO, chorus, delay, reverb and the arpeggiator. The ESP32 and the bridge are not involved.

```sh
make -C teensy/host live        # or: teensy/host/build/teensy_live --volume 0.3
```

- **Audio out:** a CoreAudio callback stands in for the I2S interrupt. It calls `Engine::render()` in 128-frame blocks, as `AudioEngineNode::update()` does on the board.
- **MIDI in:** CoreMIDI (every source, hot-plugged) and the keyboard post into `SynthSource` from the main loop, as `usbMIDI` does in the board's `loop()`.
- **Settings:** the sliders send `synth.param`, `fx.param` and `engine.gain` values. `teensy_live` applies them with `applyParam()`, the dispatcher's own translation (`lib/bridge_slave`), so they set exactly what the bridge would.
- **Keys** (with the window focused, by position, so any keyboard layout works): `a w s e d f t g y h u j k o l p ; '` play C to F, `z`/`x` change octave, `c`/`v` change velocity, space releases all notes. Esc, Cmd-Q, closing the window or Ctrl-C in the terminal quits. Notes hold exactly as long as the key does.
- **Code:** the window is `teensy/host/synth_window.mm`, shared with `esp32_live` below; `teensy/host/live.mm` is the Teensy side.

### Through the bridge

The same window as the ESP32, playing the Teensy over the bridge protocol:

```sh
make -C esp32/host live
# or by hand, Teensy side first:
teensy/host/build/teensy_live --bridge /tmp/mr.sock &
esp32/host/build/esp32_live --sock /tmp/mr.sock
```

- **`teensy_live --bridge PATH`:** no window. The real dispatcher (`lib/bridge_slave`) runs in a `loop()` on the main thread, CoreAudio renders, and a mutex stands in for `AudioNoInterrupts()` around the engine setters. CoreMIDI still posts directly into `SynthSource`, as USB MIDI does on the board.
- **`esp32_live`:** the window, feeding `bridge::Master` (`sendMidi()` for keys, `set()` for sliders), which runs on its own thread, as the firmware's bridge task does. It sets `engine.source` to synth, since there is no audio stream. Its status line shows the link, the settings and MIDI acked, and drops.
- **What it exercises:** framing, CRC, the handshake, reliable batches with acks and resends, Busy handling, and the dispatcher, all at real-time speed. Notes typically arrive within a transfer or two.
- **What it doesn't:** on the real hardware a MIDI keyboard plugs into the Teensy's USB, not the ESP32. Notes over the bridge here stand in for the ESP32's own generative MIDI (phase 2). The sliders take the path the phone or web settings will take.
- **Restarts:** `esp32_live` waits for the Teensy side and reconnects if it restarts; a restarted Teensy gets every setting again (`errors.md`: peer reset).

### In a browser: the ESP32's synth page

The same window as a web page, served by the ESP32 at `http://192.168.4.1/synth` (join its "mantra radio xxxxxx" Wi-Fi). It works from a phone too: the page has a touch piano alongside the computer-keyboard keys.

```sh
make -C esp32/host web          # teensy_live --bridge + web_live; open http://localhost:8080/synth
```

- **Page:** `esp32/src/web/synth.html`, embedded in the firmware. Same sliders, ranges and values as `synth_window.mm`, plus a `source` choice (it starts on synth, as `esp32_live` does; `stream` goes back to Bluetooth). Opening the page sends every setting once.
- **Link:** a WebSocket at `/synth/ws`, one text command per frame: `set NAME V1,V2,..` (the names `/set` takes, `bridge/settings_text.h`), `on NOTE VEL`, `off NOTE`, `cc NUM VAL`, and `?` for the status line. `esp32/src/web_synth_cmd.cpp` handles them on the httpd task, the single producer for `Master::set()` and `sendMidi()`.
- **`web_live`:** a small HTTP + WebSocket server standing in for `esp_http_server`, running that same command handler against the real `Master`. It reads the page from disk on every request, so edits show on reload. `--any` listens on every interface, to try the page from a phone.
- **Firmware config:** the page needs `CONFIG_HTTPD_WS_SUPPORT` (in `sdkconfig.defaults`). An older generated `sdkconfig.esp32dev` doesn't have it: delete it and rebuild.

## ESP32 sim against teensy_sim

The two firmwares' host builds, talking the bridge protocol over a Unix socket. Start the Teensy end first; it listens, and `esp32_sim` connects:

```sh
make -C teensy/host && make -C esp32/host
teensy/host/build/teensy_sim --bridge /tmp/mr.sock --source stream \
  | ffplay -f s16le -ar 44100 -ch_layout stereo -nodisp - &
esp32/host/build/esp32_sim --sock /tmp/mr.sock --burst 60 --seconds 10
```

- `--source stream` stands in for `stream.control start` until `esp32_sim` sends it.
- `esp32_sim` prints per-second telemetry from the Teensy's `engine.stats` (fifo fill, underruns, drift corrections). `teensy_sim` prints the dispatcher's counters at exit: transfers, bad and lost frames, handshakes, batches, audio pushed, Busy.
- Both run in real time by default. For a result that doesn't depend on machine load, add `--virtual` to both (`teensy_sim --bridge PATH --virtual`, `esp32_sim --virtual`), or use `make -C esp32/host check`.

## Rules

- Keep hardware calls behind thin interfaces. Keep logic free of `#ifdef`s.
- The bridge code never includes `SPI.h` or anything Arduino-specific.
- Clock drift is a minor concern. The SPI link is much faster than audio rate, so the Teensy can pull blocks whenever its I2S output needs them. That leaves only the small mismatch between the phone's Bluetooth clock and the Teensy's I2S clock: tens of ppm, a couple of samples per second. A buffer of a few hundred ms plus an occasional dropped or repeated sample covers it. No resampler needed. The simulator can add a fixed ppm offset to check this.

## Still needs real hardware

- Teensy SPI slave timing, DMA and chip-select edges
- Real clock drift
- Wiring and signal integrity
