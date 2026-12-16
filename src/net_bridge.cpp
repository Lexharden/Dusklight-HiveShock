// =============================================================================
// HiveShock Mod for Dusklight v2.0.0
// net_bridge.cpp — Asynchronous TCP command bridge (implementation)
//
// Implements a non-blocking TCP server on a background thread.  Commands are
// received as single-line text packets (one per connection), parsed, and
// deposited into a ThreadSafeQueue for main-thread consumption in mod_update().
//
// Copyright (c) 2026 HiveShock Contributors — MIT License
// =============================================================================
#include "net_bridge.hpp"
#include "logging.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <unordered_map>

// ---------------------------------------------------------------------------
// Platform-specific includes and helpers
// ---------------------------------------------------------------------------
#ifdef _WIN32
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX // avoid Windows.h's min()/max() macros shadowing std::min/std::max —
                          // see the matching comment in crash_handler.hpp
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <iphlpapi.h>
    #pragma comment(lib, "Iphlpapi.lib")
#else
    #include <sys/types.h>
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <netdb.h>
    #include <unistd.h>
    #include <fcntl.h>
    #include <ifaddrs.h>
    #include <sys/select.h>
#endif

namespace hiveshock {

// =============================================================================
// Construction / Destruction
// =============================================================================

NetBridge::NetBridge(Config config)
    : m_config(std::move(config))
{}

NetBridge::~NetBridge() {
    stop();
}

// =============================================================================
// closeSocket — platform-safe socket close
// =============================================================================
void NetBridge::closeSocket(SocketHandle sock) {
    if (sock == kInvalidSocket) return;
#ifdef _WIN32
    ::closesocket(sock);
#else
    ::close(sock);
#endif
}

// =============================================================================
// getLocalIPAddress — Cross-platform LAN IP discovery
//
// Windows:  Uses GetAdaptersAddresses() to enumerate NICs and picks the first
//           non-loopback IPv4 unicast address.
// POSIX:    Uses getifaddrs() for the same purpose.
// Fallback: "127.0.0.1"
// =============================================================================
std::string NetBridge::getLocalIPAddress() {
#ifdef _WIN32
    // --- Windows: GetAdaptersAddresses ---
    ULONG bufLen = 15000;
    std::vector<uint8_t> buf(bufLen);
    auto* adapters = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());

    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                  GAA_FLAG_SKIP_DNS_SERVER;
    DWORD ret = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &bufLen);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(bufLen);
        adapters = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
        ret = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &bufLen);
    }
    if (ret == NO_ERROR) {
        for (auto* a = adapters; a != nullptr; a = a->Next) {
            // Skip loopback and non-operational adapters
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            if (a->OperStatus != IfOperStatusUp) continue;

            for (auto* u = a->FirstUnicastAddress; u != nullptr; u = u->Next) {
                auto* sa = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
                if (sa->sin_family != AF_INET) continue;

                char ipStr[INET_ADDRSTRLEN]{};
                inet_ntop(AF_INET, &sa->sin_addr, ipStr, sizeof(ipStr));

                std::string ip(ipStr);
                if (ip != "127.0.0.1" && ip != "0.0.0.0") {
                    return ip;
                }
            }
        }
    }
#else
    // --- POSIX: getifaddrs ---
    struct ifaddrs* ifList = nullptr;
    if (getifaddrs(&ifList) == 0) {
        for (auto* ifa = ifList; ifa != nullptr; ifa = ifa->ifa_next) {
            if (ifa->ifa_addr == nullptr) continue;
            if (ifa->ifa_addr->sa_family != AF_INET) continue;

            auto* sa = reinterpret_cast<sockaddr_in*>(ifa->ifa_addr);
            char ipStr[INET_ADDRSTRLEN]{};
            inet_ntop(AF_INET, &sa->sin_addr, ipStr, sizeof(ipStr));

            std::string ip(ipStr);
            if (ip != "127.0.0.1" && ip != "0.0.0.0") {
                freeifaddrs(ifList);
                return ip;
            }
        }
        freeifaddrs(ifList);
    }
#endif
    return "127.0.0.1";
}

// =============================================================================
// start — Create socket, bind, listen, and launch the background thread.
// =============================================================================
bool NetBridge::startFailed(const char* what) {
    m_error = std::string(what) + " on port " + std::to_string(m_config.port);
    closeSocket(m_listenSock);
    m_listenSock = kInvalidSocket;
#ifdef _WIN32
    WSACleanup();
#endif
    return false;
}

bool NetBridge::start() {
    if (m_running.load()) return true; // already started
    m_error.clear();

#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        m_error = "Winsock is not available";
        return false;
    }
#endif

    m_listenSock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_listenSock == kInvalidSocket) {
        return startFailed("could not create a socket");
    }

    int optVal = 1;
