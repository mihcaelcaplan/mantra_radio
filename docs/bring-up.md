# Bring-up

The checklist for the first bench session with both boards: wire them, flash them, then bring the link up one step at a time. Each step says what to run, what a pass looks like, and what to write in the [results table](#results) at the end. Don't skip ahead: each step assumes the one before passed.

You'll need: the Teensy 4.1 with the audio shield and headphones or speakers, an ESP32 dev board, 7 jumper wires (keep them short, under 10 cm), two USB cables, and ideally a scope or logic analyser on SCK, CS and READY.

## Wiring

Both boards run at 3.3 V logic, so no level shifting is needed. The Teensy 4.1's pins are **not** 5 V tolerant: never connect a 5 V pin to a signal.

The wiring lives in [`pins.json`](../pins.json) at the repo root. Both firmwares take their pins from it at build time, and the table below is generated from it (`python3 tools/gen_pins.py`):

<!-- pins:begin -->
| Signal | Teensy 4.1 pin | ESP32 pin | Direction |
|---|---|---|---|
| SCK | 27 | 21 | ESP32 → Teensy |
| MOSI | 39 | 23 | ESP32 → Teensy |
| MISO | 26 | 19 | Teensy → ESP32 |
| CS | 38 | 5 | ESP32 → Teensy |
| READY | 25 | 18 | Teensy → ESP32 |
| GND | GND | GND | |
<!-- pins:end -->

- GND is required: the two boards share no ground otherwise.
- CS is pulled up on the Teensy. READY is pulled down on the ESP32, so it reads low with the Teensy off.
- Power each board from its own USB cable. Don't connect 3V3 or 5V/VIN between the boards.
- Why these pins and the SPI mode: see [bridge transport](bridge/transport.md#pins).

## Flash order

Flash the Teensy first. With no ESP32 attached it simply waits, with READY high.

- [ ] **Teensy, normal build:** from `teensy/`, run `pio run -e teensy41 -t upload`, then `pio device monitor -e teensy41`. Expect `mantra radio audio engine` and `source: synth`.
- [ ] **Teensy, meter build (step 1 only):** `pio run -e teensy41_meter -t upload`. Same firmware, plus one `meter:` line per second.
- [ ] **Teensy, link-test build (step 3 only):** `pio run -e teensy41_linktest -t upload`. Same firmware, plus one `linktest` line per second while the ESP32 runs the test. Add `-D MANTRA_SPI_MODE=n` (0–3) to a build to change the SPI mode it starts in.
- [ ] **ESP32:** from `esp32/`, run `pio run -e esp32dev -t upload`, then `pio device monitor -e esp32dev`. This is the normal build: Bluetooth A2DP sink, Wi-Fi, example HTTP endpoints and the bridge, in a 3 MB app partition (`esp32/partitions.csv`).
- [ ] **ESP32, tone build (step 4):** `pio run -e esp32dev_tone -t upload`. A 440 Hz tone instead of Bluetooth audio, for bench audio without a phone.

Teensy serial keys (type them in the monitor): `t` tone, `f` synth, `s` stream, `0` silence, `+`/`-` volume, `?` stats, `m` next SPI mode (0 → 1 → 2 → 3, live).

About 2 s after boot, once USB serial is up, the Teensy prints one summary line:

```
boot: cpu X% of a 2901 us block (max), audio blocks N, heap free N, effects ok, spi mode 0, bridge waiting
```

## Step 1: Teensy alone

ESP32 not connected (or not powered).

- [ ] **Effects allocated:** the `boot:` line says `effects ok`, and there is **no** `ERROR: effects off, their buffers didn't fit in the heap (N B free)` line. Record `heap free` from the `boot:` line.
- [ ] **Tone out:** press `t`. A steady 440 Hz tone in the headphones. Press `+`/`-` and hear the level change.
- [ ] **Synth out:** press `f`, then play notes over USB MIDI (keyboard or DAW; the Teensy shows up as a MIDI device). Try CC 91 (reverb), 93 (chorus) and 94 (delay) and hear each effect.
- [ ] **Meter (meter build):** with the synth playing a chord and all three effects on, read the `meter:` line, e.g. `meter: render min … avg … max … us = avg …% max …% of 2901 us … heap free …`. Record avg % and max %. Pass: max under about 70% of the block.
- [ ] **Effect reset spike:** switch to tone (`t`) for a second, then back to synth (`f`) while playing. Record the `max` us of the next `meter:` line: the effect buffers are cleared in that block.
- [ ] **Bridge idle:** `?` shows `bridge waiting  transfers 0`. On a scope, READY (Teensy pin 25) is high.

Re-flash the normal build (`-e teensy41`) before step 2.

## Step 2: ESP32 alone

Teensy not connected. Normal build (`-e esp32dev`).

- [ ] **Boot log:** the monitor shows the access point line (`AP "mantra radio xxxxxx" up at http://192.168.4.1/`, where `xxxxxx` is the last three bytes of the unit's AP MAC, so units can be told apart) and `VSPI master: 10000000 Hz, mode 0, SCK 21 MOSI 23 MISO 19 CS 5 READY 18` (the pins from `pins.json`).
- [ ] **Web page:** join the `mantra radio xxxxxx` Wi-Fi network and open http://192.168.4.1/.
- [ ] **Status page:** open http://192.168.4.1/status. Expect `link: down`, with `transfers` and `timeouts` lines.
- [ ] **Bluetooth:** on a phone, `mantra radio` shows up as an audio device and pairs (just-works, no PIN; an older phone that asks for a PIN gets `0000`). `/status` shows `bluetooth: connected`. Play something: `bluetooth: connected, streaming  44100 Hz`. A 48 kHz source is logged as unsupported and its audio dropped.
- [ ] **Bridge status line:** once a second, `no peer  xfer/s 0  timeouts …  hold … (dropped …)`. Timeouts and hold drops climb: expected, there's nobody to talk to. No reboots or watchdog messages for a minute.
- [ ] **App size:** note the app size from the build output, against the 3 MB app partition.
- [ ] **Free heap:** with Wi-Fi, Bluetooth and the bridge all running, note the ESP32's free heap at boot (the IDF boot log, or `heap_caps_get_free_size` if it's added to the status line). Bluedroid, the Wi-Fi AP and the 32 KB hold buffer all come out of internal DRAM.

## Step 3: link test

The link test is a separate ESP32 firmware that runs no audio. It sweeps the SPI clock 1 → 5 → 10 → 20 MHz, 3 s per step, then repeats, and prints one line per step.

- [ ] **Flash the link test:** the Teensy gets `pio run -e teensy41_linktest -t upload` (the normal build answers the test too, but prints its counters only on `?`). Then, from `esp32/`, run `pio run -e esp32dev_linktest -t upload` and `pio device monitor -e esp32dev_linktest`. Keep a monitor open on each board. The ESP32 boot log says `link test build: no audio, sweeping the SPI clock (mode 0)`.
- [ ] **Scope check:** READY falls when CS falls and rises again before the next transfer. CS stays low for the whole 1024-byte transfer (about 0.82 ms at 10 MHz).
- [ ] **Mode 0 sweep:** read one line per clock, for example:

  ```
  linktest 10 MHz mode 0: PASS  sent 3600 | teensy ok 3599 crc 0 pattern 0 missed 0 dup 0 | esp32 ok 3599 crc 0 pattern 0 missed 0 dup 0
  ```

  PASS means `crc`, `pattern` and `missed` are 0 on both sides, and both `ok` counts are at least 95% of `sent` (the reply lag and the step edges cost a frame or two). `dup` is reported but not judged: a backstop re-send repeats a counter. `teensy no report` means nothing came back: check wiring and READY. A trailing `(READY timeouts)` means the Teensy didn't re-arm in time at that clock. A CRC error also counts as one `missed` frame (the next good counter jumps). Record PASS or FAIL for each clock. The Teensy prints its side once a second:

  ```
  linktest running: ok N  crc N  pattern N  missed N  dup N  last N  |  spi mode 0  transfers N (short N)  backstops N  strays N
  ```

  On the Teensy, `ok` keeps rising and `crc`, `pattern` and `missed` stay at 0. `?` also prints this line in any build once a test has run.
- [ ] **Mode 1, only if mode 0 fails** (every step fails with CRC errors from the first byte): flash `pio run -e esp32dev_linktest_mode1 -t upload` on the ESP32, and on the Teensy press `m` once. Expect `spi mode 1 (CPOL 0, CPHA 1); set the ESP32 to match`. If it says `spi mode unchanged: a transfer was in progress, try again`, press `m` again. The two ends must always match. Repeat the sweep.
- [ ] **Pick the clock:** the highest clock that passes in the working mode, with margin (one step down if it's the top). Then set `EspSpiMaster::kClockHz` and `kMode` in `esp32/src/esp_spi_master.h` for the normal firmware, which is fixed at 10 MHz, mode 0 until then. If the mode is 1, also build the Teensy with `-D MANTRA_SPI_MODE=1`.
- [ ] **If byte 0 is wrong:** suspect CPHA and CS-to-SCK setup time; see [SPI mode](bridge/transport.md#spi-mode).
- [ ] **Unplug test:** pull the CS wire for a second mid-test and put it back. Teensy `?` shows a backstop or stray, and the next lines pass again.
- [ ] **Back to normal:** flash the normal firmware on both boards (`pio run -e teensy41 -t upload`, `pio run -e esp32dev -t upload`).

## Step 4: tone over the bridge

Flash the tone build on the ESP32 (`pio run -e esp32dev_tone -t upload`): it feeds a 440 Hz tone into its hold buffer, as a stand-in for Bluetooth audio, and sends `stream.control start` after the handshake.

- [ ] **Handshake:** the ESP32 logs `handshake ok, peer "…"` and its status line starts with `linked`. Teensy `?` shows `bridge linked` and `source stream`.
- [ ] **Sound:** a clean 440 Hz tone, with no clicks, for at least a minute.
- [ ] **ESP32 status line:** `xfer/s` a few hundred (about 345 at one block per transfer), `hold` small and steady, `dropped 0`, `teensy fifo` near 8 820, `underruns 0`.
- [ ] **Teensy `?`:** `fifo` near 8 820, not `(buffering)`; `underruns 0`; `bad 0`, `lost 0`; `fifo full 0`.
- [ ] **Long run, real clocks:** leave it 15 minutes. Record `dropped` and `repeated` (drift corrections) from `?` and divide by the minutes: that's the real clock offset between the two boards' clocks, in frames per minute (44 100 × 60 frames per minute, so 1 frame/min ≈ 0.4 ppm).
- [ ] **CRC errors:** record `bad` from Teensy `?` over the run. Any non-zero rate feeds the "CRC on audio" question.
- [ ] **Volume:** `+`/`-` on the Teensy still work while streaming (codec volume).
- [ ] **Phone audio (normal build):** flash `pio run -e esp32dev -t upload`, connect a phone over Bluetooth and play music at 44.1 kHz. It plays on the Teensy. Run the same ESP32 and Teensy checks as above, plus `/status`. Bursty Bluetooth arrival shows up as `hold` swinging; `dropped` and `underruns` should stay at 0. Then load the Wi-Fi side (refresh `/status` a few times a second from a laptop) and listen: Wi-Fi and Bluetooth Classic share the ESP32's radio, so stutter here points at coexistence, not the bridge. The ESP32 log's `a2dp:` line shows `ring overflow` if the bridge task fell behind.

## Step 5: synth settings over the bridge

Settings go from a browser or `curl`, on the ESP32's `mantra radio xxxxxx` Wi-Fi network, through **example HTTP endpoints**. They're for the bench and labelled as examples in the code; they are not the final control API. Behind them, `bridge::Master::set()` coalesces settings by id (latest value wins), sends them in reliable batches of at most 256 bytes, and re-sends all of them after every handshake. The host sims exercise the same path without hardware: `esp32_sim --set NAME=V1,V2` against `teensy_sim --bridge` (see [Host simulation](host-simulation.md)).

**The endpoints** (all `GET`, replies in plain text):

| URL | Does |
|---|---|
| http://192.168.4.1/set | Help: `usage: /set?param=NAME&v=V1,V2,...`, then one line per setting with its values |
| `http://192.168.4.1/set?param=NAME&v=V1,V2,...` | Queues one setting. Commas may be literal or `%2C` |
| http://192.168.4.1/status | Link and settings state (below) |

Setting names (values as in [messages](bridge/messages.md)):
- **Synth:** `adsr`, `clearadsr` (no `v`), `filter`, `brightness`, `vibrato`, `tremolo`, `glide`, `mono`, `tune`, `algorithm`, `feedback`.
- **Effects:** `chorus`, `delay`, `delaysync`, `tempo`, `reverb`.
- **Engine:** `source` (`silence`, `tone`, `synth` or `stream`, or 0–3), `gain`, `tone`.

Replies to `/set`:
- **200:** `queued filter 1200,0.3 (link up; 3 acked so far)`, or `(link down: sent after the handshake; …)` if the link is down.
- **400:** `filter: wrong number of values (see /set)`. Other reasons: `unknown setting`, `not a number`, `values are comma-separated numbers`, `too many values`, `source is silence|tone|synth|stream`.
- **503:** `settings queue full, try again`, or `bridge not running (link test build?)`.

`/status` looks like this (the `teensy` line appears once `engine.stats` has arrived, the `bluetooth` line in A2DP builds):

```
link: up
transfers N  timeouts N  bad replies N
hold N frames  dropped N
settings acked N  pending N
teensy fifo N  underruns N  drift -N/+N  cpu N.N%
bluetooth: connected, streaming  44100 Hz
```

**Pass for every setting below:** within a second, `settings acked` goes up and `pending` returns to 0 on `/status`, Teensy `?` shows `busy 0` and `bad msgs 0`, and the sound changes.

Checklist, starting from step 4 (streaming):

- [ ] **Source switch:** http://192.168.4.1/set?param=source&v=synth. The stream stops; Teensy `?` shows `source synth`.
- [ ] **A synth setting:** play notes over USB MIDI, then http://192.168.4.1/set?param=filter&v=1200,0.3. The sound darkens at once.
- [ ] **Envelope:** http://192.168.4.1/set?param=adsr&v=0.01,0.3,0.6,0.8. Notes get a fast attack and a long release.
- [ ] **An effect:** http://192.168.4.1/set?param=reverb&v=0.7,0.25. The reverb is audible.
- [ ] **Engine gain:** http://192.168.4.1/set?param=gain&v=0.5. The level drops by about 6 dB.
- [ ] **Bad input:** http://192.168.4.1/set?param=filter&v=1200 returns 400 `filter: wrong number of values (see /set)`; nothing changes on the Teensy.
- [ ] **Coalescing:** send the filter cutoff 20 times quickly (for example a `curl` loop over 200 to 4 000 Hz). The sound ends at the last value; Teensy `batches` rises by far fewer than 20.
- [ ] **Busy:** send all 16 synth and fx settings at once, twice. With coalescing and batches of at most 256 bytes (about 10 settings), the Teensy's 32-entry settings queue shouldn't fill, so expect `busy 0`. If `busy` does rise, the ESP32 re-sends the latest value of each id: the final sound still matches the last values sent, and `busy` stops rising.
- [ ] **Reset recovery:** press the Teensy's program button (or power-cycle it) while settings are applied. After the re-handshake (`/status` shows `link: up` again), the ESP32 re-sends every setting and the sound comes back as it was.
- [ ] **Back to stream:** http://192.168.4.1/set?param=source&v=stream. The stream returns after the 200 ms buffer, and no old effect tail plays.

## Results

Fill this in at the bench. "Answers" links the open question or hardware unknown each result settles.

| Step | Measure | Result | Answers |
|---|---|---|---|
| 1 | Heap free with effects allocated | | [fx memory headroom](../teensy/lib/fx/README.md) |
| 1 | Render time, avg % / max % of the 2.9 ms block (synth + 3 effects) | | CPU budget |
| 1 | Max render time in the block after switching back to synth | | Effect-reset spike (bench note) |
| 2 | ESP32 app size (of the 3 MB app partition) | | App partition headroom |
| 2 | Phone pairs, streams at 44.1 kHz | | A2DP sink on hardware |
| 2 | ESP32 free heap with Wi-Fi + Bluetooth + bridge | | Internal DRAM headroom |
| 3 | SPI mode that works (0 or 1) | | [SPI mode 0 vs 1](bridge/open-questions.md) |
| 3 | Highest clean SPI clock (1 / 5 / 10 / 20 MHz) | | [SPI clock](bridge/open-questions.md) |
| 3 | Teensy re-arms before the master's 200 µs retry (transfers/s near the bus limit, timeouts 0) | | [Teensy SPI slave driver](bridge/open-questions.md) |
| 3 | Byte 0 of replies correct | | [CS-to-SCK setup time](bridge/transport.md#spi-mode) |
| 3 | Recovery after pulling CS (backstops / strays) | | [Transport contract](bridge/transport.md#transport-contract) on hardware |
| 4 | Drift corrections per minute over 15 min (≈ clock offset) | | Real clock drift ([host simulation](host-simulation.md)) |
| 4 | CRC error rate on audio frames | | [CRC on audio](bridge/open-questions.md) |
| 4 | Underruns over 15 min | | Flow control on hardware |
| 4 | Volume path used (`+`/`-` codec vs `engine.gain`) | | [Master volume](bridge/open-questions.md) |
| 4 | Phone audio over Bluetooth: hold swing, drops, underruns | | Bursty A2DP arrival on hardware |
| 4 | Phone audio with Wi-Fi traffic: stutter or ring overflow | | Wi-Fi / Bluetooth coexistence |
| 5 | Settings applied, coalescing, Busy and re-send after a Teensy reset | | Dispatcher and reliable batches on hardware |

Not answered at this bench: 48 kHz Bluetooth sources (dropped for now), `fx.order`, USB MIDI out, and the telemetry rate (a design choice, not a measurement).
