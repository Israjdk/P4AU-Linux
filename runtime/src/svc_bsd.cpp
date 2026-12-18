// bsd:u — the Switch's BSD-socket service ("nn::socket::sf::IClient"), implemented over real host sockets.
// The game's network stack talks to this service to create sockets and move data; until it existed every call
// fell to the generic IPC stub, so the game's network subsystem came up half-initialised.
//
// Command numbers and the RegisterClient contract follow Switchbrew's "Sockets services":
//   0 RegisterClient (returns 4 bytes)   1 StartMonitoring   2 Socket   14 Connect   26 Close ...
//
// This is a first cut meant to get the game through network init and into a real connection, with heavy logging:
// the raw input of each call is dumped so the exact argument/buffer layout can be read off the log and refined,
// and so the traffic a local test server must speak can be captured. Socket descriptors are mapped to host fds.
#include "ipc.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <nx/runtime.h>

namespace nx {

namespace {

std::mutex g_mtx;
std::map<int, int> g_sock;  // bsd:u descriptor -> host fd
int g_next_fd = 3;

int host_fd(int fd) {
    std::lock_guard lk(g_mtx);
    auto it = g_sock.find(fd);
    return it == g_sock.end() ? -1 : it->second;
}

// Dump the first bytes of a command's raw input, so the real argument layout is visible in the log.
void log_in(const char* tag, const IpcCtx& c, size_t max = 48) {
    size_t n = c.in_size < max ? c.in_size : max;
    char hex[48 * 3 + 1];
    int o = 0;
    for (size_t i = 0; i < n; i++) o += std::snprintf(hex + o, sizeof hex - o, "%02x ", c.in[i]);
    log("bsd:u: %s in(%zu): %s", tag, c.in_size, hex);
}

std::shared_ptr<Service> make_bsd() {
    auto s = std::make_shared<Service>("bsd:u");

    // 0 RegisterClient(LibraryConfigData, pid, transfer-mem size, copy-handle) -> 4 bytes.
    s->cmds[0] = [](IpcCtx& c) {
        log_in("RegisterClient", c);
        c.push<uint32_t>(0);  // acknowledge; refine once the expected value is known
        return 0u;
    };

    // 1 StartMonitoring(pid, pid_reserved) — no output.
    s->cmds[1] = [](IpcCtx& c) {
        log_in("StartMonitoring", c);
        return 0u;
    };

    // 2 Socket(domain, type, protocol) -> descriptor.
    s->cmds[2] = [](IpcCtx& c) {
        log_in("Socket", c, 16);
        const int domain = c.arg<int>(0), type = c.arg<int>(4), proto = c.arg<int>(8);
        // Switch AF_INET == 2 (same as BSD/Linux); map IPv4 for now, IPv6 once its value is confirmed.
        int hdomain = (domain == 2) ? AF_INET : AF_INET;
        int htype = (type == 2) ? SOCK_DGRAM : SOCK_STREAM;
        int h = ::socket(hdomain, htype, proto);
        if (h < 0) {
            log("bsd:u: Socket(%d,%d,%d) failed: %s", domain, type, proto, std::strerror(errno));
            c.push<int32_t>(-1);
            return 0u;
        }
        int fd;
        {
            std::lock_guard lk(g_mtx);
            fd = g_next_fd++;
            g_sock[fd] = h;
        }
        log("bsd:u: Socket domain=%d type=%d proto=%d -> fd %d (host %d)", domain, type, proto, fd, h);
        c.push<int32_t>(fd);
        return 0u;
    };

    // 14 Connect(fd, sockaddr*, len) -> result. sockaddr layout is a first guess; the raw input is logged.
    s->cmds[14] = [](IpcCtx& c) {
        log_in("Connect", c);
        const int fd = c.arg<int32_t>(0);
        int h = host_fd(fd);
        if (h < 0) {
            c.push<int32_t>(-1);
            return 0u;
        }
        // Guess: family u16 @4, port u16 @6 (network order), ipv4 u32 @8. Adjust from the dump if wrong.
        const uint16_t port = c.arg<uint16_t>(6);
        uint32_t addr = 0;
        std::memcpy(&addr, c.in + 8, 4);
        sockaddr_in sin{};
        sin.sin_family = AF_INET;
        sin.sin_port = port;
        std::memcpy(&sin.sin_addr, &addr, 4);
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &sin.sin_addr, ip, sizeof ip);
        log("bsd:u: Connect fd=%d -> %s:%u", fd, ip, ntohs(port));
        int r = ::connect(h, (const sockaddr*)&sin, sizeof sin);
        if (r < 0) log("bsd:u: Connect fd=%d failed: %s", fd, std::strerror(errno));
        c.push<int32_t>(r);
        return 0u;
    };

    // 26 Close(fd).
    s->cmds[26] = [](IpcCtx& c) {
        const int fd = c.arg<int32_t>(0);
        int h;
        {
            std::lock_guard lk(g_mtx);
            auto it = g_sock.find(fd);
            h = it == g_sock.end() ? -1 : it->second;
            if (it != g_sock.end()) g_sock.erase(it);
        }
        log("bsd:u: Close fd=%d (host %d)", fd, h);
        if (h >= 0) ::close(h);
        c.push<int32_t>(0);
        return 0u;
    };

    // Everything else: log the call (with its raw input) and report "not implemented" for now. The log is the
    // point here — it shows which commands the game actually needs next.
    for (int cmd : {3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 27, 28}) {
        s->cmds[cmd] = [cmd](IpcCtx& c) {
            log_in(("cmd" + std::to_string(cmd)).c_str(), c, 24);
            c.push<int32_t>(-1);
            return 0u;
        };
    }

    return s;
}

ServiceRegistrar reg_bsd("bsd:u", make_bsd);

}  // namespace

}  // namespace nx