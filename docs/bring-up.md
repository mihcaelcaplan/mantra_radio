# Bring-up

The checklist for the first bench session with both boards: wire them, flash them, then bring the link up one step at a time. Each step says what to run, what a pass looks like, and what to write in the [results table](#results) at the end. Don't skip ahead: each step assumes the one before passed.

You'll need: the Teensy 4.1 with the audio shield and headphones or speakers, an ESP32 dev board, 7 jumper wires (keep them short, under 10 cm), two USB cables, and ideally a scope or logic analyser on SCK, CS and READY.

## Wiring

Both boards run at 3.3 V logic, so no level shifting is needed. The Teensy 4.1's pins are **not** 5 V tolerant: never connect a 5 V pin to a signal.

| Signal | Teensy 4.1 pin | ESP32 pin | Direction | Notes |
|---|---|---|---|---|
| SCK | 27 (SCK1) | 18 | ESP32 → Teensy | |
| MOSI | 26 (MOSI1) | 23 | ESP32 → Teensy | |
| MISO | 1 (MISO1, alternate pin) | 19 | Teensy → ESP32 | Also `Serial1` TX: leave `Serial1` unused |
| CS | 0 (CS1, alternate pin) | 5 | ESP32 → Teensy | Also `Serial1` RX. Pulled up on the Teensy |
| READY | 2 | 4 | Teensy → ESP32 | Pulled down on the ESP32, so it reads low with the Teensy off |
| GND | GND | GND | | Required: the two boards share no ground otherwise |

- Power each board from its own USB cable. Don't connect 3V3 or 5V/VIN between the boards.
- Why these pins and the SPI mode: see [bridge transport](bridge/transport.md#pins).

## Flash order

Flash the Teensy first. With no ESP32 attached it simply waits, with READY high.

- [ ] **Teensy, normal build:** from `teensy/`, run `pio run -e teensy41 -t upload`, then `pio device monitor -e teensy41`. Expect `mantra radio audio engine` and `source: synth`.
- [ ] **Teensy, meter build (step 1 only):** `pio run -e teensy41_meter -t upload`. Same firmware, plus one `meter:` line per second.
- [ ] **Teensy, link-test build (step 3 only):** `pio run -e teensy41_linktest -t upload`. Same firmware, plus one `linktest` line per second while the ESP32 runs the test. Add `-D MANTRA_SPI_MODE=n` (0–3) to a build to change the SPI mode it starts in.
- [ ] **ESP32:** from `esp32/`, run `pio run -e esp32dev -t upload`, then `pio device monitor -e esp32dev`.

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
- [ ] **Bridge idle:** `?` shows `bridge waiting  transfers 0`. On a scope, READY (Teensy pin 2) is high.

Re-flash the normal build (`-e teensy41`) before step 2.

## Step 2: ESP32 alone

Teensy not connected.

- [ ] **Boot log:** the monitor shows the access point line (`AP "mantra radio" up at http://192.168.4.1/`) and `VSPI master: 10000000 Hz, mode 0, SCK 18 MOSI 23 MISO 19 CS 5 READY 4`.
- [ ] **Web page:** join the `mantra radio` Wi-Fi network and open http://192.168.4.1/.
- [ ] **Bridge status line:** once a second, `no peer  xfer/s 0  timeouts …  hold … (dropped …)`. Timeouts and hold drops climb: expected, there's nobody to talk to. No reboots or watchdog messages for a minute.
- [ ] **App size:** note the app size from the build output (the partition question in [open questions](bridge/open-questions.md)).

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

The ESP32 firmware feeds a 440 Hz tone stub into its hold buffer, as a stand-in for Bluetooth audio, and sends `stream.control start` after the handshake.

- [ ] **Handshake:** the ESP32 logs `handshake ok, peer "…"` and its status line starts with `linked`. Teensy `?` shows `bridge linked` and `source stream`.
- [ ] **Sound:** a clean 440 Hz tone, with no clicks, for at least a minute.
- [ ] **ESP32 status line:** `xfer/s` a few hundred (about 345 at one block per transfer), `hold` small and steady, `dropped 0`, `teensy fifo` near 8 820, `underruns 0`.
- [ ] **Teensy `?`:** `fifo` near 8 820, not `(buffering)`; `underruns 0`; `bad 0`, `lost 0`; `fifo full 0`.
- [ ] **Long run, real clocks:** leave it 15 minutes. Record `dropped` and `repeated` (drift corrections) from `?` and divide by the minutes: that's the real clock offset between the two boards' clocks, in frames per minute (44 100 × 60 frames per minute, so 1 frame/min ≈ 0.4 ppm).
- [ ] **CRC errors:** record `bad` from Teensy `?` over the run. Any non-zero rate feeds the "CRC on audio" question.
- [ ] **Volume:** `+`/`-` on the Teensy still work while streaming (codec volume).

## Step 5: synth settings over the bridge

> **Not runnable yet.** The ESP32 side can send settings: `bridge::Master::set()` queues `synth.param`, `fx.param` and `engine.*` messages and delivers them in reliable batches. But nothing on the ESP32 calls it yet: there is no HTTP endpoint and no firmware caller, by the user's decision. This step needs a small caller added before it can run on the bench. Until then, the host sims exercise the same path (`esp32_sim` against `teensy_sim --bridge`; see [Host simulation](host-simulation.md)).

How it will work, once a caller exists:
- The caller (an HTTP handler or a test routine, on another task) calls `Master::set()` with a message type and up to four values. Queue full or an invalid setting returns false.
- `Master` coalesces settings by id (latest value wins), sends them in reliable batches of at most 256 bytes, and re-sends them all after every handshake, so a Teensy reset gets the current sound back.

Checklist, starting from step 4 (tone streaming):

- [ ] **Source switch:** send `engine.source` Synth. The tone stops; Teensy `?` shows `source synth`.
- [ ] **A synth setting:** play notes over USB MIDI, and send `synth.param` filter (for example 1 200 Hz, resonance 0.3). The sound darkens at once. Teensy `?`: `batches` rises by one, `busy 0`, `bad msgs 0`.
- [ ] **An effect:** send `fx.param` reverb (size 0.7, level 0.4). The reverb is audible. Same `?` checks.
- [ ] **Engine gain:** send `engine.gain` 0.5. The level drops by about 6 dB.
- [ ] **Coalescing:** send the filter cutoff 20 times quickly (a knob sweep). The sound ends at the last value sent; `batches` rises by far fewer than 20.
- [ ] **Busy:** send all 16 synth and fx settings at once, twice. With coalescing and batches of at most 256 bytes (about 10 settings), the Teensy's 32-entry settings queue shouldn't fill, so expect `busy 0`. If `busy` does rise, the ESP32 re-sends the latest value of each id: the final sound still matches the last values sent, and `busy` stops rising.
- [ ] **Reset recovery:** press the Teensy's program button (or power-cycle it) while settings are applied. After the re-handshake, the ESP32 re-sends every setting, and the sound comes back as it was.
- [ ] **Back to stream:** send `engine.source` Stream (or `stream.control start`). The tone returns after the 200 ms buffer, and no old effect tail plays.

## Results

Fill this in at the bench. "Answers" links the open question or hardware unknown each result settles.

| Step | Measure | Result | Answers |
|---|---|---|---|
| 1 | Heap free with effects allocated | | [fx memory headroom](../teensy/lib/fx/README.md) |
| 1 | Render time, avg % / max % of the 2.9 ms block (synth + 3 effects) | | CPU budget |
| 1 | Max render time in the block after switching back to synth | | Effect-reset spike (bench note) |
| 2 | ESP32 app size | | [ESP32 app partition](bridge/open-questions.md) |
| 3 | SPI mode that works (0 or 1) | | [SPI mode 0 vs 1](bridge/open-questions.md) |
| 3 | Highest clean SPI clock (1 / 5 / 10 / 20 MHz) | | [SPI clock](bridge/open-questions.md) |
| 3 | Teensy re-arms before the master's 200 µs retry (transfers/s near the bus limit, timeouts 0) | | [Teensy SPI slave driver](bridge/open-questions.md) |
| 3 | Byte 0 of replies correct | | [CS-to-SCK setup time](bridge/transport.md#spi-mode) |
| 3 | Recovery after pulling CS (backstops / strays) | | [Transport contract](bridge/transport.md#transport-contract) on hardware |
| 4 | Drift corrections per minute over 15 min (≈ clock offset) | | Real clock drift ([host simulation](host-simulation.md)) |
| 4 | CRC error rate on audio frames | | [CRC on audio](bridge/open-questions.md) |
| 4 | Underruns over 15 min | | Flow control on hardware |
| 4 | Volume path used (`+`/`-` codec vs `engine.gain`) | | [Master volume](bridge/open-questions.md) |
| 5 | Settings applied, coalescing, Busy and re-send after a Teensy reset (once a caller exists) | | Dispatcher and reliable batches on hardware |

Not answered at this bench: the Bluetooth sample rate and A2DP (phase 2), `fx.order`, USB MIDI out, and the telemetry rate (a design choice, not a measurement).
