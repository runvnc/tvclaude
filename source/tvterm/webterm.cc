#include "webterm.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#if defined(__linux__)
#include <pty.h>
#elif defined(__APPLE__)
#include <util.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

constexpr size_t kMaxHttpHeaderBytes = 16 * 1024;
constexpr size_t kMaxWsPayloadBytes = 1024 * 1024;
constexpr size_t kProxyMaxOutBufBytes = 512 * 1024;
constexpr int kPollTimeoutMs = 150;
constexpr const char *kWsMagicGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

volatile sig_atomic_t g_proxyWinch = 0;
volatile sig_atomic_t g_proxyTermSig = 0;

void proxyWinchHandler(int) {
    g_proxyWinch = 1;
}

void proxyTermHandler(int sig) {
    g_proxyTermSig = sig;
}

void setCloExec(int fd) {
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) {
        fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

void setNonBlocking(int fd, bool nb) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) {
        return;
    }
    if (nb) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    } else {
        fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    }
}

void disableSigPipeOnSocket(int fd) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
    (void)fd;
#endif
}

void setTcpNoDelay(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

bool sendAll(int fd, const void *data, size_t len, const std::atomic<bool> *running = nullptr) {
    const uint8_t *p = static_cast<const uint8_t *>(data);
    size_t sent = 0;
    while (sent < len) {
        if (running && !running->load()) {
            return false;
        }
        ssize_t n = send(fd, p + sent, len - sent, kSendFlags);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, 200);
            if (pr < 0 && errno == EINTR) {
                continue;
            }
            if (pr <= 0) {
                if (running && !running->load()) {
                    return false;
                }
                continue;
            }
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

bool writeAllFd(int fd, const void *data, size_t len, const std::atomic<bool> *running = nullptr) {
    const uint8_t *p = static_cast<const uint8_t *>(data);
    size_t written = 0;
    while (written < len) {
        if (running && !running->load()) {
            return false;
        }
        ssize_t n = write(fd, p + written, len - written);
        if (n > 0) {
            written += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, 200);
            if (pr < 0 && errno == EINTR) {
                continue;
            }
            if (pr <= 0) {
                if (running && !running->load()) {
                    return false;
                }
                continue;
            }
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

std::string toLowerAscii(std::string s) {
    for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trimAscii(const std::string &s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

bool headerContainsToken(const std::string &value, const std::string &tokenLower) {
    std::string lower = toLowerAscii(value);
    size_t pos = 0;
    while (pos < lower.size()) {
        size_t comma = lower.find(',', pos);
        std::string part = (comma == std::string::npos)
            ? lower.substr(pos)
            : lower.substr(pos, comma - pos);
        if (trimAscii(part) == tokenLower) {
            return true;
        }
        if (comma == std::string::npos) {
            break;
        }
        pos = comma + 1;
    }
    return false;
}

// --- SHA-1 (RFC 3174) ---

uint32_t rotl32(uint32_t x, uint32_t n) {
    return (x << n) | (x >> (32 - n));
}

void sha1Compute(const uint8_t *data, size_t len, uint8_t out[20]) {
    uint32_t h0 = 0x67452301u;
    uint32_t h1 = 0xEFCDAB89u;
    uint32_t h2 = 0x98BADCFEu;
    uint32_t h3 = 0x10325476u;
    uint32_t h4 = 0xC3D2E1F0u;

    std::vector<uint8_t> msg(data, data + len);
    msg.push_back(0x80u);
    while ((msg.size() % 64) != 56) {
        msg.push_back(0x00u);
    }
    uint64_t bitLen = static_cast<uint64_t>(len) * 8u;
    for (int i = 7; i >= 0; --i) {
        msg.push_back(static_cast<uint8_t>((bitLen >> (i * 8)) & 0xFFu));
    }

    for (size_t offset = 0; offset < msg.size(); offset += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            size_t j = offset + static_cast<size_t>(i) * 4;
            w[i] = (static_cast<uint32_t>(msg[j]) << 24)
                 | (static_cast<uint32_t>(msg[j + 1]) << 16)
                 | (static_cast<uint32_t>(msg[j + 2]) << 8)
                 | static_cast<uint32_t>(msg[j + 3]);
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }

        uint32_t a = h0;
        uint32_t b = h1;
        uint32_t c = h2;
        uint32_t d = h3;
        uint32_t e = h4;

        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0;
            uint32_t k = 0;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }
            uint32_t temp = rotl32(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rotl32(b, 30);
            b = a;
            a = temp;
        }

        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
        h4 += e;
    }

    uint32_t words[5] = { h0, h1, h2, h3, h4 };
    for (int i = 0; i < 5; ++i) {
        out[i * 4 + 0] = static_cast<uint8_t>((words[i] >> 24) & 0xFFu);
        out[i * 4 + 1] = static_cast<uint8_t>((words[i] >> 16) & 0xFFu);
        out[i * 4 + 2] = static_cast<uint8_t>((words[i] >> 8) & 0xFFu);
        out[i * 4 + 3] = static_cast<uint8_t>(words[i] & 0xFFu);
    }
}

std::string base64Encode(const uint8_t *data, size_t len) {
    static const char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= len) {
        uint32_t n = (static_cast<uint32_t>(data[i]) << 16)
                   | (static_cast<uint32_t>(data[i + 1]) << 8)
                   | static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTable[(n >> 18) & 0x3Fu]);
        out.push_back(kTable[(n >> 12) & 0x3Fu]);
        out.push_back(kTable[(n >> 6) & 0x3Fu]);
        out.push_back(kTable[n & 0x3Fu]);
        i += 3;
    }
    if (i < len) {
        uint32_t n = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) {
            n |= static_cast<uint32_t>(data[i + 1]) << 8;
        }
        out.push_back(kTable[(n >> 18) & 0x3Fu]);
        out.push_back(kTable[(n >> 12) & 0x3Fu]);
        out.push_back((i + 1 < len) ? kTable[(n >> 6) & 0x3Fu] : '=');
        out.push_back('=');
    }
    return out;
}

std::string computeWsAccept(const std::string &clientKey) {
    std::string combined = clientKey + kWsMagicGuid;
    uint8_t digest[20];
    sha1Compute(reinterpret_cast<const uint8_t *>(combined.data()), combined.size(), digest);
    return base64Encode(digest, sizeof(digest));
}

// --- WebSocket framing helpers ---

bool sendWsFrame(int fd, uint8_t opcode, const uint8_t *payload, size_t len,
                 const std::atomic<bool> *running = nullptr) {
    uint8_t header[10];
    size_t hdrLen = 0;
    header[0] = static_cast<uint8_t>(0x80u | (opcode & 0x0Fu));
    if (len < 126) {
        header[1] = static_cast<uint8_t>(len);
        hdrLen = 2;
    } else if (len <= 0xFFFFu) {
        header[1] = 126u;
        header[2] = static_cast<uint8_t>((len >> 8) & 0xFFu);
        header[3] = static_cast<uint8_t>(len & 0xFFu);
        hdrLen = 4;
    } else {
        header[1] = 127u;
        uint64_t l64 = static_cast<uint64_t>(len);
        for (int i = 0; i < 8; ++i) {
            header[2 + i] = static_cast<uint8_t>((l64 >> ((7 - i) * 8)) & 0xFFu);
        }
        hdrLen = 10;
    }
    if (!sendAll(fd, header, hdrLen, running)) {
        return false;
    }
    if (len > 0 && !sendAll(fd, payload, len, running)) {
        return false;
    }
    return true;
}

void sendWsClose(int fd, uint16_t code) {
    uint8_t body[2];
    body[0] = static_cast<uint8_t>((code >> 8) & 0xFFu);
    body[1] = static_cast<uint8_t>(code & 0xFFu);
    sendWsFrame(fd, 0x8u, body, sizeof(body));
}

// --- Proxy protocol helpers ---

bool sendProxyInput(int proxyFd, const uint8_t *data, size_t len,
                    const std::atomic<bool> *running) {
    size_t offset = 0;
    while (offset < len) {
        size_t chunk = std::min(len - offset, static_cast<size_t>(0xFFFFu));
        uint8_t hdr[3];
        hdr[0] = 0x00u;
        hdr[1] = static_cast<uint8_t>((chunk >> 8) & 0xFFu);
        hdr[2] = static_cast<uint8_t>(chunk & 0xFFu);
        if (!sendAll(proxyFd, hdr, sizeof(hdr), running)) {
            return false;
        }
        if (!sendAll(proxyFd, data + offset, chunk, running)) {
            return false;
        }
        offset += chunk;
    }
    return true;
}

bool sendProxyResize(int proxyFd, int cols, int rows,
                     const std::atomic<bool> *running) {
    uint16_t c = static_cast<uint16_t>(std::max(1, std::min(1000, cols)));
    uint16_t r = static_cast<uint16_t>(std::max(1, std::min(1000, rows)));
    uint8_t msg[5];
    msg[0] = 0x01u;
    msg[1] = static_cast<uint8_t>((c >> 8) & 0xFFu);
    msg[2] = static_cast<uint8_t>(c & 0xFFu);
    msg[3] = static_cast<uint8_t>((r >> 8) & 0xFFu);
    msg[4] = static_cast<uint8_t>(r & 0xFFu);
    return sendAll(proxyFd, msg, sizeof(msg), running);
}

bool parseResizePayload(const uint8_t *data, size_t len, int &cols, int &rows) {
    if (len == 0 || len > 32) {
        return false;
    }
    std::string s(reinterpret_cast<const char *>(data), len);
    size_t comma = s.find(',');
    if (comma == std::string::npos) {
        return false;
    }
    std::string sc = trimAscii(s.substr(0, comma));
    std::string sr = trimAscii(s.substr(comma + 1));
    if (sc.empty() || sr.empty()) {
        return false;
    }
    char *endC = nullptr;
    char *endR = nullptr;
    long c = std::strtol(sc.c_str(), &endC, 10);
    long r = std::strtol(sr.c_str(), &endR, 10);
    if (!endC || *endC != '\0' || !endR || *endR != '\0') {
        return false;
    }
    if (c <= 0 || r <= 0) {
        return false;
    }
    cols = static_cast<int>(std::min(1000L, c));
    rows = static_cast<int>(std::min(1000L, r));
    return true;
}

// --- Client thread tracking (keeps webterm.h unchanged & stop() race-free) ---

struct ClientEntry {
    WebTermServer *owner;
    std::shared_ptr<std::atomic<bool>> done;
    std::thread th;
};

std::mutex &clientRegistryMutex() {
    static std::mutex mu;
    return mu;
}

std::vector<ClientEntry> &clientRegistry() {
    static std::vector<ClientEntry> entries;
    return entries;
}

void reapFinishedClients(WebTermServer *owner) {
    std::vector<std::thread> toJoin;
    {
        std::lock_guard<std::mutex> lock(clientRegistryMutex());
        std::vector<ClientEntry> &entries = clientRegistry();
        size_t i = 0;
        while (i < entries.size()) {
            if (entries[i].owner == owner && entries[i].done->load()) {
                toJoin.push_back(std::move(entries[i].th));
                entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
    }
    for (std::thread &t : toJoin) {
        if (t.joinable()) {
            t.join();
        }
    }
}

void joinAllClientsFor(WebTermServer *owner) {
    std::vector<std::thread> toJoin;
    {
        std::lock_guard<std::mutex> lock(clientRegistryMutex());
        std::vector<ClientEntry> &entries = clientRegistry();
        size_t i = 0;
        while (i < entries.size()) {
            if (entries[i].owner == owner) {
                toJoin.push_back(std::move(entries[i].th));
                entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
    }
    for (std::thread &t : toJoin) {
        if (t.joinable()) {
            t.join();
        }
    }
}

void registerClientThread(WebTermServer *owner,
                          const std::shared_ptr<std::atomic<bool>> &done,
                          std::thread &&th) {
    std::lock_guard<std::mutex> lock(clientRegistryMutex());
    ClientEntry e;
    e.owner = owner;
    e.done = done;
    e.th = std::move(th);
    clientRegistry().push_back(std::move(e));
}

// --- HTTP helpers ---

void sendHttpResponse(int fd, const char *status, const char *contentType,
                      const char *body, size_t bodyLen, bool includeBody) {
    char header[512];
    int hlen = std::snprintf(
        header, sizeof(header),
        "HTTP/1.1 %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n"
        "\r\n",
        status, contentType, bodyLen);
    if (hlen > 0) {
        sendAll(fd, header, static_cast<size_t>(hlen));
    }
    if (includeBody && body && bodyLen > 0) {
        sendAll(fd, body, bodyLen);
    }
}

const char kIndexHtml[] = R"HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1, maximum-scale=1, user-scalable=no, interactive-widget=resizes-content">
<title>tvclaude</title>
<link rel="stylesheet" href="https://cdn.jsdelivr.net/npm/@xterm/xterm@5.5.0/css/xterm.min.css">
<style>
  *, *::before, *::after { box-sizing: border-box; }
  html, body {
    margin: 0;
    padding: 0;
    width: 100%;
    height: 100%;
    background: #0d1117;
    color: #e6edf3;
    overflow: hidden;
    font-family: system-ui, -apple-system, sans-serif;
    overscroll-behavior: none;
  }
  #app {
    display: flex;
    flex-direction: column;
    width: 100%;
    height: 100vh;
    height: 100dvh;
    overflow: hidden;
  }
  #banner {
    display: none;
    align-items: center;
    justify-content: space-between;
    gap: 10px;
    padding: 8px 12px;
    background: #3d1d1f;
    border-bottom: 1px solid #8b3336;
    color: #ffdcd7;
    font-size: 13px;
    flex: 0 0 auto;
  }
  #banner.visible { display: flex; }
  #reconnect {
    background: #238636;
    color: #ffffff;
    border: 1px solid #2ea043;
    border-radius: 6px;
    padding: 5px 12px;
    font-size: 13px;
    font-weight: 600;
    cursor: pointer;
    touch-action: manipulation;
  }
  #reconnect:active { background: #2ea043; }
  #term {
    flex: 1 1 auto;
    min-height: 0;
    width: 100%;
    overflow: hidden;
    padding: 2px;
    background: #0d1117;
  }
  #bar {
    flex: 0 0 auto;
    display: flex;
    align-items: center;
    gap: 6px;
    padding: 6px 6px max(6px, env(safe-area-inset-bottom)) 6px;
    background: #161b22;
    border-top: 1px solid #30363d;
    overflow-x: auto;
    overflow-y: hidden;
    white-space: nowrap;
    -webkit-overflow-scrolling: touch;
    scrollbar-width: none;
  }
  #bar::-webkit-scrollbar { display: none; }
  .key {
    flex: 1 0 auto;
    min-width: 40px;
    height: 36px;
    padding: 0 10px;
    border: 1px solid #30363d;
    border-radius: 6px;
    background: #21262d;
    color: #e6edf3;
    font-size: 13px;
    font-weight: 600;
    line-height: 1;
    cursor: pointer;
    user-select: none;
    -webkit-user-select: none;
    touch-action: manipulation;
  }
  .key:active {
    background: #388bfd;
    border-color: #58a6ff;
    color: #ffffff;
  }
  .key:focus {
    outline: none;
  }
  #error-msg {
    display: none;
    padding: 16px;
    color: #ffa198;
    font-size: 14px;
  }