#ifdef _WIN32
    // Windows' SO_REUSEADDR is not the POSIX one: it lets two programs listen
    // on the same port, and commands then reach either of them at random. With
    // several HiveShock games sharing port 43000 that has to be an error.
    ::setsockopt(m_listenSock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                 reinterpret_cast<const char*>(&optVal), sizeof(optVal));
#else
    // Allows an immediate rebind after a crash / fast restart.
    ::setsockopt(m_listenSock, SOL_SOCKET, SO_REUSEADDR,
                 reinterpret_cast<const char*>(&optVal), sizeof(optVal));
#endif

    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(m_config.lan ? INADDR_ANY : INADDR_LOOPBACK);
    addr.sin_port        = htons(m_config.port);

    if (::bind(m_listenSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        return startFailed("another program is already listening");
    }
    if (::listen(m_listenSock, 16) != 0) {
        return startFailed("could not listen");
    }

    // Non-blocking, so a client that gives up between select() and accept()
    // can't block the thread.
#ifdef _WIN32
    u_long mode = 1;
    ioctlsocket(m_listenSock, FIONBIO, &mode);
#else
    int flags = fcntl(m_listenSock, F_GETFL, 0);
    fcntl(m_listenSock, F_SETFL, flags | O_NONBLOCK);
#endif

    if (m_config.lan) {
        std::string localIp = getLocalIPAddress();
        DUSK_LOG_INFO("[HiveShock Net] Listening on 127.0.0.1:%u (this PC) and %s:%u (LAN/VPN)",
                      m_config.port, localIp.c_str(), m_config.port);
    } else {
        DUSK_LOG_INFO("[HiveShock Net] Listening on 127.0.0.1:%u (this PC only)", m_config.port);
    }

    m_running.store(true);
    m_thread = std::thread(&NetBridge::listenerLoop, this);

    return true;
}

// =============================================================================
// stop — Signal the thread to exit, join, and close the listen socket.
//
// Called from the game thread (menu changes), so it must be quick: every wait
// in the listener thread is sliced to 100 ms.
// =============================================================================
void NetBridge::stop() {
    if (!m_running.exchange(false)) return;

    if (m_thread.joinable()) {
        m_thread.join();
    }

    closeSocket(m_listenSock);
    m_listenSock = kInvalidSocket;

#ifdef _WIN32
    WSACleanup();
#endif
}

// =============================================================================
// pollEvents — Drain the event queue from the game thread.
// =============================================================================
void NetBridge::pollEvents(std::vector<CommandEvent>& out) {
    m_queue.tryPopAll(out);
}

NetBridge::Stats NetBridge::stats() const {
    std::lock_guard<std::mutex> lock(m_statsMutex);
    return m_stats;
}

void NetBridge::reject(const std::string& reason) {
    DUSK_LOG_WARN("[HiveShock Net] Command rejected: %s", reason.c_str());
    std::lock_guard<std::mutex> lock(m_statsMutex);
    m_stats.rejected++;
    m_stats.lastRejected = reason;
}

// =============================================================================
// Outgoing events — sent by the listener thread, one short connection each.
// =============================================================================
void NetBridge::sendEvent(std::string json) {
    if (m_running.load() && m_outgoing.size() < 32) {
        m_outgoing.push(std::move(json));
    }
}

static void setNonBlocking(SocketHandle sock) {
#ifdef _WIN32
    u_long mode = 1;
    ::ioctlsocket(sock, FIONBIO, &mode);
#else
    ::fcntl(sock, F_SETFL, ::fcntl(sock, F_GETFL, 0) | O_NONBLOCK);
#endif
}

/// Waits up to 100 ms for a socket to become readable (or writable).
static bool waitSocket(SocketHandle sock, bool forWrite) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(sock, &set);
    timeval tv{};
    tv.tv_usec = 100'000;
    const int nfds = static_cast<int>(sock) + 1; // ignored on Windows
    return ::select(nfds, forWrite ? nullptr : &set, forWrite ? &set : nullptr, nullptr, &tv) > 0;
}

void NetBridge::flushOutgoingEvents() {
    std::string line;
    while (m_running.load() && m_outgoing.tryPop(line)) {
        line.push_back('\n');
        SocketHandle sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock == kInvalidSocket) return;
        setNonBlocking(sock); // nobody may be listening: never wait for the OS connect timeout

        sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port        = htons(m_config.eventPort);
        ::connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        if (waitSocket(sock, true)) {
#ifdef MSG_NOSIGNAL
            constexpr int kSendFlags = MSG_NOSIGNAL; // no SIGPIPE if the connection was refused
#else
            constexpr int kSendFlags = 0;
#endif
#ifdef SO_NOSIGPIPE
            int noSigPipe = 1;
            ::setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof(noSigPipe));
#endif
            ::send(sock, line.data(), static_cast<int>(line.size()), kSendFlags);
        }
        closeSocket(sock);
    }
}

