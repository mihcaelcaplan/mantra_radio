// web_live: the ESP32's synth test page (esp32/src/web/synth.html) on host.
// A minimal HTTP + WebSocket server stands in for esp_http_server, and
// commands go through the firmware's own handler (esp32/src/web_synth_cmd.cpp)
// into bridge::Master, as on the board:
//
//   browser -> /synth/ws -> web_synth::handle -> bridge::Master -> Unix socket -> teensy_live --bridge
//
// The server loop (main thread) is Master::set()'s and sendMidi()'s single
// producer, as the httpd task is on the board; the bridge runs on its own
// thread, as the bridge task does. The page is read from disk on every
// request, so edits show on reload.
//
//   make -C esp32/host web           builds both, starts teensy_live --bridge, then this
//   teensy/host/build/teensy_live --bridge /tmp/mr.sock &
//   esp32/host/build/web_live --sock /tmp/mr.sock        then open http://localhost:8080/synth
//
// Not a general web server: one request per connection, GET only, no TLS.
// Listens on localhost unless --any is given (to try the page from a phone).
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "bridge/master.h"
#include "socket_transport.h"
#include "web_synth_cmd.h"

#ifndef WEB_PAGE
#define WEB_PAGE "../src/web/synth.html"
#endif

namespace {

std::string sockPath = "/tmp/mantra_live.sock";
std::string pagePath = WEB_PAGE;
bridge::SocketMaster bridgeLink;  // not "link": unistd.h has one
bridge::Master* master = nullptr;

void logLine(const char* line, void*) { std::fprintf(stderr, "web_live: %s\n", line); }

// The board's bridge task: connect, then poll() forever (as esp32_live).
void bridgeTask() {
  using clock = std::chrono::steady_clock;
  const auto t0 = clock::now();
  bool announcedWait = false;
  for (;;) {
    if (!bridgeLink.connected()) {
      if (!bridgeLink.connect(sockPath.c_str(), 500)) {
        if (!announcedWait) std::fprintf(stderr, "web_live: waiting for teensy_live --bridge %s\n", sockPath.c_str());
        announcedWait = true;
        continue;
      }
      announcedWait = false;
      std::fprintf(stderr, "web_live: connected to %s\n", sockPath.c_str());
    }
    const double now = std::chrono::duration<double>(clock::now() - t0).count();
    const bridge::Master::Result r = master->poll(now);
    if (r == bridge::Master::Result::Failed && !bridgeLink.connected()) {
      std::fprintf(stderr, "web_live: link lost, reconnecting\n");
      master->linkLost();
      continue;
    }
    if (r == bridge::Master::Result::Idle) std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
}

// ---- WebSocket handshake: SHA-1 and base64 (RFC 6455 section 4.2.2).

std::string sha1(const std::string& msg) {
  uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
  std::string m = msg;
  const uint64_t bits = uint64_t(msg.size()) * 8;
  m += char(0x80);
  while (m.size() % 64 != 56) m += char(0);
  for (int i = 7; i >= 0; --i) m += char(bits >> (8 * i));
  auto rol = [](uint32_t x, int n) { return (x << n) | (x >> (32 - n)); };
  for (size_t off = 0; off < m.size(); off += 64) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i)
      w[i] = uint32_t(uint8_t(m[off + 4 * i])) << 24 | uint32_t(uint8_t(m[off + 4 * i + 1])) << 16 |
             uint32_t(uint8_t(m[off + 4 * i + 2])) << 8 | uint32_t(uint8_t(m[off + 4 * i + 3]));
    for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
      uint32_t f, k;
      if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999;
      else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1;
      else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDC;
      else f = b ^ c ^ d, k = 0xCA62C1D6;
      const uint32_t t = rol(a, 5) + f + e + k + w[i];
      e = d, d = c, c = rol(b, 30), b = a, a = t;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
  }
  std::string out;
  for (uint32_t x : h)
    for (int i = 3; i >= 0; --i) out += char(x >> (8 * i));
  return out;
}