</style>
</head>
<body>
<div id="app">
  <div id="banner">
    <span id="banner-text">Disconnected from session</span>
    <button id="reconnect" type="button">Reconnect</button>
  </div>
  <div id="error-msg">Failed to load xterm.js assets from CDN. Check internet access and reload.</div>
  <div id="term"></div>
  <div id="bar">
    <button class="key" type="button" data-key="menu">Menu</button>
    <button class="key" type="button" data-key="sess">Sess</button>
    <button class="key" type="button" data-key="needs">Needs!</button>
    <button class="key" type="button" data-key="esc">Esc</button>
    <button class="key" type="button" data-key="tab">Tab</button>
    <button class="key" type="button" data-key="ctrlc">^C</button>
    <button class="key" type="button" data-key="up">&uarr;</button>
    <button class="key" type="button" data-key="down">&darr;</button>
    <button class="key" type="button" id="font-dec">A-</button>
    <button class="key" type="button" id="font-inc">A+</button>
  </div>
</div>
<script src="https://cdn.jsdelivr.net/npm/@xterm/xterm@5.5.0/lib/xterm.min.js"></script>
<script src="https://cdn.jsdelivr.net/npm/@xterm/addon-fit@0.10.0/lib/addon-fit.min.js"></script>
<script>
(function () {
  var termEl = document.getElementById('term');
  var banner = document.getElementById('banner');
  var bannerText = document.getElementById('banner-text');
  var reconnectBtn = document.getElementById('reconnect');
  var errEl = document.getElementById('error-msg');
  var appEl = document.getElementById('app');

  if (typeof Terminal === 'undefined' || typeof FitAddon === 'undefined') {
    errEl.style.display = 'block';
    return;
  }

  var encoder = new TextEncoder();
  var fontSize = window.innerWidth <= 600 ? 13 : 15;
  var term = new Terminal({
    cursorBlink: true,
    fontSize: fontSize,
    fontFamily: 'ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, "Liberation Mono", monospace',
    theme: {
      background: '#0d1117',
      foreground: '#e6edf3'
    },
    scrollback: 1000,
    allowProposedApi: true
  });
  var fitAddon = new FitAddon.FitAddon();
  term.loadAddon(fitAddon);
  term.open(termEl);

  var ws = null;
  var fitTimer = null;
  var reconnectTimer = null;
  var reconnectDelay = 1000;

  function showBanner(msg) {
    bannerText.textContent = msg;
    banner.classList.add('visible');
  }

  function hideBanner() {
    banner.classList.remove('visible');
  }

  function clearReconnectTimer() {
    if (reconnectTimer) {
      clearTimeout(reconnectTimer);
      reconnectTimer = null;
    }
  }

  function scheduleReconnect() {
    if (reconnectTimer) return;
    if (document.visibilityState === 'hidden') return;
    reconnectTimer = setTimeout(function () {
      reconnectTimer = null;
      connect(false);
    }, reconnectDelay);
    reconnectDelay = Math.min(5000, Math.round(reconnectDelay * 1.6));
  }

  function sendInput(str) {
    if (!ws || ws.readyState !== WebSocket.OPEN) return;
    var raw = encoder.encode(str);
    var pkt = new Uint8Array(1 + raw.length);
    pkt[0] = 0x30;
    pkt.set(raw, 1);
    ws.send(pkt);
  }

  function sendBinaryInput(str) {
    if (!ws || ws.readyState !== WebSocket.OPEN) return;
    var pkt = new Uint8Array(1 + str.length);
    pkt[0] = 0x30;
    for (var i = 0; i < str.length; i++) {
      pkt[i + 1] = str.charCodeAt(i) & 0xff;
    }
    ws.send(pkt);
  }

  function sendResize(cols, rows) {
    if (!ws || ws.readyState !== WebSocket.OPEN) return;
    var text = '1' + cols + ',' + rows;
    ws.send(encoder.encode(text));
  }

  function fitAndSync() {
    try {
      fitAddon.fit();
      if (term.cols > 0 && term.rows > 0) {
        sendResize(term.cols, term.rows);
      }
    } catch (e) {}
  }

  function scheduleFit() {
    if (fitTimer) clearTimeout(fitTimer);
    fitTimer = setTimeout(fitAndSync, 60);
  }

  function updateViewportHeight() {
    if (window.visualViewport) {
      appEl.style.height = Math.round(window.visualViewport.height) + 'px';
    }
    scheduleFit();
  }

  function connect(force) {
    clearReconnectTimer();
    if (ws) {
      if (!force && (ws.readyState === WebSocket.OPEN || ws.readyState === WebSocket.CONNECTING)) {
        return;
      }
      var old = ws;
      ws = null;
      old.onopen = old.onmessage = old.onclose = old.onerror = null;
      try { old.close(); } catch (e) {}
    }
    var proto = location.protocol === 'https:' ? 'wss://' : 'ws://';
    var sock = new WebSocket(proto + location.host + '/ws');
    sock.binaryType = 'arraybuffer';
    ws = sock;

    sock.onopen = function () {
      if (ws !== sock) return;
      reconnectDelay = 1000;
      hideBanner();
      fitAndSync();
      term.focus();
    };

    sock.onmessage = function (ev) {
      if (ws !== sock) return;
      if (ev.data instanceof ArrayBuffer) {
        term.write(new Uint8Array(ev.data));
      } else if (typeof ev.data === 'string') {
        term.write(ev.data);
      }
    };

    sock.onclose = function () {
      if (ws !== sock) return;
      ws = null;
      showBanner('Disconnected — reconnecting...');
      scheduleReconnect();
    };

    sock.onerror = function () {
      if (ws !== sock) return;
      showBanner('Connection lost — retrying...');
    };
  }

  term.onData(function (data) {
    sendInput(data);
  });

  term.onBinary(function (data) {
    sendBinaryInput(data);
  });

  term.onResize(function (size) {
    sendResize(size.cols, size.rows);
  });

  // Accessory bar buttons: keep focus on xterm so mobile keyboard stays open.
  var keySeqs = {
    menu: '\x1b[21~',
    sess: '\x1b0',
    needs: '\x1b[19~',
    esc: '\x1b',
    tab: '\t',
    ctrlc: '\x03',
    up: '\x1b[A',
    down: '\x1b[B'
  };
  var bar = document.getElementById('bar');
  var seqButtons = bar.querySelectorAll('button[data-key]');
  for (var i = 0; i < seqButtons.length; i++) {
    (function (btn) {
      function fire(e) {
        e.preventDefault();
        var seq = keySeqs[btn.getAttribute('data-key')];
        if (seq) sendInput(seq);
        term.focus();
      }
      btn.addEventListener('touchstart', fire, { passive: false });
      btn.addEventListener('mousedown', function (e) {
        if (e.sourceCapabilities && e.sourceCapabilities.firesTouchEvents) return;
        fire(e);
      });
    })(seqButtons[i]);
  }

  function adjustFont(delta) {
    var next = Math.max(9, Math.min(24, fontSize + delta));
    if (next === fontSize) return;
    fontSize = next;
    term.options.fontSize = fontSize;
    fitAndSync();
  }

  function bindActionBtn(id, fn) {
    var btn = document.getElementById(id);
    function fire(e) {
      e.preventDefault();
      fn();
      term.focus();
    }
    btn.addEventListener('touchstart', fire, { passive: false });
    btn.addEventListener('mousedown', function (e) {
      if (e.sourceCapabilities && e.sourceCapabilities.firesTouchEvents) return;
      fire(e);
    });
  }

  bindActionBtn('font-dec', function () { adjustFont(-1); });
  bindActionBtn('font-inc', function () { adjustFont(1); });

  reconnectBtn.addEventListener('click', function () {
    reconnectDelay = 1000;
    connect(true);
  });

  // Touch vertical swipe -> SGR mouse wheel sequences (without blocking taps).
  var touchActive = false;
  var swiping = false;
  var startX = 0;
  var startY = 0;
  var lastY = 0;
  var accumY = 0;

  termEl.addEventListener('touchstart', function (e) {
    if (e.touches.length !== 1) {
      touchActive = false;
      swiping = false;
      return;
    }
    touchActive = true;
    swiping = false;
    startX = e.touches[0].clientX;
    startY = e.touches[0].clientY;
    lastY = startY;
    accumY = 0;
  }, { passive: true });

  termEl.addEventListener('touchmove', function (e) {
    if (!touchActive || e.touches.length !== 1) return;
    var x = e.touches[0].clientX;
    var y = e.touches[0].clientY;
    if (!swiping) {
      var dx = x - startX;
      var dy = y - startY;
      if (Math.abs(dy) > 10 && Math.abs(dy) > Math.abs(dx)) {
        swiping = true;
        lastY = y;
        accumY = dy;
      } else {
        return;
      }
    } else {
      accumY += (y - lastY);
      lastY = y;
    }
    e.preventDefault();
    var rect = termEl.getBoundingClientRect();
    var cellH = Math.max(12, term.rows > 0 ? rect.height / term.rows : 20);
    var cellW = Math.max(6, term.cols > 0 ? rect.width / term.cols : 10);
    var step = Math.max(16, cellH * 1.1);
    var col = Math.max(1, Math.min(term.cols || 80, Math.floor((x - rect.left) / cellW) + 1));
    var row = Math.max(1, Math.min(term.rows || 24, Math.floor((y - rect.top) / cellH) + 1));
    while (Math.abs(accumY) >= step) {
      if (accumY > 0) {
        sendInput('\x1b[<64;' + col + ';' + row + 'M');
        accumY -= step;
      } else {
        sendInput('\x1b[<65;' + col + ';' + row + 'M');
        accumY += step;
      }
    }
  }, { passive: false });

  function endTouch() {
    touchActive = false;
    swiping = false;
    accumY = 0;
  }
  termEl.addEventListener('touchend', endTouch, { passive: true });
  termEl.addEventListener('touchcancel', endTouch, { passive: true });

  window.addEventListener('resize', scheduleFit);
  window.addEventListener('orientationchange', scheduleFit);
  if (window.visualViewport) {
    window.visualViewport.addEventListener('resize', updateViewportHeight);
  }
  function resumeConnection() {
    if (document.visibilityState === 'hidden') return;
    reconnectDelay = 1000;
    if (!ws || ws.readyState === WebSocket.CLOSED || ws.readyState === WebSocket.CLOSING) {
      connect(true);
    } else if (ws.readyState === WebSocket.OPEN) {
      fitAndSync();
    }
  }
  document.addEventListener('visibilitychange', resumeConnection);
  window.addEventListener('pageshow', resumeConnection);
  window.addEventListener('focus', resumeConnection);
  window.addEventListener('online', resumeConnection);

  fitAddon.fit();
  connect(false);
})();
</script>
</body>
</html>
)HTML";