// =============================================================================
// listenerLoop — Background thread: select() + accept() + handleClient()
// =============================================================================
void NetBridge::listenerLoop() {
    while (m_running.load()) {
        flushOutgoingEvents();

        if (!waitSocket(m_listenSock, false)) continue; // timeout — check m_running again

        SocketHandle clientSock = ::accept(m_listenSock, nullptr, nullptr);
        if (clientSock == kInvalidSocket) continue;

        handleClient(clientSock);
        closeSocket(clientSock);
    }
}

// =============================================================================
// readLine — First line sent by a client. The time limit is for the whole
// line, so a client that trickles bytes can't hold the (only) network thread.
// =============================================================================
bool NetBridge::readLine(SocketHandle clientSock, std::string& out) const {
    constexpr auto   kTimeLimit = std::chrono::seconds(2);
    constexpr size_t kMaxLine   = 4096;

    setNonBlocking(clientSock);
    const auto deadline = std::chrono::steady_clock::now() + kTimeLimit;
    char buf[1024];
    while (m_running.load() && std::chrono::steady_clock::now() < deadline) {
        if (!waitSocket(clientSock, false)) continue;
        const int n = static_cast<int>(::recv(clientSock, buf, sizeof(buf), 0));
        if (n <= 0) break; // closed by the client: whatever arrived is the line
        out.append(buf, static_cast<size_t>(n));
        const size_t eol = out.find('\n');
        if (eol != std::string::npos) {
            out.resize(eol);
            break;
        }
        if (out.size() > kMaxLine) return false;
    }
    while (!out.empty() && (out.back() == '\r' || out.back() == ' ')) {
        out.pop_back();
    }
    return !out.empty();
}

// =============================================================================
// handleClient — Read one command from a connected client and queue it.
// =============================================================================
void NetBridge::handleClient(SocketHandle clientSock) {
    std::string raw;
    if (!readLine(clientSock, raw)) {
        reject("empty or oversized command");
        return;
    }

    CommandEvent evt;
    if (!parseCommand(raw, evt)) {
        reject("could not parse the command");
        return;
    }
    if (!m_config.token.empty() && evt.token != m_config.token) {
        reject("wrong or missing token"); // the raw text is not logged: it may hold the real token
        return;
    }
    if (m_queue.size() >= kMaxQueued) {
        reject("too many commands waiting");
        return;
    }

    DUSK_LOG_INFO("[HiveShock Net] Enqueued command: '%s' (sender='%s', amount=%u)",
                  evt.commandId.c_str(), evt.senderName.c_str(), evt.amount);
    m_queue.push(std::move(evt));
    std::lock_guard<std::mutex> lock(m_statsMutex);
    m_stats.received++;
}

// =============================================================================
// Minimal flat-JSON object reader.
//
// Reads the top-level keys of one JSON object into key -> text. String values
// are unescaped; numbers/true/false/null are kept as their raw text (so both
// {"amount":5} and {"amount":"5"} work). Nested objects/arrays are skipped, so
// a key inside a nested value or inside another string can never be mistaken
// for a top-level one. Returns false on malformed input.
// =============================================================================
static bool readJsonString(const std::string& s, size_t& i, std::string& out) {
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    out.clear();
    while (i < s.size()) {
        char c = s[i++];
        if (c == '"') return true;
        if (c != '\\') { out.push_back(c); continue; }
        if (i >= s.size()) return false;
        char e = s[i++];
        switch (e) {
        case 'n': out.push_back('\n'); break;
        case 't': out.push_back('\t'); break;
        case 'r': out.push_back('\r'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'u': {
            if (i + 4 > s.size()) return false;
            unsigned cp = 0;
            for (int k = 0; k < 4; ++k) {
                char h = s[i + k];
                cp <<= 4;
                if (h >= '0' && h <= '9') cp |= h - '0';
                else if (h >= 'a' && h <= 'f') cp |= h - 'a' + 10;
                else if (h >= 'A' && h <= 'F') cp |= h - 'A' + 10;
                else return false;
            }
            i += 4;
            out.push_back(cp < 128 ? static_cast<char>(cp) : '?'); // names are shown as printable ASCII only
            break;
        }
        default: out.push_back(e); break; // \" \\ \/
        }
    }
    return false;
}

static void skipJsonWs(const std::string& s, size_t& i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
}

static bool skipJsonNested(const std::string& s, size_t& i) {
    int depth = 0;
    while (i < s.size()) {
        char c = s[i];
        if (c == '"') {
            std::string tmp;
            if (!readJsonString(s, i, tmp)) return false;
            continue;
        }
        ++i;
        if (c == '{' || c == '[') ++depth;
        else if ((c == '}' || c == ']') && --depth == 0) return true;
    }
    return false;
}

static bool parseFlatJson(const std::string& s, std::unordered_map<std::string, std::string>& out) {
    size_t i = 0;
    skipJsonWs(s, i);
    if (i >= s.size() || s[i] != '{') return false;
    ++i;
    for (;;) {
        skipJsonWs(s, i);
        if (i < s.size() && s[i] == '}') return true;
        std::string key;
        if (!readJsonString(s, i, key)) return false;
        skipJsonWs(s, i);
        if (i >= s.size() || s[i] != ':') return false;
        ++i;
        skipJsonWs(s, i);
        if (i >= s.size()) return false;
        std::string val;
        if (s[i] == '"') {
            if (!readJsonString(s, i, val)) return false;
        } else if (s[i] == '{' || s[i] == '[') {
            if (!skipJsonNested(s, i)) return false;
        } else {
            size_t start = i;
            while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ' ' && s[i] != '\t' &&
                   s[i] != '\r' && s[i] != '\n') ++i;
            val = s.substr(start, i - start);
        }
        out.emplace(std::move(key), std::move(val)); // first occurrence wins
        skipJsonWs(s, i);
        if (i < s.size() && s[i] == ',') { ++i; continue; }
        skipJsonWs(s, i);
        return i < s.size() && s[i] == '}';
    }
}

