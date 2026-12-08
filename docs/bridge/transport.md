# Bridge: transport

How bytes move between the ESP32 and the Teensy: fixed-size SPI transfers, the READY line, the transport interfaces and their implementations, and the pins. Part of the [bridge spec](../bridge.md).

## Shape

```
 ESP32 (SPI master)                                 Teensy 4.1 (SPI slave)
 ┌───────────────────┐   SCK, MOSI, MISO, CS   ┌───────────────────┐
 │ bridge::Master    │────────────────────────▶│ bridge::Slave     │
 │  └ MasterTransport│◀──────── READY ─────────│  └ SlaveTransport │
 └───────────────────┘                         └───────────────────┘
```

- **Fixed-size, full-duplex transfers:** every transfer moves exactly `kTransferSize` = 1024 bytes each way. Each holds one frame per direction, starting at byte 0 and zero-padded after the CRC (see [Framing](framing.md)).
- **The ESP32 starts every transfer:** it's the master. The Teensy can't initiate a transfer, so it answers whatever arrives.
- **READY (Teensy → ESP32, active high):** the Teensy has armed a fresh reply and can take one transfer. The rules are the transport contract below.
  - **Master side:** the master starts a transfer only while READY is high, and must see READY go low and high again before the next one.
- **The slave's reply lags by one transfer:** `loop()` builds the reply after decoding transfer *k*, so it goes out in transfer *k+1*.
- **Teensy side:**
  - Interrupts only move READY and flag that a transfer finished.
  - `loop()` decodes and dispatches. So audio, MIDI and settings all enter the engine from the main loop (see [Teensy dispatcher](teensy-dispatcher.md)).

## Transport contract

The contract is stated once, in [`shared/bridge/src/bridge/transport.h`](../../shared/bridge/src/bridge/transport.h). In summary:

1. **READY up and down:** READY goes high only in `SlaveTransport::arm()`, after the reply is set up for DMA. It goes low when CS falls, at the start of a transfer.
2. **Every transfer completes an RX:** when CS rises, the next `poll()` returns what the master sent, even if it's short, truncated or garbage (zero-filled). It fails decode, is counted, and the dispatcher re-arms as usual. `poll()` never silently loses a transfer.
3. **Backstop:** if READY has been low for `kRearmBackstopMs` (20 ms) with no RX for `poll()` to return (a transfer the hardware missed entirely), the `SlaveTransport` itself re-raises READY with the last armed reply. That's safe because the master dedupes reliable batches by `rseq` (see [Reliable delivery](reliability.md)).
4. **The reply is fixed at `arm()`:** it's set before the slave sees the master's frame, so the one-transfer lag holds.

With these rules, the dispatcher's "poll, then arm" loop can't stall.

## Interfaces

Two small interfaces, one per role, in `shared/bridge/src/bridge/transport.h`. Everything above them (framing, CRC, messages, flow control) is plain C++ shared by both firmwares and the host build.

```cpp
namespace bridge {

// ESP32 side.
class MasterTransport {
 public:
  virtual ~MasterTransport() = default;
  // One full-duplex transfer of kTransferSize bytes each way. Waits for
  // READY first. False on timeout (READY never came); rx is then undefined.
  virtual bool transfer(const uint8_t* tx, uint8_t* rx, uint32_t timeoutMs) = 0;
};

constexpr uint32_t kRearmBackstopMs = 20;

// Teensy side. Neither call blocks.
class SlaveTransport {
 public:
  virtual ~SlaveTransport() = default;
  // Copy the reply for the next transfer, set up DMA with it, raise READY.
  // The only place READY goes high.
  virtual void arm(const uint8_t* tx) = 0;
  // If a transfer has completed since the last call, copy what the master
  // sent into rx (kTransferSize bytes, zero-filled if short) and return
  // true. Also runs the READY backstop (rule 3).
  virtual bool poll(uint8_t* rx) = 0;
};

}  // namespace bridge
```

## Implementations

