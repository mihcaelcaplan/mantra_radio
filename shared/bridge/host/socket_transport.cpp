#include "socket_transport.h"

#include <cerrno>
#include <chrono>
#include <cstring>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace bridge {
namespace {

int64_t nowUs() {
  using namespace std::chrono;
  return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

void noSigpipe(int fd) {
#ifdef SO_NOSIGPIPE
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
  (void)fd;
#endif
}

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

bool setNonBlocking(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  return fl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
}

bool makeAddr(const char* path, sockaddr_un& a) {
  std::memset(&a, 0, sizeof(a));
  a.sun_family = AF_UNIX;
  const size_t n = std::strlen(path);
  if (n > kMaxSocketPath || n >= sizeof(a.sun_path)) return false;
  std::strncpy(a.sun_path, path, sizeof(a.sun_path) - 1);
  return true;
}

// Waits until fd is readable/writable or the deadline passes.
bool waitFd(int fd, short events, int64_t deadlineUs) {
  for (;;) {
    int64_t left = deadlineUs - nowUs();
    if (left <= 0) return false;
    pollfd p{fd, events, 0};
    int r = ::poll(&p, 1, static_cast<int>((left + 999) / 1000));
    if (r > 0) return true;
    if (r < 0 && errno != EINTR) return false;
  }
}

}  // namespace

// ---------------------------------------------------------------- master

SocketMaster::~SocketMaster() { close(); }

void SocketMaster::close() {
  if (fd_ >= 0) ::close(fd_);
  fd_ = -1;
}

bool SocketMaster::connect(const char* path, uint32_t timeoutMs) {
  close();
  sockaddr_un a;
  if (!makeAddr(path, a)) return false;
  const int64_t deadline = nowUs() + int64_t(timeoutMs) * 1000;
  for (;;) {
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) {
      noSigpipe(fd);
      fd_ = fd;
      return true;
    }
    ::close(fd);
    if (nowUs() >= deadline) return false;
    usleep(10000);  // slave not listening yet
  }
}

bool SocketMaster::readFull(uint8_t* buf, size_t n, int64_t deadlineUs) {
  size_t got = 0;
  while (got < n) {
    if (!waitFd(fd_, POLLIN, deadlineUs)) return false;
    ssize_t r = ::recv(fd_, buf + got, n - got, 0);
    if (r == 0) return false;  // peer closed
    if (r < 0) {
      if (errno == EINTR || errno == EAGAIN) continue;
      return false;
    }
    got += static_cast<size_t>(r);
  }
  return true;
}

bool SocketMaster::transfer(const uint8_t* tx, uint8_t* rx, uint32_t timeoutMs) {
  if (fd_ < 0) return false;
  const int64_t deadline = nowUs() + int64_t(timeoutMs) * 1000;

  // READY: wait for the token. A timeout here leaves the stream in sync
  // (nothing was written), like READY never rising.
  uint8_t token = 0;
  if (!waitFd(fd_, POLLIN, deadline)) return false;
  if (!readFull(&token, 1, deadline) || token != kReadyToken) {
    close();  // peer gone or out of sync: drop the link
    return false;
  }

  // CS low: send our frame, read the slave's armed reply.
  size_t sent = 0;
  while (sent < kTransferSize) {
    ssize_t w = ::send(fd_, tx + sent, kTransferSize - sent, kSendFlags);
    if (w < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN && waitFd(fd_, POLLOUT, deadline)) continue;
      close();
      return false;
    }
    sent += static_cast<size_t>(w);
  }
  // The slave answers from its poll(). If that doesn't come, the transfer
  // was half done: the stream can't be trusted, so drop the link.
  if (!readFull(rx, kTransferSize, deadline + 500000)) {
    close();
    return false;
  }
  return true;
}

// ---------------------------------------------------------------- slave

SocketSlave::SocketSlave(int fd) : fd_(fd) {
  setNonBlocking(fd_);
  noSigpipe(fd_);
}

SocketSlave::~SocketSlave() { close(); }

void SocketSlave::close() {
  dropPeer();
  if (listenFd_ >= 0) {
    ::close(listenFd_);
    listenFd_ = -1;
    if (path_[0]) ::unlink(path_);
  }
}

bool SocketSlave::listen(const char* path) {
  close();
  sockaddr_un a;
  if (!makeAddr(path, a)) return false;
  ::unlink(path);  // stale socket from an earlier run
  int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return false;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || ::listen(fd, 1) != 0 ||
      !setNonBlocking(fd)) {
    ::close(fd);
    return false;
  }
  listenFd_ = fd;
  std::strncpy(path_, path, sizeof(path_) - 1);
  return true;
}

void SocketSlave::dropPeer() {
  if (fd_ >= 0) ::close(fd_);
  fd_ = -1;
  have_ = 0;
  tokenOut_ = false;
}

void SocketSlave::accept() {
  if (fd_ >= 0 || listenFd_ < 0) return;
  int fd = ::accept(listenFd_, nullptr, nullptr);
  if (fd < 0) return;
  setNonBlocking(fd);
  noSigpipe(fd);
  fd_ = fd;
  have_ = 0;
  tokenOut_ = false;
  if (armed_) sendToken();  // an arm() from before the master connected
}

bool SocketSlave::sendAll(const uint8_t* buf, size_t n) {
  size_t sent = 0;
  const int64_t deadline = nowUs() + 100000;
  while (sent < n) {
    ssize_t w = ::send(fd_, buf + sent, n - sent, kSendFlags);
    if (w < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN && waitFd(fd_, POLLOUT, deadline)) continue;
      dropPeer();
      return false;
    }
    sent += static_cast<size_t>(w);
  }
  return true;
}

void SocketSlave::sendToken() {
  if (fd_ < 0 || tokenOut_ || !armed_) return;
  const uint8_t t = kReadyToken;
  if (sendAll(&t, 1)) tokenOut_ = true;
}

void SocketSlave::arm(const uint8_t* tx) {
  std::memcpy(reply_, tx, kTransferSize);
  armed_ = true;
  accept();
  sendToken();  // no-op if READY is already up: the new reply replaces the old
}

bool SocketSlave::poll(uint8_t* rx) {
  accept();
  if (fd_ < 0) return false;

  for (;;) {
    ssize_t r = ::recv(fd_, in_ + have_, kTransferSize - have_, 0);
    if (r > 0) {
      have_ += static_cast<size_t>(r);
      if (have_ < kTransferSize) continue;
      break;
    }
    if (r == 0) {  // master closed
      dropPeer();
      return false;
    }
    if (errno == EINTR) continue;
    break;  // EAGAIN: nothing more right now
  }

  if (have_ == kTransferSize) {
    // CS rose: answer with the reply armed before this frame was seen, and
    // hand the frame to the dispatcher whatever it holds (rule 2).
    if (tokenOut_) {
      tokenOut_ = false;
      sendAll(reply_, kTransferSize);
    }
    std::memcpy(rx, in_, kTransferSize);
    have_ = 0;
    lastRxUs_ = nowUs();
    return true;
  }

  // Rule 3: READY low for too long with nothing to hand over: re-raise it
  // with the last armed reply.
  if (!tokenOut_ && armed_ && have_ == 0 && nowUs() - lastRxUs_ > int64_t(kRearmBackstopMs) * 1000) {
    backstops_++;
    sendToken();
  }
  return false;
}

}  // namespace bridge