// --- PTY proxy helpers ---

struct TermiosGuard {
    int fd = -1;
    struct termios saved {};
    bool active = false;

    ~TermiosGuard() {
        restore();
    }

    void restore() {
        if (active) {
            tcsetattr(fd, TCSANOW, &saved);
            active = false;
        }
    }
};

struct ProxyClient {
    int fd = -1;
    std::vector<uint8_t> inBuf;
    std::vector<uint8_t> outBuf;
    size_t outOffset = 0;
};

void queueProxyClientOutput(ProxyClient &c, const uint8_t *data, size_t len) {
    if (c.outOffset > 0) {
        if (c.outOffset >= c.outBuf.size()) {
            c.outBuf.clear();
            c.outOffset = 0;
        } else if (c.outOffset > 16 * 1024) {
            c.outBuf.erase(c.outBuf.begin(),
                           c.outBuf.begin() + static_cast<std::ptrdiff_t>(c.outOffset));
            c.outOffset = 0;
        }
    }
    size_t pending = c.outBuf.size() - c.outOffset;
    if (pending + len > kProxyMaxOutBufBytes) {
        // Drop this slow client rather than stalling the local terminal.
        close(c.fd);
        c.fd = -1;
        return;
    }
    c.outBuf.insert(c.outBuf.end(), data, data + len);
}