| Implementation | Master | Slave |
|---|---|---|
| **SPI (hardware)** | `esp32/src/esp_spi_master.{h,cpp}`: VSPI (`SPI3_HOST`), `spi_bus_initialize(..., SPI_DMA_CH_AUTO)`, 10 MHz, mode 0, pins from [`pins.json`](#pins), CS driven per transfer by the driver, `spi_device_polling_transmit` with DMA-capable copies of the 1024-byte buffers. READY (pull-down, rising-edge interrupt to a binary semaphore): before each transfer, clear old edges, go if READY is high, else wait for the edge up to the timeout (5 ms in the firmware). | `teensy/src/spi_slave.{h,cpp}`: LPSPI3 slave with RX and TX DMA. `arm()` copies the reply, starts DMA and raises READY. CS edges come from LPSPI3's own interrupts, not a GPIO interrupt (the GPIO block can't see the CS pad while LPSPI3 owns it): WCF (CS fell) lowers READY, FCF (CS rose) marks the RX buffer complete. |
| **Loopback (host, tests)** | `LoopbackLink` owns both ends. `transfer()` swaps buffers in the calling thread: deterministic, no timing. It fails like a timeout if the slave hasn't armed. | Same object. Hooks can corrupt bytes or drop transfers. A dropped transfer reaches the slave as zeros, never as nothing, so `poll()` always has an RX. |
| **Socket (host, two processes)** | Unix domain socket. Write 1024 bytes, read 1024 bytes back. | Answers each 1024-byte read with the armed reply. READY is a 1-byte token (`0x52`) sent by `arm()`. The same contract applies, including the backstop. The lockstep keeps the one-transfer lag of real SPI. Code: `shared/bridge/host/socket_transport.*` (`SocketMaster`, `SocketSlave`). |

### The master above the transport

The ESP32 side of the protocol is `bridge::Master` (`shared/bridge/src/bridge/master.{h,cpp}`): hold buffer (caller storage), packing, credit (stale replies ignored), handshake, version mismatch / `link.error` 1, the 500 ms re-handshake, peer reset, and one reliable batch (`stream.control start` after every handshake). It has no clock or I/O of its own: the caller passes `now` to `poll()` and supplies the `MasterTransport`. The firmware (`esp32/src/bridge_task.cpp`) and the host sim (`esp32/host/esp32_sim.cpp`) both run it; unit tests are in `shared/bridge/test/master_test.cpp`.

On the ESP32, a FreeRTOS task on core 1 calls `Master::poll(esp_timer time)` and sleeps 1 ms when idle (`CONFIG_FREERTOS_HZ=1000` in `esp32/sdkconfig.defaults`). Until A2DP exists (phase 2), a 440 Hz tone stub feeds the hold buffer in real time.

**Host pair today:** `esp32/host` runs `esp32_sim` (master: WAV or sine as A2DP, smooth or bursty, hold buffer, credit) against `dummy_peer` (slave: the real `Engine` on a simulated I2S clock) over `SocketMaster`/`SocketSlave`. `teensy_sim --bridge` will replace `dummy_peer` once it exists. See [Host simulation](../host-simulation.md).

## Pins

Set in [`pins.json`](../../pins.json) at the repo root. Both PlatformIO projects run `tools/pio_gen_pins.py` before every build, which turns it into `src/bridge_pins.h` for each firmware and stops the build if the wiring can't work. Run `python3 tools/gen_pins.py` to refresh this table and the one in [Bring-up](../bring-up.md).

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

- **Why `SPI1` (LPSPI3):** the audio shield's SD slot already sits on `SPI` pins 10–13.
- **Teensy pins are fixed by the hardware:** SCK must be 27 and CS 0 or 38. One data line must be on 26 (the SOUT pad) and the other on 1 or 39 (the SIN pad). `CFGR1.PINCFG` picks which pad is the input, and the generator works it out from which of MOSI and MISO is on 26. READY can be any free pin. The generator rejects anything else, and audio shield pins.
- **ESP32 pins are free:** the GPIO matrix routes VSPI to any GPIO, except 34–39 (inputs only) for the outputs. Pins other than VSPI's own (SCK 18, MOSI 23, MISO 19, CS 5) cap the full-duplex clock at 26.67 MHz. `BRIDGE_PINS_IOMUX` in the generated header says which case applies.
- **Voltage:** both boards run at 3.3 V, so no level shifting is needed.

### SPI mode

SPI mode: 0 (CPOL 0, CPHA 0) for now, set in `teensy/src/spi_slave.h` (`kCpol`/`kCpha`) and in the ESP32 master's `spi_device_interface_config_t.mode`. Both ends must always match. Mode 0 passed the bench link test at 1, 5, 10 and 20 MHz with no errors on either side, so the questions below are for if that changes.

Bench question: an LPSPI slave with CPHA 0 must have its first MISO bit on the line before the first SCK edge, and some slaves only manage that cleanly at the start of a CS window, with 1024 bytes per CS. If the first byte of replies comes back shifted, or the CRC fails on every reply, try mode 1 on both sides. See [Open questions](open-questions.md).

A related suspect if byte 0 is corrupt: in full duplex the ESP-IDF can't add CS-to-SCK setup time (`cs_ena_pretrans` works only in half duplex). The Teensy preloads its TX FIFO by DMA in `arm()`, so the first MISO bit should be ready when CS falls, but check it on the scope.
