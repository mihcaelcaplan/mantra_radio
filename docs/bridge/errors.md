# Bridge: errors

What each side does with corrupt frames, lost transfers, version mismatches and resets. Part of the [bridge spec](../bridge.md). The `link.error` codes are in [Messages](messages.md#linkerror-codes).

- **Bad CRC, bad magic or bad length:** discard the whole frame and count it in `crc_errors`. Its `rack` and `credit` aren't used. The fixed transfer size and the CS edges re-frame every transfer, so there's nothing to resync. For byte-stream transports, the shared parser rescans from the byte after the false magic.
- **Stale replies:** a reply with the same `seq` as the previous one is a backstop re-send. It counts as a sign of life for the 500 ms rule; its credit and messages are ignored.
- **Short, truncated or missed transfers:** these can't stall the link (see the [transport contract](transport.md#transport-contract)).
  - Every transfer that starts completes an RX. A short or garbage one reaches `poll()` zero-filled, fails decode like any bad frame, is counted, and the dispatcher re-arms as usual.
  - If the hardware missed a transfer entirely, the `SlaveTransport` re-raises READY with the last armed reply after `kRearmBackstopMs` (20 ms). The master dedupes the resent reply's batch by `rseq`.
- **Lost audio:** never retransmitted. A lost transfer means up to 249 frames missing from the fifo. Drift correction absorbs it, or it causes one underrun if the fifo was already low.
- **Lost control:** handled by [Reliable delivery](reliability.md).
- **Version handshake:**
  - On boot, and after 500 ms with no good frame, the master sends `link.hello` in every transfer until the slave's `link.hello` comes back. Until then it sends nothing else.
  - On a major version mismatch (the frame `version` byte), each side drops everything except `link.hello` and `link.error` 1. The ESP32 shows the error on its web page.
  - On a minor version mismatch, the link carries on. Unknown message types are skipped. Unknown ids get `link.error` 2.
  - During a mismatch, keep sending `link.hello` alongside `link.error` 1. A good frame in our major version with no `link.error` 1 ends the mismatch, and the peer's hello completes a normal handshake, so re-flashing one side recovers the link without rebooting the other.
  - A completed handshake resets both sides' batch counters, so the next batch is `rseq` 1.
- **Teensy reset mid-stream:** READY stays low until its `setup()` arms a first reply. That reply carries `link.hello`. The master starts a new handshake, re-sends the current settings and the voice as the first batches, then carries on.
