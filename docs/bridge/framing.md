# Bridge: framing

The byte layout of one frame and of the messages inside it. Part of the [bridge spec](../bridge.md). Implemented in [`shared/bridge`](../../shared/bridge/README.md) (`frame.*`, `message.*`, `crc32.*`).

## Frame

All multi-byte fields are **little-endian** (both chips are). Floats are IEEE 754 `f32`.

```
offset  size  field
0       2     magic      0x4D 0x52 ("MR")
2       1     version    protocol major version (1)
3       1     flags      bit 0 RELIABLE: this frame carries reliable batch `rseq`
4       2     seq        frame number, +1 per frame sent, wraps. Loss stats only.
6       2     rseq       reliable batch number (see Reliable delivery); 0 = none yet
8       2     rack       last reliable batch accepted from the other side
10      2     credit     slave→master: free fifo frames (see Flow control). 0 from master.
12      2     len        payload bytes, 0..1004, always a multiple of 4
14      2     reserved   0
16      len   payload    zero or more messages
16+len  4     crc        CRC-32 over bytes 0 .. 16+len-1
...           padding    zeros up to kTransferSize
```

`rseq` and `rack` are explained in [Reliable delivery](reliability.md), and `credit` in [Flow control](flow-control.md).

- **CRC:** CRC-32/ISO-HDLC, the zlib/Ethernet CRC: polynomial `0x04C11DB7`, reflected (`0xEDB88320`), init and final XOR `0xFFFFFFFF`, check value `crc32("123456789") = 0xCBF43926`.
  - The Teensy and the host use `bridge::crc32`, with a 1 KB table. On the Teensy 4.x the table is in RAM1: `.rodata` is placed in DTCM, not flash (see [Teensy dispatcher](teensy-dispatcher.md)).
  - The ESP32 may use ROM `esp_rom_crc32_le(0, buf, n)`, which applies the inversions itself. Before relying on it, a unit test on the ESP32 must check it against the check value.
- **Max payload:** 1024 − 16 − 4 = **1004 bytes**. The header, payload and CRC end exactly at byte 1024, all word-aligned.
- **Empty frame:** a frame with `len` = 0 and no messages. It still carries a real `seq`, `rseq`, `rack` and `credit`, and a valid CRC. Every reply the slave sends is built by `loop()`. If there's nothing to say, it's an empty frame.

## Messages in the payload

```
0  1  type
1  1  reserved (0)
2  2  n: body length, without padding
4  n  body
..    zero padding to the next 4-byte boundary
```

The next message starts at that boundary. `len` includes all padding, so it's always a multiple of 4. A receiver skips types it doesn't know, using `n`.

The message types and their bodies are in [Messages](messages.md). How a reliable batch and audio share one payload is the packing rule in [Reliable delivery](reliability.md#packing).