void flushProxyClientOutput(ProxyClient &c) {
    while (c.fd >= 0 && c.outOffset < c.outBuf.size()) {
        size_t avail = c.outBuf.size() - c.outOffset;
        ssize_t n = send(c.fd, c.outBuf.data() + c.outOffset, avail, kSendFlags);
        if (n > 0) {
            c.outOffset += static_cast<size_t>(n);
            if (c.outOffset >= c.outBuf.size()) {
                c.outBuf.clear();
                c.outOffset = 0;
            }
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        }
        close(c.fd);
        c.fd = -1;
        break;
    }
}

void processProxyClientInput(ProxyClient &c, int ptyMaster, pid_t childPid) {
    size_t pos = 0;
    while (pos < c.inBuf.size()) {
        uint8_t type = c.inBuf[pos];
        if (type == 0x00u) {
            if (c.inBuf.size() - pos < 3) {
                break;
            }
            uint16_t len = static_cast<uint16_t>(
                (static_cast<uint16_t>(c.inBuf[pos + 1]) << 8)
                | static_cast<uint16_t>(c.inBuf[pos + 2]));
            if (c.inBuf.size() - pos < static_cast<size_t>(3 + len)) {
                break;
            }
            if (len > 0) {
                writeAllFd(ptyMaster, c.inBuf.data() + pos + 3, len);
            }
            pos += static_cast<size_t>(3 + len);
        } else if (type == 0x01u) {
            if (c.inBuf.size() - pos < 5) {
                break;
            }
            uint16_t cols = static_cast<uint16_t>(
                (static_cast<uint16_t>(c.inBuf[pos + 1]) << 8)
                | static_cast<uint16_t>(c.inBuf[pos + 2]));
            uint16_t rows = static_cast<uint16_t>(
                (static_cast<uint16_t>(c.inBuf[pos + 3]) << 8)
                | static_cast<uint16_t>(c.inBuf[pos + 4]));
            if (cols > 0 && rows > 0) {
                struct winsize ws {};
                ws.ws_col = std::min<unsigned short>(1000, cols);
                ws.ws_row = std::min<unsigned short>(1000, rows);
                ioctl(ptyMaster, TIOCSWINSZ, &ws);
                kill(childPid, SIGWINCH);
            }
            pos += 5;
        } else {
            // Invalid framing byte from client; disconnect.
            close(c.fd);
            c.fd = -1;
            return;
        }
    }
    if (pos > 0) {
        c.inBuf.erase(c.inBuf.begin(), c.inBuf.begin() + static_cast<std::ptrdiff_t>(pos));
    }
}

