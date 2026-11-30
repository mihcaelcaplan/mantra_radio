// Socket Transport for host builds: two processes talk the bridge protocol
// over a Unix domain stream socket. POSIX only, which is why this lives
// outside src/ (PlatformIO never builds it for the boards).
//
// A byte stream has no READY wire, so READY is a 1-byte token:
//  1. SlaveTransport::arm() stores the reply and, if no token is
//     outstanding, sends kReadyToken. Arming again before the master
//     transfers just replaces the stored reply (like rearming before CS).
//  2. MasterTransport::transfer() waits for the token (timeout = READY never
//     came), writes kTransferSize bytes, then reads the kTransferSize reply.
//  3. SlaveTransport::poll(), on a complete master frame, writes the stored
//     reply, clears the token and returns the frame.
// So the reply is fixed before the slave sees the master's frame (the
// one-transfer lag of SPI), and no transfer happens without arm().
//
// The slave must poll() often: the master blocks until poll() answers.
// The Transport contract (src/bridge/transport.h) holds here too: every
// complete 1024-byte master frame is returned by poll(), garbled or not,
// and poll() re-sends the READY token with the last reply if no transfer
// came for kRearmBackstopMs after the last one (the backstop). Unlike SPI,
// where it only covers a transfer the hardware missed, here it also fires
// when the dispatcher is merely slow to arm; harmless on a host (rseq
// dedupe, and the master ignores the stale reply's credit).
//
// Master errors: a timeout waiting for READY returns false and leaves the
// stream in sync. A failure mid-transfer (peer gone, reply never came)
// closes the connection; reconnect with connect().
#pragma once

#include <cstddef>
#include <cstdint>

#include "bridge/transport.h"

namespace bridge {

constexpr uint8_t kReadyToken = 0x52;
// Longest socket path that fits sockaddr_un on every host we build on
// (macOS: 104 bytes with the NUL). Keep default paths short, e.g. /tmp/x.sock.
constexpr size_t kMaxSocketPath = 103;

class SocketMaster : public MasterTransport {
 public:
  SocketMaster() = default;
  explicit SocketMaster(int fd) : fd_(fd) {}  // an already connected socket (tests)
  ~SocketMaster() override;
  SocketMaster(const SocketMaster&) = delete;
  SocketMaster& operator=(const SocketMaster&) = delete;

  // Connects to a listening slave, retrying until timeoutMs.
  bool connect(const char* path, uint32_t timeoutMs);
  bool transfer(const uint8_t* tx, uint8_t* rx, uint32_t timeoutMs) override;
  bool connected() const { return fd_ >= 0; }
  void close();

 private:
  bool readFull(uint8_t* buf, size_t n, int64_t deadlineUs);
  int fd_ = -1;
};

class SocketSlave : public SlaveTransport {
 public:
  SocketSlave() = default;
  explicit SocketSlave(int fd);  // an already connected socket (tests)
  ~SocketSlave() override;
  SocketSlave(const SocketSlave&) = delete;
  SocketSlave& operator=(const SocketSlave&) = delete;

  // Unlinks a stale path, binds and listens. Non-blocking from here on.
  bool listen(const char* path);
  bool connected() const { return fd_ >= 0; }

  void arm(const uint8_t* tx) override;  // never blocks
  bool poll(uint8_t* rx) override;       // never blocks
  void close();
  uint32_t backstops() const { return backstops_; }  // READY re-raised by rule 3

 private:
  void accept();
  void dropPeer();
  void sendToken();
  bool sendAll(const uint8_t* buf, size_t n);

  int listenFd_ = -1;
  int fd_ = -1;
  char path_[108] = {};
  uint8_t reply_[kTransferSize];
  bool armed_ = false;      // a reply is stored
  bool tokenOut_ = false;   // READY token sent, transfer not yet answered
  uint8_t in_[kTransferSize];
  size_t have_ = 0;         // bytes of the master's frame received so far
  int64_t lastRxUs_ = 0;    // when the last transfer completed
  uint32_t backstops_ = 0;
};

}  // namespace bridge