static bool jsonNumber(const std::unordered_map<std::string, std::string>& m, const char* key, double& out) {
    auto it = m.find(key);
    if (it == m.end() || it->second.empty()) return false;
    char* end = nullptr;
    double v = std::strtod(it->second.c_str(), &end);
    if (end == it->second.c_str() || !std::isfinite(v)) return false;
    out = v;
    return true;
}

// =============================================================================
// parseCommand — Parse JSON (primary HiveShock protocol) or pipe-delimited text.
// =============================================================================
bool NetBridge::parseCommand(const std::string& raw, CommandEvent& out) {
    // Trim leading whitespace
    size_t start = 0;
    while (start < raw.size() && (raw[start] == ' ' || raw[start] == '\t' || raw[start] == '\r' || raw[start] == '\n')) {
        start++;
    }
    if (start >= raw.size()) return false;

    // Check if JSON format (starts with '{')
    if (raw[start] == '{') {
        std::string jsonStr = raw.substr(start);
        std::unordered_map<std::string, std::string> fields;
        if (!parseFlatJson(jsonStr, fields)) return false;

        std::string action;
        for (const char* k : {"action", "command", "code"}) {
            auto it = fields.find(k);
            if (it != fields.end() && !it->second.empty()) { action = it->second; break; }
        }
        if (action.empty()) return false;

        if (auto it = fields.find("token"); it != fields.end()) {
            out.token = it->second;
        }
        out.commandId = action;
        for (const char* k : {"user", "sender"}) {
            auto it = fields.find(k);
            if (it != fields.end()) { out.senderName = it->second; break; }
        }

        double val = 0.0;
        out.amount = 0;
        for (const char* k : {"value", "amount", "duration", "strength"}) {
            if (jsonNumber(fields, k, val)) {
                out.amount = static_cast<uint32_t>(std::clamp(val, 0.0, 4294967295.0));
                break;
            }
        }

        // Parsed independently - see the CommandEvent::damage comment.
        double dmgVal = 0.0;
        out.damage = jsonNumber(fields, "damage", dmgVal)
                         ? static_cast<uint32_t>(std::clamp(dmgVal, 0.0, 4294967295.0))
                         : 0;

        out.payload = jsonStr;
        out.timestamp = std::chrono::steady_clock::now();
        return true;
    }

    // Fallback: Legacy Pipe-delimited wire format: COMMAND_ID|SENDER_NAME|AMOUNT|PAYLOAD
    std::vector<std::string> parts;
    parts.reserve(4);
    std::istringstream stream(raw);
    std::string token;
    while (std::getline(stream, token, '|')) {
        parts.push_back(std::move(token));
    }

    if (parts.empty() || parts[0].empty()) return false;

    out.commandId  = parts[0];
    out.senderName = parts.size() > 1 ? parts[1] : "";

    if (parts.size() > 2) {
        try {
            out.amount = static_cast<uint32_t>(std::stoul(parts[2]));
        } catch (...) {
            out.amount = 0;
        }
    } else {
        out.amount = 0;
    }

    if (parts.size() > 3) {
        out.payload = parts[3];
        for (size_t i = 4; i < parts.size(); ++i) {
            out.payload += '|';
            out.payload += parts[i];
        }
    } else {
        out.payload = "";
    }

    out.timestamp = std::chrono::steady_clock::now();
    return true;
}

} // namespace hiveshock