void syncLocalWinsizeToPty(int ptyMaster, pid_t childPid) {
    struct winsize ws {};
    if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        ioctl(ptyMaster, TIOCSWINSZ, &ws);
        kill(childPid, SIGWINCH);
    }
}

void terminateChildProcess(pid_t pid) {
    if (pid <= 0) {
        return;
    }
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) != 0) {
        return;
    }
    kill(pid, SIGHUP);
    for (int i = 0; i < 10; ++i) {
        if (waitpid(pid, &status, WNOHANG) != 0) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    kill(pid, SIGTERM);
    for (int i = 0; i < 10; ++i) {
        if (waitpid(pid, &status, WNOHANG) != 0) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
}

bool startsWith(const std::string &s, const char *prefix) {
    size_t plen = std::strlen(prefix);
    return s.size() >= plen && s.compare(0, plen, prefix) == 0;
}

int scoreIpv4Interface(const std::string &name, uint32_t addrHostOrder) {
    uint8_t a = static_cast<uint8_t>((addrHostOrder >> 24) & 0xFFu);
    uint8_t b = static_cast<uint8_t>((addrHostOrder >> 16) & 0xFFu);

    // Skip loopback and link-local addresses.
    if (a == 127 || (a == 169 && b == 254) || a == 0) {
        return -100;
    }

    int score = 0;
    if (a == 192 && b == 168) {
        score = 40;
    } else if (a == 10) {
        score = 30;
    } else if (a == 172 && b >= 16 && b <= 31) {
        score = 20;
    } else {
        score = 10;
    }

    if (startsWith(name, "en") || startsWith(name, "eth") || startsWith(name, "wl")) {
        score += 5;
    } else if (startsWith(name, "docker") || startsWith(name, "br-") ||
               startsWith(name, "veth") || startsWith(name, "virbr") ||
               startsWith(name, "podman") || startsWith(name, "cni") ||
               startsWith(name, "flannel")) {
        score -= 25;
    } else if (startsWith(name, "tun") || startsWith(name, "tap") ||
               startsWith(name, "tailscale") || startsWith(name, "utun")) {
        score -= 15;
    }
    return score;
}

} // namespace

std::string detectLanIp() {
    struct ifaddrs *ifaddr = nullptr;
    if (getifaddrs(&ifaddr) != 0 || !ifaddr) {
        return "127.0.0.1";
    }

    std::string bestIp = "127.0.0.1";
    int bestScore = -100;

    for (struct ifaddrs *ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) {
            continue;
        }
        if ((ifa->ifa_flags & IFF_UP) == 0 || (ifa->ifa_flags & IFF_LOOPBACK) != 0) {
            continue;
        }
        const struct sockaddr_in *sin =
            reinterpret_cast<const struct sockaddr_in *>(ifa->ifa_addr);
        uint32_t hostAddr = ntohl(sin->sin_addr.s_addr);
        std::string name = ifa->ifa_name ? ifa->ifa_name : "";
        int score = scoreIpv4Interface(name, hostAddr);
        if (score > bestScore) {
            char buf[INET_ADDRSTRLEN] = {};
            if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
                bestScore = score;
                bestIp = buf;
            }
        }
    }

    freeifaddrs(ifaddr);
    return bestIp;
}

WebTermServer::~WebTermServer() {
    stop();
}

bool WebTermServer::start(const std::string &dtachSocket,
                          const std::string &proxySocket,
                          int preferredPort) {
    if (running.load()) {
        return true;
    }
    stop();

    if (preferredPort < 1 || preferredPort > 65535) {
        preferredPort = 9232;
    }

    int fd = -1;
    int selectedPort = 0;
    int lastErr = 0;

    for (int offset = 0; offset <= 20; ++offset) {
        int candidate = preferredPort + offset;
        if (candidate > 65535) {
            break;
        }
        int s = socket(AF_INET, SOCK_STREAM, 0);
        if (s < 0) {
            lastErr = errno;
            break;
        }
        setCloExec(s);
        int one = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        disableSigPipeOnSocket(s);

        struct sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(static_cast<uint16_t>(candidate));

        if (bind(s, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0) {
            if (listen(s, 16) == 0) {
                fd = s;
                selectedPort = candidate;
                break;
            }
            lastErr = errno;
            close(s);
            break;
        }
        lastErr = errno;
        close(s);
        if (lastErr != EADDRINUSE) {
            break;
        }
    }

    if (fd < 0) {
        std::lock_guard<std::mutex> lock(errMu);
        errMsg = lastErr != 0 ? std::strerror(lastErr) : "Failed to bind web terminal port";
        return false;
    }

    setNonBlocking(fd, true);
    dtachSock = dtachSocket;
    proxySock = proxySocket;
    lanIp = detectLanIp();
    boundPort.store(selectedPort);
    listenFd.store(fd);
    {
        std::lock_guard<std::mutex> lock(errMu);
        errMsg.clear();
    }
    running.store(true);

    try {
        serverThread = std::thread(&WebTermServer::acceptLoop, this);
    } catch (const std::exception &ex) {
        running.store(false);
        listenFd.store(-1);
        boundPort.store(0);
        close(fd);
        std::lock_guard<std::mutex> lock(errMu);
        errMsg = ex.what();
        return false;
    }

    return true;
}

void WebTermServer::stop() {
    running.store(false);
    int fd = listenFd.exchange(-1);
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
        close(fd);
    }
    if (serverThread.joinable()) {
        serverThread.join();
    }
    joinAllClientsFor(this);
    boundPort.store(0);
}

std::string WebTermServer::url() const {
    int p = boundPort.load();
    if (!running.load() || p <= 0) {
        return "";
    }
    std::string host = lanIp.empty() ? "127.0.0.1" : lanIp;
    return "http://" + host + ":" + std::to_string(p) + "/";
}

std::string WebTermServer::lastError() const {
    std::lock_guard<std::mutex> lock(errMu);
    return errMsg;
}

void WebTermServer::acceptLoop() {
    while (running.load()) {
        reapFinishedClients(this);

        int lfd = listenFd.load();
        if (lfd < 0) {
            break;
        }
        struct pollfd pfd;
        pfd.fd = lfd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int pr = poll(&pfd, 1, kPollTimeoutMs);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (!running.load()) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        if (pr == 0) {
            continue;
        }
        if (pfd.revents & (POLLERR | POLLNVAL)) {
            break;
        }
        if ((pfd.revents & POLLIN) == 0) {
            continue;
        }

        while (running.load()) {
            struct sockaddr_in caddr {};
            socklen_t clen = sizeof(caddr);
            int cfd = accept(lfd, reinterpret_cast<struct sockaddr *>(&caddr), &clen);
            if (cfd < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                break;
            }
            setCloExec(cfd);
            disableSigPipeOnSocket(cfd);
            setTcpNoDelay(cfd);
            int ka = 1;
            setsockopt(cfd, SOL_SOCKET, SO_KEEPALIVE, &ka, sizeof(ka));

            auto done = std::make_shared<std::atomic<bool>>(false);
            try {
                std::thread th([this, cfd, done]() {
                    handleClient(cfd);
                    done->store(true);
                });
                registerClientThread(this, done, std::move(th));
            } catch (...) {
                close(cfd);
            }
        }
    }

    joinAllClientsFor(this);
}

