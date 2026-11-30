// Socket transport tests: master and slave in two threads, over a
// socketpair or a Unix socket path. Run with `make test`.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include <sys/socket.h>
#include <unistd.h>

#include "bridge/frame.h"
#include "socket_transport.h"

using namespace bridge;

namespace {
int failures = 0;
int checks = 0;
#define CHECK(cond)                                                        \
  do {                                                                     \
    ++checks;                                                              \
    if (!(cond)) {                                                         \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++failures;                                                          \
    }                                                                      \
  } while (0)

void frame(uint16_t seq, uint16_t rack, uint8_t* out) {
  Header h;
  h.seq = seq;
  h.rack = rack;
  bool ok = encodeTransfer(h, nullptr, out);
  CHECK(ok);
}

// The dispatcher loop: poll, then arm a reply whose rack echoes the seq it
// just saw. `skipArmAt` makes it forget to arm once, after that many frames
// (to exercise the backstop). Stops when `stop` is set.
struct SlaveLoop {
  SocketSlave& s;
  std::atomic<bool>& stop;
  int skipArmAt = -1;
  int frames = 0;
  int bad = 0;

  void run() {
    uint8_t rx[kTransferSize], tx[kTransferSize];
    uint16_t seq = 0;
    frame(seq++, 0, tx);
    s.arm(tx);
    while (!stop.load()) {
      if (s.poll(rx)) {
        Header h;
        const uint8_t* p;
        uint16_t rack = 0xFFFF;
        if (decode(rx, sizeof(rx), h, p) == DecodeError::None) rack = h.seq;
        else ++bad;
        ++frames;
        if (frames == skipArmAt) continue;  // lost arm: only the backstop helps
        frame(seq++, rack, tx);
        s.arm(tx);
      } else {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
      }
    }
  }
};

void testLockstep() {
  int sv[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  SocketMaster m(sv[0]);
  SocketSlave s(sv[1]);
  std::atomic<bool> stop{false};
  SlaveLoop loop{s, stop};
  std::thread t([&] { loop.run(); });

  uint8_t tx[kTransferSize], rx[kTransferSize];
  Header h;
  const uint8_t* p;
  int ok = 0;
  for (uint16_t k = 1; k <= 50; ++k) {
    frame(k, 0, tx);
    if (!m.transfer(tx, rx, 200)) continue;
    CHECK(decode(rx, sizeof(rx), h, p) == DecodeError::None);
    // Reply k was armed after the slave saw frame k-1 (one-transfer lag).
    if (k == 1) CHECK(h.rack == 0);
    else CHECK(h.rack == k - 1);
    ++ok;
  }
  CHECK(ok == 50);

  // A garbled frame still comes out of poll() and the link carries on.
  uint8_t junk[kTransferSize];
  std::memset(junk, 0xA5, sizeof(junk));
  CHECK(m.transfer(junk, rx, 200));
  frame(51, 0, tx);
  CHECK(m.transfer(tx, rx, 200));
  CHECK(decode(rx, sizeof(rx), h, p) == DecodeError::None && h.rack == 0xFFFF);  // echoed the junk
  frame(52, 0, tx);
  CHECK(m.transfer(tx, rx, 200));
  CHECK(decode(rx, sizeof(rx), h, p) == DecodeError::None && h.rack == 51);

  stop = true;
  t.join();
  CHECK(loop.bad == 1);
  CHECK(s.backstops() == 0);  // never needed when the dispatcher arms
}

// Rule 3: the slave forgets to arm once. The master's next transfers time
// out (READY never came) until the backstop re-raises READY with the last
// reply, after kRearmBackstopMs. No manual arm().
void testBackstop() {
  int sv[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  SocketMaster m(sv[0]);
  SocketSlave s(sv[1]);
  std::atomic<bool> stop{false};
  SlaveLoop loop{s, stop};
  loop.skipArmAt = 3;
  std::thread t([&] { loop.run(); });

  uint8_t tx[kTransferSize], rx[kTransferSize];
  Header h;
  const uint8_t* p;
  int ok = 0, timeouts = 0;
  uint16_t lastRack = 0;
  bool sawRepeat = false;
  auto start = std::chrono::steady_clock::now();
  for (uint16_t k = 1; ok < 10 && k < 200; ++k) {
    frame(k, 0, tx);
    if (!m.transfer(tx, rx, 5)) {  // 5 ms READY timeout, well under the backstop
      ++timeouts;
      CHECK(m.connected());  // a READY timeout keeps the stream in sync
      continue;
    }
    CHECK(decode(rx, sizeof(rx), h, p) == DecodeError::None);
    if (ok > 0 && h.rack == lastRack) sawRepeat = true;  // the last reply, re-sent
    lastRack = h.rack;
    ++ok;
  }
  auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
  stop = true;
  t.join();

  CHECK(ok == 10);
  CHECK(timeouts >= 1);         // READY really was missing for a while
  CHECK(s.backstops() >= 1);    // and the backstop brought it back
  CHECK(sawRepeat);
  CHECK(ms < 1000);
}

// listen()/connect() by path, a master that goes away, and a new one.
void testPathAndReconnect() {
  const char* tmp = std::getenv("TMPDIR");
  std::string path = std::string(tmp && *tmp ? tmp : "/tmp") + "/bridge_test_" + std::to_string(getpid()) + ".sock";
  if (path.size() >= 100) path = "/tmp/bridge_test_" + std::to_string(getpid()) + ".sock";

  SocketSlave s;
  CHECK(s.listen(path.c_str()));
  std::atomic<bool> stop{false};
  SlaveLoop loop{s, stop};
  std::thread t([&] { loop.run(); });

  uint8_t tx[kTransferSize], rx[kTransferSize];
  for (int round = 0; round < 2; ++round) {
    SocketMaster m;
    CHECK(m.connect(path.c_str(), 1000));
    int ok = 0;
    for (uint16_t k = 1; k <= 5; ++k) {
      frame(k, 0, tx);
      if (m.transfer(tx, rx, 500)) ++ok;
    }
    CHECK(ok == 5);
    m.close();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  stop = true;
  t.join();
  s.close();
  CHECK(access(path.c_str(), F_OK) != 0);  // socket file removed
}
}  // namespace

int main() {
  testLockstep();
  testBackstop();
  testPathAndReconnect();
  if (failures) {
    std::fprintf(stderr, "socket_test: %d of %d checks failed\n", failures, checks);
    return 1;
  }
  std::fprintf(stderr, "socket_test: all %d checks passed\n", checks);
  return 0;
}