std::string base64(const std::string& in) {
  static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  for (size_t i = 0; i < in.size(); i += 3) {
    const uint32_t n = uint32_t(uint8_t(in[i])) << 16 | (i + 1 < in.size() ? uint32_t(uint8_t(in[i + 1])) << 8 : 0) |
                       (i + 2 < in.size() ? uint32_t(uint8_t(in[i + 2])) : 0);
    out += t[(n >> 18) & 63];
    out += t[(n >> 12) & 63];
    out += i + 1 < in.size() ? t[(n >> 6) & 63] : '=';
    out += i + 2 < in.size() ? t[n & 63] : '=';
  }
  return out;
}

// ---- Connections.

struct Conn {
  int fd;
  bool ws = false;
  std::string in;  // unparsed bytes
};

bool sendAll(int fd, const std::string& data) {
  size_t off = 0;
  while (off < data.size()) {
    const ssize_t n = ::send(fd, data.data() + off, data.size() - off, 0);
    if (n <= 0) return false;
    off += size_t(n);
  }
  return true;
}

void sendHttp(int fd, const char* status, const char* type, const std::string& body) {
  std::ostringstream o;
  o << "HTTP/1.1 " << status << "\r\nContent-Type: " << type << "\r\nContent-Length: " << body.size()
    << "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n"
    << body;
  sendAll(fd, o.str());
}

// Unmasked text frame, server to client.
bool sendWs(int fd, const std::string& text, uint8_t opcode = 0x1) {
  std::string f;
  f += char(0x80 | opcode);
  if (text.size() < 126) {
    f += char(text.size());
  } else {
    f += char(126);
    f += char(text.size() >> 8);
    f += char(text.size() & 0xff);
  }
  return sendAll(fd, f + text);
}

std::string header(const std::string& req, const char* name) {
  // Case-insensitive "Name: value" in the request head.
  std::istringstream lines(req);
  std::string line;
  const size_t n = std::strlen(name);
  while (std::getline(lines, line)) {
    if (line.size() > n && strncasecmp(line.c_str(), name, n) == 0 && line[n] == ':') {
      std::string v = line.substr(n + 1);
      while (!v.empty() && (v.front() == ' ')) v.erase(0, 1);
      while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
      return v;
    }
  }
  return {};
}

// A request head is complete: answer it. False: close the connection.
bool handleRequest(Conn& c, const std::string& req) {
  std::istringstream first(req);
  std::string method, path;
  first >> method >> path;
  if (method != "GET") {
    sendHttp(c.fd, "405 Method Not Allowed", "text/plain", "GET only\n");
    return false;
  }
  if (path == "/synth/ws") {
    const std::string key = header(req, "Sec-WebSocket-Key");
    if (key.empty()) {
      sendHttp(c.fd, "400 Bad Request", "text/plain", "WebSocket only\n");
      return false;
    }
    const std::string accept = base64(sha1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"));
    if (!sendAll(c.fd, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                       "Sec-WebSocket-Accept: " + accept + "\r\n\r\n"))
      return false;
    c.ws = true;
    std::fprintf(stderr, "web_live: page connected\n");
    return true;
  }
  if (path == "/" || path == "/synth") {
    std::ifstream f(pagePath, std::ios::binary);
    if (!f) {
      sendHttp(c.fd, "500 Internal Server Error", "text/plain", "can't read " + pagePath + "\n");
      return false;
    }
    std::ostringstream body;
    body << f.rdbuf();
    sendHttp(c.fd, "200 OK", "text/html; charset=utf-8", body.str());
    return false;
  }
  sendHttp(c.fd, "404 Not Found", "text/plain", "not found\n");
  return false;
}

// Parses whole frames from c.in. False: close.
bool handleWsFrames(Conn& c) {
  for (;;) {
    const std::string& b = c.in;
    if (b.size() < 2) return true;
    const uint8_t op = uint8_t(b[0]) & 0x0f;
    const bool masked = uint8_t(b[1]) & 0x80;
    uint64_t len = uint8_t(b[1]) & 0x7f;
    size_t pos = 2;
    if (len == 126) {
      if (b.size() < 4) return true;
      len = uint64_t(uint8_t(b[2])) << 8 | uint8_t(b[3]);
      pos = 4;
    } else if (len == 127) {
      return false;  // nothing the page sends is that long
    }
    if (!masked || len > 1024) return false;  // clients must mask (RFC 6455 5.1)
    if (b.size() < pos + 4 + len) return true;
    const uint8_t* mask = reinterpret_cast<const uint8_t*>(b.data() + pos);
    std::string payload(b, pos + 4, size_t(len));
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = char(payload[i] ^ mask[i % 4]);
    c.in.erase(0, pos + 4 + size_t(len));

    if (op == 0x8) {  // close: echo it
      sendWs(c.fd, payload.substr(0, 2), 0x8);
      return false;
    }
    if (op == 0x9) {  // ping
      sendWs(c.fd, payload, 0xA);
      continue;
    }
    if (op != 0x1) continue;  // pong, binary, continuations: not from the page
    char reply[256];
    web_synth::handle(payload.c_str(), master, reply, sizeof(reply));
    if (reply[0] && !sendWs(c.fd, reply)) return false;
  }
}

bool handleInput(Conn& c) {
  char buf[4096];
  const ssize_t n = ::recv(c.fd, buf, sizeof(buf), 0);
  if (n <= 0) return false;
  c.in.append(buf, size_t(n));
  if (c.ws) return handleWsFrames(c);
  const size_t end = c.in.find("\r\n\r\n");
  if (end == std::string::npos) return c.in.size() < 16384;
  const std::string req = c.in.substr(0, end + 4);
  c.in.erase(0, end + 4);
  if (!handleRequest(c, req)) return false;
  return c.ws ? handleWsFrames(c) : false;
}

void usage() {
  std::fprintf(stderr,
               "usage: web_live [--sock PATH] [--port N] [--any] [--page FILE]\n"
               "  --sock PATH  teensy_live --bridge's socket (default /tmp/mantra_live.sock)\n"
               "  --port N     HTTP port (default 8080)\n"
               "  --any        listen on every interface, not just localhost (to try a phone)\n"
               "  --page FILE  the page to serve (default esp32/src/web/synth.html)\n");
}

}  // namespace