void WebTermServer::handleClient(int clientFd) {
    struct FdGuard {
        int fd;
        ~FdGuard() {
            if (fd >= 0) {
                close(fd);
            }
        }
    } clientGuard { clientFd };

    // Read HTTP request headers.
    std::string req;
    req.reserve(1024);
    size_t headerEnd = std::string::npos;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);

    while (running.load() && headerEnd == std::string::npos) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return;
        }
        struct pollfd pfd;
        pfd.fd = clientFd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, kPollTimeoutMs);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (pr == 0) {
            continue;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            if ((pfd.revents & POLLIN) == 0) {
                return;
            }
        }
        char buf[2048];
        ssize_t n = recv(clientFd, buf, sizeof(buf), 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return;
        }
        if (req.size() + static_cast<size_t>(n) > kMaxHttpHeaderBytes) {
            sendHttpResponse(clientFd, "431 Request Header Fields Too Large",
                             "text/plain", "Headers too large\n", 18, true);
            return;
        }
        req.append(buf, static_cast<size_t>(n));
        headerEnd = req.find("\r\n\r\n");
    }

    if (!running.load() || headerEnd == std::string::npos) {
        return;
    }

    // Parse request line.
    size_t firstLineEnd = req.find("\r\n");
    if (firstLineEnd == std::string::npos) {
        sendHttpResponse(clientFd, "400 Bad Request", "text/plain",
                         "Bad request\n", 12, true);
        return;
    }
    std::string requestLine = req.substr(0, firstLineEnd);
    size_t sp1 = requestLine.find(' ');
    if (sp1 == std::string::npos) {
        sendHttpResponse(clientFd, "400 Bad Request", "text/plain",
                         "Bad request\n", 12, true);
        return;
    }
    size_t sp2 = requestLine.find(' ', sp1 + 1);
    if (sp2 == std::string::npos) {
        sendHttpResponse(clientFd, "400 Bad Request", "text/plain",
                         "Bad request\n", 12, true);
        return;
    }

    std::string method = requestLine.substr(0, sp1);
    std::string target = requestLine.substr(sp1 + 1, sp2 - sp1 - 1);
    size_t qpos = target.find('?');
    std::string path = (qpos == std::string::npos) ? target : target.substr(0, qpos);

    // Parse headers.
    std::string hdrUpgrade;
    std::string hdrConnection;
    std::string hdrWsKey;

    size_t pos = firstLineEnd + 2;
    while (pos < headerEnd) {
        size_t lineEnd = req.find("\r\n", pos);
        if (lineEnd == std::string::npos || lineEnd > headerEnd) {
            lineEnd = headerEnd;
        }
        std::string line = req.substr(pos, lineEnd - pos);
        size_t colon = line.find(':');
        if (colon != std::string::npos) {
            std::string key = toLowerAscii(trimAscii(line.substr(0, colon)));
            std::string val = trimAscii(line.substr(colon + 1));
            if (key == "upgrade") {
                hdrUpgrade = val;
            } else if (key == "connection") {
                hdrConnection = val;
            } else if (key == "sec-websocket-key") {
                hdrWsKey = val;
            }
        }
        pos = lineEnd + 2;
    }

    if (path == "/" || path == "/index.html") {
        if (method != "GET" && method != "HEAD") {
            sendHttpResponse(clientFd, "405 Method Not Allowed", "text/plain",
                             "Method not allowed\n", 19, true);
            return;
        }
        sendHttpResponse(clientFd, "200 OK", "text/html; charset=utf-8",
                         kIndexHtml, sizeof(kIndexHtml) - 1, method == "GET");
        return;
    }

    if (path == "/favicon.ico") {
        sendHttpResponse(clientFd, "204 No Content", "text/plain", "", 0, false);
        return;
    }

    if (path != "/ws") {
        sendHttpResponse(clientFd, "404 Not Found", "text/plain",
                         "Not found\n", 10, true);
        return;
    }

    if (method != "GET" ||
        toLowerAscii(hdrUpgrade) != "websocket" ||
        !headerContainsToken(hdrConnection, "upgrade") ||
        hdrWsKey.empty()) {
        sendHttpResponse(clientFd, "400 Bad Request", "text/plain",
                         "Invalid WebSocket handshake\n", 28, true);
        return;
    }

    bool useDtach = !dtachSock.empty();
    bool useProxy = !useDtach && !proxySock.empty();
    if (!useDtach && !useProxy) {
        sendHttpResponse(clientFd, "503 Service Unavailable", "text/plain",
                         "No session backend configured\n", 30, true);
        return;
    }

    // Complete RFC 6455 handshake.
    std::string acceptKey = computeWsAccept(hdrWsKey);
    std::string handshake =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " + acceptKey + "\r\n\r\n";
    if (!sendAll(clientFd, handshake.data(), handshake.size(), &running)) {
        return;
    }

    struct ClientCountGuard {
        std::atomic<int> &count;
        ClientCountGuard(std::atomic<int> &c) : count(c) { count.fetch_add(1); }
        ~ClientCountGuard() { count.fetch_sub(1); }
    } clientCountGuard(activeClients);

    // Preserve any pipelined bytes sent immediately after HTTP headers.
    std::vector<uint8_t> wsIn;
    if (req.size() > headerEnd + 4) {
        wsIn.assign(req.begin() + static_cast<std::ptrdiff_t>(headerEnd + 4), req.end());
    }

    // Attach to session backend.
    int backendFd = -1;
    pid_t dtachPid = -1;

    if (useDtach) {
        struct winsize ws {};
        ws.ws_col = 80;
        ws.ws_row = 24;
        pid_t pid = forkpty(&backendFd, nullptr, nullptr, &ws);
        if (pid < 0) {
            sendWsClose(clientFd, 1011);
            return;
        }
        if (pid == 0) {
            setenv("TERM", "xterm-256color", 1);
            signal(SIGPIPE, SIG_DFL);
            signal(SIGINT, SIG_DFL);
            signal(SIGTERM, SIG_DFL);
            signal(SIGHUP, SIG_DFL);
            signal(SIGWINCH, SIG_DFL);
            execlp("dtach", "dtach", "-a", dtachSock.c_str(), "-r", "winch", "-z",
                   static_cast<char *>(nullptr));
            _exit(127);
        }
        dtachPid = pid;
        setCloExec(backendFd);
    } else {
        struct sockaddr_un uaddr {};
        if (proxySock.size() >= sizeof(uaddr.sun_path)) {
            sendWsClose(clientFd, 1011);
            return;
        }
        int ufd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (ufd < 0) {
            sendWsClose(clientFd, 1011);
            return;
        }
        setCloExec(ufd);
        disableSigPipeOnSocket(ufd);
        uaddr.sun_family = AF_UNIX;
        std::memcpy(uaddr.sun_path, proxySock.c_str(), proxySock.size() + 1);
        if (connect(ufd, reinterpret_cast<struct sockaddr *>(&uaddr), sizeof(uaddr)) != 0) {
            close(ufd);
            sendWsClose(clientFd, 1011);
            return;
        }
        backendFd = ufd;
    }

    struct BackendGuard {
        int fd;
        pid_t pid;
        ~BackendGuard() {
            if (fd >= 0) {
                close(fd);
            }
            if (pid > 0) {
                terminateChildProcess(pid);
            }
        }
    } backendGuard { backendFd, dtachPid };

    auto dispatchAppMessage = [&](const std::vector<uint8_t> &msg) -> bool {
        if (msg.empty()) {
            return true;
        }
        uint8_t kind = msg[0];
        const uint8_t *body = msg.data() + 1;
        size_t bodyLen = msg.size() - 1;
        if (kind == '0') {
            if (bodyLen == 0) {
                return true;
            }
            if (useDtach) {
                return writeAllFd(backendFd, body, bodyLen, &running);
            }
            return sendProxyInput(backendFd, body, bodyLen, &running);
        }
        if (kind == '1') {
            int cols = 0;
            int rows = 0;
            if (!parseResizePayload(body, bodyLen, cols, rows)) {
                return true;
            }
            if (useDtach) {
                struct winsize ws {};
                ws.ws_col = static_cast<unsigned short>(cols);
                ws.ws_row = static_cast<unsigned short>(rows);
                ioctl(backendFd, TIOCSWINSZ, &ws);
                return true;
            }
            return sendProxyResize(backendFd, cols, rows, &running);
        }
        return true;
    };

    std::vector<uint8_t> fragBuf;
    bool inFragment = false;
    bool closeRequested = false;

    auto processWsFrames = [&]() -> bool {
        size_t pos = 0;
        while (pos < wsIn.size()) {
            if (wsIn.size() - pos < 2) {
                break;
            }
            uint8_t b0 = wsIn[pos];
            uint8_t b1 = wsIn[pos + 1];
            bool fin = (b0 & 0x80u) != 0;
            uint8_t opcode = b0 & 0x0Fu;
            bool masked = (b1 & 0x80u) != 0;
            uint64_t payloadLen = b1 & 0x7Fu;
            size_t idx = pos + 2;

            if (payloadLen == 126u) {
                if (wsIn.size() - pos < 4) {
                    break;
                }
                payloadLen = (static_cast<uint64_t>(wsIn[idx]) << 8)
                           | static_cast<uint64_t>(wsIn[idx + 1]);
                idx += 2;
            } else if (payloadLen == 127u) {
                if (wsIn.size() - pos < 10) {
                    break;
                }
                payloadLen = 0;
                for (int i = 0; i < 8; ++i) {
                    payloadLen = (payloadLen << 8) | static_cast<uint64_t>(wsIn[idx + i]);
                }
                idx += 8;
            }

            if (!masked) {
                sendWsClose(clientFd, 1002);
                closeRequested = true;
                return false;
            }
            if (payloadLen > kMaxWsPayloadBytes) {
                sendWsClose(clientFd, 1009);
                closeRequested = true;
                return false;
            }
            if (opcode >= 0x8u && (!fin || payloadLen > 125u)) {
                sendWsClose(clientFd, 1002);
                closeRequested = true;
                return false;
            }

            size_t maskLen = 4;
            size_t frameLen = (idx - pos) + maskLen + static_cast<size_t>(payloadLen);
            if (wsIn.size() - pos < frameLen) {
                break;
            }

            uint8_t maskKey[4];
            std::memcpy(maskKey, wsIn.data() + idx, 4);
            size_t dataStart = idx + 4;

            std::vector<uint8_t> payload(static_cast<size_t>(payloadLen));
            for (size_t i = 0; i < payload.size(); ++i) {
                payload[i] = static_cast<uint8_t>(wsIn[dataStart + i] ^ maskKey[i & 3u]);
            }
            pos += frameLen;

            if (opcode == 0x8u) {
                uint16_t code = 1000u;
                if (payload.size() >= 2) {
                    code = static_cast<uint16_t>(
                        (static_cast<uint16_t>(payload[0]) << 8)
                        | static_cast<uint16_t>(payload[1]));
                }
                sendWsClose(clientFd, code);
                closeRequested = true;
                return false;
            }
            if (opcode == 0x9u) {
                if (!sendWsFrame(clientFd, 0xAu, payload.data(), payload.size(), &running)) {
                    return false;
                }
                continue;
            }
            if (opcode == 0xAu) {
                continue;
            }

            if (opcode == 0x1u || opcode == 0x2u) {
                if (inFragment) {
                    sendWsClose(clientFd, 1002);
                    closeRequested = true;
                    return false;
                }
                if (fin) {
                    if (!dispatchAppMessage(payload)) {
                        return false;
                    }
                } else {
                    fragBuf = std::move(payload);
                    inFragment = true;
                }
            } else if (opcode == 0x0u) {
                if (!inFragment) {
                    sendWsClose(clientFd, 1002);
                    closeRequested = true;
                    return false;
                }
                if (fragBuf.size() + payload.size() > kMaxWsPayloadBytes) {
                    sendWsClose(clientFd, 1009);
                    closeRequested = true;
                    return false;
                }
                fragBuf.insert(fragBuf.end(), payload.begin(), payload.end());
                if (fin) {
                    inFragment = false;
                    bool ok = dispatchAppMessage(fragBuf);
                    fragBuf.clear();
                    if (!ok) {
                        return false;
                    }
                }
            } else {
                sendWsClose(clientFd, 1003);
                closeRequested = true;
                return false;
            }
        }
        if (pos > 0) {
            wsIn.erase(wsIn.begin(), wsIn.begin() + static_cast<std::ptrdiff_t>(pos));
        }
        return true;
    };

    if (!wsIn.empty() && !processWsFrames()) {
        return;
    }

    uint8_t ioBuf[16 * 1024];
    auto lastClientActivity = std::chrono::steady_clock::now();
    auto lastPingSent = lastClientActivity;
    while (running.load()) {
        struct pollfd pfds[2];
        pfds[0].fd = clientFd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = backendFd;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;

        int pr = poll(pfds, 2, kPollTimeoutMs);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        auto now = std::chrono::steady_clock::now();
        if (pr == 0) {
            if (now - lastClientActivity >= std::chrono::seconds(45)) {
                break;
            }
            if (now - lastPingSent >= std::chrono::seconds(15)) {
                lastPingSent = now;
                if (!sendWsFrame(clientFd, 0x9u, nullptr, 0, &running)) {
                    break;
                }
            }
            continue;
        }

        if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = useDtach
                ? read(backendFd, ioBuf, sizeof(ioBuf))
                : recv(backendFd, ioBuf, sizeof(ioBuf), 0);
            if (n > 0) {
                if (!sendWsFrame(clientFd, 0x2u, ioBuf, static_cast<size_t>(n), &running)) {
                    break;
                }
            } else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                sendWsClose(clientFd, 1000u);
                closeRequested = true;
                break;
            }
        }

        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = recv(clientFd, ioBuf, sizeof(ioBuf), 0);
            if (n > 0) {
                lastClientActivity = now;
                wsIn.insert(wsIn.end(), ioBuf, ioBuf + n);
                if (!processWsFrames()) {
                    break;
                }
            } else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                break;
            }
        }
    }

    if (!running.load() && !closeRequested) {
        sendWsClose(clientFd, 1001u);
    }
}

