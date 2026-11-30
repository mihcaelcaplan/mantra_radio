# Bridge: reliable delivery

How control messages (class R) get through exactly once over a lossy link: stop-and-wait batches numbered by `rseq` and acked by `rack`, and the rule for packing a batch and audio into one frame. Part of the [bridge spec](../bridge.md). Which messages are R is in the [message catalogue](messages.md).

## Batches

Control messages (class R) go in **reliable batches**, one batch per direction in flight at a time (stop-and-wait). Frames still go out on every transfer; the batch rides along until it's acked.

### Sending

1. Pending R messages are collected into a batch with the next `rseq`. The first batch after a handshake is 1. Both sides compute the next number the same way, skipping 0 ("none yet"): `next(r) = r == 65535 ? 1 : r + 1`.
2. Every frame the sender sends carries the batch: `RELIABLE` is set, `rseq` is the batch number, and its R messages are in the payload, alongside any U messages such as `audio.frames`.
3. The batch keeps going out, **with the same `rseq`**, in every frame until the other side's `rack` equals `rseq`. Then the next batch can start.
4. New R messages wait for the next batch meanwhile. Settings are coalesced by id, keeping the latest value.
5. Packing: see below.

### Receiving

These checks apply only when `RELIABLE` is set. A frame without it carries no R messages; its `rseq` is the last batch the sender sent (0 before the first) and the receiver ignores it.

- **New batch:** if `rseq` = `next(last accepted)`, dispatch the frame's R messages and record `rseq` as accepted.
- **Duplicate:** if `rseq` = last accepted, skip the R messages. U messages in the same frame are always dispatched.
- **Anything else** means the other side reset. Treat it as a new handshake (see [Errors](errors.md)).
- **Every frame** carries `rack` = the last batch accepted. With one batch in flight, that's cumulative.

### Why this is enough

- A frame lost in either direction is covered by the next frame, which carries the same batch or the same `rack`.
- A resend after a lost ack has the same `rseq`, so it's skipped as a duplicate. Nothing is applied twice.
- A batch can't be acked without being received, because `rack` only moves when `rseq` = last + 1 arrives.

## Packing

The pending batch goes into each frame first. `audio.frames` fills what's left, with count = (1004 − batch bytes − 8) / 4 frames, rounded down; it stays U. So a batch never waits for audio, and audio only slows down during the round trip a batch is in flight. A batch is at most 1004 bytes, so a frame carrying a full batch has no room for audio that time.

In code, `FramePacker::addBatch` enforces the rule: it refuses unless the payload is still empty, and it refuses a batch that contains `audio.frames`. The resulting audio rates are in [Flow control](flow-control.md#audio-per-transfer).

## Latency

A batch is acked in about 2 transfers, because the slave's reply lags by one. While a batch is pending, the master runs transfers back to back, so a batch round trip takes about 2 ms at 10 MHz. Throughput is one batch per round trip: up to 249 MIDI events, or 41 params (24 bytes each), per batch.

`seq` is only for statistics. The receiver counts a jump of more than 1 as lost frames.