int main(int argc, char** argv) {
  int port = 8080;
  bool any = false;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--sock" && i + 1 < argc) sockPath = argv[++i];
    else if (a == "--port" && i + 1 < argc) port = std::atoi(argv[++i]);
    else if (a == "--page" && i + 1 < argc) pagePath = argv[++i];
    else if (a == "--any") any = true;
    else {
      usage();
      return a == "-h" || a == "--help" ? 0 : 2;
    }
  }
  if (sockPath.size() > bridge::kMaxSocketPath) {
    std::fprintf(stderr, "web_live: socket path too long (max %zu bytes)\n", bridge::kMaxSocketPath);
    return 2;
  }
  std::signal(SIGPIPE, SIG_IGN);

  static std::vector<int16_t> hold(2 * 256);  // no audio stream; Master wants a buffer
  bridge::Master::Config cfg;
  cfg.hold = hold.data();
  cfg.holdFrames = 256;
  cfg.build = "web_live";
  cfg.log = logLine;
  static bridge::Master m(bridgeLink, cfg);
  master = &m;
  // No startup settings: the page sends every one (engine.source included)
  // when it connects, as it does to the ESP32.
  std::thread(bridgeTask).detach();

  const int ls = ::socket(AF_INET, SOCK_STREAM, 0);
  const int yes = 1;
  ::setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(uint16_t(port));
  addr.sin_addr.s_addr = htonl(any ? INADDR_ANY : INADDR_LOOPBACK);
  if (::bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(ls, 8) != 0) {
    std::perror("web_live: listen");
    return 1;
  }
  std::fprintf(stderr, "web_live: open http://localhost:%d/synth\n", port);

  std::vector<Conn> conns;
  for (;;) {
    std::vector<pollfd> fds{{ls, POLLIN, 0}};
    for (const Conn& c : conns) fds.push_back({c.fd, POLLIN, 0});
    if (::poll(fds.data(), fds.size(), -1) < 0) continue;
    for (size_t i = conns.size(); i-- > 0;) {  // fds[i + 1] is conns[i]
      if (!(fds[i + 1].revents & (POLLIN | POLLHUP | POLLERR))) continue;
      if (!handleInput(conns[i])) {
        if (conns[i].ws) std::fprintf(stderr, "web_live: page disconnected\n");
        ::close(conns[i].fd);
        conns.erase(conns.begin() + long(i));
      }
    }
    if (fds[0].revents & POLLIN) {  // after: fds has no entry for it yet
      const int fd = ::accept(ls, nullptr, nullptr);
      if (fd >= 0) conns.push_back(Conn{fd, false, {}});
    }
  }
}