int startBuiltinPtyProxyIfNeeded() {
    const char *existing = std::getenv("TVCLAUDE_PROXY_SOCK");
    if (existing && existing[0] != '\0') {
        return -1;
    }
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        return -1;
    }

    std::string sockPath = "/tmp/tvclaude-proxy-" + std::to_string(getpid()) + ".sock";
    struct sockaddr_un addr {};
    if (sockPath.size() >= sizeof(addr.sun_path)) {
        return -1;
    }

    unlink(sockPath.c_str());
    int listenFd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listenFd < 0) {
        return -1;
    }
    setCloExec(listenFd);
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sockPath.c_str(), sockPath.size() + 1);

    if (bind(listenFd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(listenFd);
        return -1;
    }
    chmod(sockPath.c_str(), 0600);
    if (listen(listenFd, 8) != 0) {
        close(listenFd);
        unlink(sockPath.c_str());
        return -1;
    }

    struct winsize ws {};
    if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) != 0 || ws.ws_col == 0 || ws.ws_row == 0) {
        ws.ws_col = 80;
        ws.ws_row = 24;
    }

    struct termios origTerm {};
    bool hasOrigTerm = (tcgetattr(STDIN_FILENO, &origTerm) == 0);

    int ptyMaster = -1;
    pid_t childPid = forkpty(&ptyMaster, nullptr, hasOrigTerm ? &origTerm : nullptr, &ws);
    if (childPid < 0) {
        close(listenFd);
        unlink(sockPath.c_str());
        return -1;
    }

    if (childPid == 0) {
        close(listenFd);
        setenv("TVCLAUDE_PROXY_SOCK", sockPath.c_str(), 1);
        return -1;
    }

    // Parent: act as PTY proxy between local terminal, Unix socket clients, and child PTY.
    setCloExec(ptyMaster);
    setNonBlocking(listenFd, true);

    signal(SIGPIPE, SIG_IGN);
    g_proxyWinch = 0;
    g_proxyTermSig = 0;

    struct sigaction saWinch {};
    saWinch.sa_handler = proxyWinchHandler;
    sigemptyset(&saWinch.sa_mask);
    saWinch.sa_flags = 0;
    struct sigaction oldWinch {};
    sigaction(SIGWINCH, &saWinch, &oldWinch);

    struct sigaction saTerm {};
    saTerm.sa_handler = proxyTermHandler;
    sigemptyset(&saTerm.sa_mask);
    saTerm.sa_flags = 0;
    struct sigaction oldTerm {};
    struct sigaction oldHup {};
    sigaction(SIGTERM, &saTerm, &oldTerm);
    sigaction(SIGHUP, &saTerm, &oldHup);

    TermiosGuard termGuard;
    if (hasOrigTerm) {
        termGuard.fd = STDIN_FILENO;
        termGuard.saved = origTerm;
        struct termios raw = origTerm;
        cfmakeraw(&raw);
        if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) {
            termGuard.active = true;
        }
    }

    std::vector<ProxyClient> clients;
    uint8_t ioBuf[16 * 1024];
    int childStatus = 0;
    bool childReaped = false;
    bool localOpen = true;

    while (true) {
        if (g_proxyTermSig != 0) {
            int sig = static_cast<int>(g_proxyTermSig);
            g_proxyTermSig = 0;
            kill(childPid, sig);
        }

        if (g_proxyWinch != 0) {
            g_proxyWinch = 0;
            syncLocalWinsizeToPty(ptyMaster, childPid);
        }

        std::vector<struct pollfd> pfds;
        pfds.reserve(3 + clients.size());

        struct pollfd pPty {};
        pPty.fd = ptyMaster;
        pPty.events = POLLIN;
        pfds.push_back(pPty);
        size_t idxPty = 0;

        struct pollfd pListen {};
        pListen.fd = listenFd;
        pListen.events = POLLIN;
        pfds.push_back(pListen);
        size_t idxListen = 1;

        size_t idxStdin = static_cast<size_t>(-1);
        if (localOpen) {
            struct pollfd pIn {};
            pIn.fd = STDIN_FILENO;
            pIn.events = POLLIN;
            idxStdin = pfds.size();
            pfds.push_back(pIn);
        }

        size_t clientsBase = pfds.size();
        for (const ProxyClient &c : clients) {
            struct pollfd pCli {};
            pCli.fd = c.fd;
            pCli.events = POLLIN;
            if (c.outOffset < c.outBuf.size()) {
                pCli.events |= POLLOUT;
            }
            pfds.push_back(pCli);
        }

        int pr = poll(pfds.data(), pfds.size(), kPollTimeoutMs);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        // Check if child exited.
        if (!childReaped) {
            pid_t w = waitpid(childPid, &childStatus, WNOHANG);
            if (w == childPid) {
                childReaped = true;
            }
        }

        // Accept any new remote proxy clients.
        if (pfds[idxListen].revents & POLLIN) {
            while (true) {
                int cfd = accept(listenFd, nullptr, nullptr);
                if (cfd < 0) {
                    break;
                }
                setCloExec(cfd);
                setNonBlocking(cfd, true);
                disableSigPipeOnSocket(cfd);
                ProxyClient c;
                c.fd = cfd;
                clients.push_back(std::move(c));
                // Trigger SIGWINCH so Turbo Vision repaints immediately for the new client.
                kill(childPid, SIGWINCH);
            }
        }

        // Relay PTY output to local stdout and all connected remote clients.
        if (pfds[idxPty].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = read(ptyMaster, ioBuf, sizeof(ioBuf));
            if (n > 0) {
                writeAllFd(STDOUT_FILENO, ioBuf, static_cast<size_t>(n));
                for (ProxyClient &c : clients) {
                    if (c.fd >= 0) {
                        queueProxyClientOutput(c, ioBuf, static_cast<size_t>(n));
                        flushProxyClientOutput(c);
                    }
                }
            } else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                break;
            }
        }

        // Relay local stdin to PTY.
        if (localOpen && idxStdin < pfds.size() &&
            (pfds[idxStdin].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = read(STDIN_FILENO, ioBuf, sizeof(ioBuf));
            if (n > 0) {
                writeAllFd(ptyMaster, ioBuf, static_cast<size_t>(n));
            } else if (n == 0) {
                localOpen = false;
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                localOpen = false;
            }
        }

        // Handle remote proxy client reads/writes.
        for (size_t i = 0; i < clients.size(); ++i) {
            ProxyClient &c = clients[i];
            if (c.fd < 0) {
                continue;
            }
            short rev = pfds[clientsBase + i].revents;
            if (rev & POLLOUT) {
                flushProxyClientOutput(c);
            }
            if (c.fd >= 0 && (rev & (POLLIN | POLLHUP | POLLERR))) {
                ssize_t n = recv(c.fd, ioBuf, sizeof(ioBuf), 0);
                if (n > 0) {
                    c.inBuf.insert(c.inBuf.end(), ioBuf, ioBuf + n);
                    processProxyClientInput(c, ptyMaster, childPid);
                } else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    close(c.fd);
                    c.fd = -1;
                }
            }
        }

        // Remove disconnected clients; restore local size when last remote client leaves.
        size_t beforeCount = clients.size();
        clients.erase(
            std::remove_if(clients.begin(), clients.end(),
                           [](const ProxyClient &c) { return c.fd < 0; }),
            clients.end());
        if (beforeCount > 0 && clients.empty() && !childReaped) {
            syncLocalWinsizeToPty(ptyMaster, childPid);
        }

        if (childReaped && (pfds[idxPty].revents & (POLLIN | POLLHUP)) == 0) {
            break;
        }
    }

    for (ProxyClient &c : clients) {
        if (c.fd >= 0) {
            close(c.fd);
        }
    }
    close(listenFd);
    close(ptyMaster);
    unlink(sockPath.c_str());

    sigaction(SIGWINCH, &oldWinch, nullptr);
    sigaction(SIGTERM, &oldTerm, nullptr);
    sigaction(SIGHUP, &oldHup, nullptr);
    termGuard.restore();

    if (!childReaped) {
        while (waitpid(childPid, &childStatus, 0) < 0 && errno == EINTR) {
        }
    }

    if (WIFEXITED(childStatus)) {
        return WEXITSTATUS(childStatus);
    }
    if (WIFSIGNALED(childStatus)) {
        return 128 + WTERMSIG(childStatus);
    }
    return 1;
}
