// The slave's side of link.test (protocol.h), for any dispatcher: the
// Teensy's, the host dummy peer, tests. Header only, no allocation.
//
//   LinkTestResponder lt;
//   // for every transfer poll() returns:
//   DecodeError e = decode(rx, kTransferSize, h, payload);
//   lt.received(e, h, payload);            // counts; enters test mode on link.test
//   if (lt.active()) { lt.addReply(writer); /* send only this */ }
//   // on link.hello: lt.exit(), then the normal handshake
#pragma once

#include <cstdint>

#include "bridge/frame.h"
#include "bridge/message.h"
#include "bridge/protocol.h"

namespace bridge {

class LinkTestResponder {
 public:
  void received(DecodeError e, const Header& h, const uint8_t* payload) {
    if (e != DecodeError::None) {
      if (active_) ++rx_.crcErrors;
      return;
    }
    MessageReader r(payload, h.len);
    Message m;
    while (r.next(m)) {
      if (m.type != msg::kLinkTest) continue;
      active_ = true;
      uint32_t counter = 0;
      const bool ok = msg::checkLinkTest(m, counter);
      rx_.received(ok, counter);
    }
    if (active_ && r.malformed()) ++rx_.patternErrors;
  }

  bool active() const { return active_; }
  void exit() { active_ = false; }
  const msg::LinkTestCounters& counters() const { return rx_; }

  // The test-mode reply: link.test_report, then our own link.test filling
  // the rest of the payload (full width tests MISO).
  void addReply(MessageWriter& w) {
    uint8_t* b = w.reserve(msg::kLinkTestReport, msg::kLinkTestReportSize);
    if (b) msg::encode(rx_, b);
    const size_t n = w.maxBody();
    if (n < msg::kLinkTestHeader) return;
    b = w.reserve(msg::kLinkTest, static_cast<uint16_t>(n));
    if (b) msg::encodeLinkTest(counter_++, b, n);
  }

 private:
  bool active_ = false;
  uint32_t counter_ = 0;
  msg::LinkTestCounters rx_;
};

}  // namespace bridge
