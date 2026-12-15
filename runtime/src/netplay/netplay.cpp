// Netplay LAN (local network) implementation: UDP broadcast discovery + lockstep frame exchange.
// Two peers: one hosts (NX_NET_HOST=1), one joins (NX_NET_JOIN=<host IP>).
// Both must have the same game version and deterministic mode enabled (same seed).

#include "netplay.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <nx/runtime.h>
#include "determinism.h"
#include "hid_input.h"
#include "platform.h"

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
using sock_t = SOCKET;
constexpr sock_t INVALID_SOCK = INVALID_SOCKET;
#define sock_close(s) closesocket(s)
#define sock_errno() WSAGetLastError()
#define sock_strerror(e) std::to_string(e).c_str()
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <net/if.h>
#include <ifaddrs.h>
using sock_t = int;
constexpr sock_t INVALID_SOCK = -1;
#define sock_close(s) close(s)
#define sock_errno() errno
#define sock_strerror(e) strerror(e)
#endif

namespace nx::netplay {

namespace {

constexpr uint16_t kPort = 27015;
constexpr uint32_t kMagic = 0x4E584E50;  // "NXNP"
constexpr uint8_t kMsgDiscover = 1;       // host -> broadcast
constexpr uint8_t kMsgJoin = 2;           // client -> host
constexpr uint8_t kMsgAccept = 3;         // host -> client
constexpr uint8_t kMsgInput = 4;          // frame input exchange
constexpr uint8_t kMsgPing = 5;
constexpr uint8_t kMsgStateHash = 6;      // desync check
constexpr uint8_t kMsgDisconnect = 7;

struct MsgHdr {
    uint32_t magic;
    uint8_t type;
    uint8_t _pad[3];
    uint32_t seq;
    uint32_t frame;
};

struct DiscoverMsg {
    MsgHdr hdr;
    uint64_t seed;
    char version[32];
};

struct JoinMsg {
    MsgHdr hdr;
    uint64_t seed;
    char name[32];
};

struct AcceptMsg {
    MsgHdr hdr;
    uint64_t seed;
    uint8_t player_id;  // 0 = host (P1), 1 = client (P2)
};

struct InputMsg {
    MsgHdr hdr;
    uint64_t buttons;
    int32_t lx, ly, rx, ry;
};

struct StateHashMsg {
    MsgHdr hdr;
    uint64_t hash;
};

// State
std::atomic<bool> g_active{false};
std::atomic<bool> g_host{false};
std::atomic<int> g_my_player{-1};  // 0 = P1 (host), 1 = P2 (client)
std::atomic<uint64_t> g_session_seed{0};
std::atomic<uint32_t> g_local_seq{0};
std::atomic<uint32_t> g_remote_seq{0};
std::atomic<uint64_t> g_last_input_frame{0};
std::atomic<bool> g_desync{false};

sock_t g_sock = INVALID_SOCK;
sockaddr_in g_peer_addr{};
std::thread g_net_thread;
std::mutex g_net_mtx;
bool g_net_stop = false;

std::mutex g_input_mtx;
struct PendingInput {
    uint64_t frame;
    uint64_t buttons;
    int32_t lx, ly, rx, ry;
};
std::vector<PendingInput> g_pending_inputs;  // inputs received from peer, sorted by frame

// --- socket helpers ---
bool sock_init() {
#if defined(_WIN32)
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
#else
    return true;
#endif
}

void sock_cleanup() {
#if defined(_WIN32)
    WSACleanup();
#endif
}

sock_t sock_create_udp() {
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCK) return INVALID_SOCK;
    int opt = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));
    // Broadcast
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char*)&opt, sizeof(opt));
    // Non-blocking
#if defined(_WIN32)
    u_long mode = 1;
    ioctlsocket(s, FIONBIO, &mode);
#else
    fcntl(s, F_SETFL, O_NONBLOCK);
#endif
    return s;
}

bool sock_bind(sock_t s, uint16_t port) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);
    return bind(s, (sockaddr*)&addr, sizeof(addr)) == 0;
}

void sock_send(sock_t s, const sockaddr_in& to, const void* data, size_t len) {
    sendto(s, (const char*)data, len, 0, (const sockaddr*)&to, sizeof(to));
}

bool sock_recv(sock_t s, void* data, size_t max, sockaddr_in* from) {
    socklen_t from_len = sizeof(sockaddr_in);
    int n = recvfrom(s, (char*)data, max, 0, (sockaddr*)from, &from_len);
    return n > 0 && (size_t)n <= max;
}

std::string sock_addr_str(const sockaddr_in& addr) {
    char buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &addr.sin_addr, buf, sizeof(buf));
    return std::string(buf) + ":" + std::to_string(ntohs(addr.sin_port));
}

uint64_t gen_seed() {
    std::random_device rd;
    std::mt19937_64 gen(rd() ^ (uint64_t)std::chrono::high_resolution_clock::now().time_since_epoch().count());
    return gen();
}

// --- network thread ---
void net_thread() {
    log("netplay: network thread started");

    char buf[2048];
    sockaddr_in from{};
    uint32_t last_ping = 0;

    while (!g_net_stop) {
        // Receive
        while (sock_recv(g_sock, buf, sizeof(buf), &from)) {
            MsgHdr* hdr = (MsgHdr*)buf;
            if (hdr->magic != kMagic) continue;

            switch (hdr->type) {
            case kMsgDiscover: {
                if (!g_host.load()) break;
                DiscoverMsg* dm = (DiscoverMsg*)buf;
                log("netplay: discover from %s (seed=%llu)", sock_addr_str(from).c_str(), (unsigned long long)dm->seed);
                // Send accept
                AcceptMsg am{};
                am.hdr.magic = kMagic;
                am.hdr.type = kMsgAccept;
                am.hdr.seq = g_local_seq++;
                am.hdr.frame = 0;
                am.seed = g_session_seed.load();
                am.player_id = 1;  // client is P2
                sock_send(g_sock, from, &am, sizeof(am));
                // Store peer
                g_peer_addr = from;
                g_remote_seq = 0;
                break;
            }
            case kMsgJoin: {
                if (!g_host.load()) break;
                JoinMsg* jm = (JoinMsg*)buf;
                log("netplay: join from %s (seed=%llu)", sock_addr_str(from).c_str(), (unsigned long long)jm->seed);
                // Send accept
                AcceptMsg am{};
                am.hdr.magic = kMagic;
                am.hdr.type = kMsgAccept;
                am.hdr.seq = g_local_seq++;
                am.hdr.frame = 0;
                am.seed = g_session_seed.load();
                am.player_id = 1;
                sock_send(g_sock, from, &am, sizeof(am));
                g_peer_addr = from;
                g_remote_seq = 0;
                g_active = true;
                break;
            }
            case kMsgAccept: {
                if (g_host.load()) break;
                AcceptMsg* am = (AcceptMsg*)buf;
                log("netplay: accepted by host %s, my player=%u, seed=%llu",
                    sock_addr_str(from).c_str(), (unsigned)am->player_id, (unsigned long long)am->seed);
                g_session_seed = am->seed;
                g_my_player = am->player_id;
                g_peer_addr = from;
                g_remote_seq = 0;
                g_active = true;
                det::start_session(am->seed);
                break;
            }
            case kMsgInput: {
                InputMsg* im = (InputMsg*)buf;
                if (im->hdr.frame <= g_last_input_frame.load()) break;  // stale
                std::lock_guard lk(g_input_mtx);
                PendingInput pi{im->hdr.frame, im->buttons, im->lx, im->ly, im->rx, im->ry};
                auto it = std::lower_bound(g_pending_inputs.begin(), g_pending_inputs.end(), pi.frame,
                    [](const PendingInput& a, uint64_t f) { return a.frame < f; });
                g_pending_inputs.insert(it, pi);
                g_remote_seq = im->hdr.seq;
                break;
            }
            case kMsgStateHash: {
                StateHashMsg* sh = (StateHashMsg*)buf;
                uint64_t local_hash = nx::netplay::state_hash();
                // Only check desync if both hashes are non-zero (valid battle state)
                if (sh->hash != 0 && local_hash != 0 && sh->hash != local_hash) {
                    log("netplay: DESYNC at frame %u! local=%016llx remote=%016llx",
                        sh->hdr.frame, (unsigned long long)local_hash, (unsigned long long)sh->hash);
                    g_desync = true;
                }
                break;
            }
            case kMsgPing:
                // Reply with ping
                {
                    MsgHdr ph{kMagic, kMsgPing, {0}, g_local_seq++, 0};
                    sock_send(g_sock, from, &ph, sizeof(ph));
                }
                break;
            case kMsgDisconnect:
                log("netplay: peer disconnected");
                g_active = false;
                break;
            }
        }

        // Send our input every frame
        if (g_active.load() && g_peer_addr.sin_port != 0) {
            nx::plat::PadState p = nx::hid::read_local(g_my_player.load());
            InputMsg im{};
            im.hdr.magic = kMagic;
            im.hdr.type = kMsgInput;
            im.hdr.seq = g_local_seq++;
            im.hdr.frame = g_frame.load();
            im.buttons = p.buttons;
            im.lx = p.lx;
            im.ly = p.ly;
            im.rx = p.rx;
            im.ry = p.ry;
            sock_send(g_sock, g_peer_addr, &im, sizeof(im));

            // Send state hash every 60 frames, but only after frame 300 (5 seconds) to allow battle to start
            if (g_active.load() && g_frame.load() >= 300 && g_frame.load() % 60 == 0) {
                StateHashMsg sh{};
                sh.hdr.magic = kMagic;
                sh.hdr.type = kMsgStateHash;
                sh.hdr.seq = g_local_seq++;
                sh.hdr.frame = g_frame.load();
                sh.hash = nx::netplay::state_hash();
                sock_send(g_sock, g_peer_addr, &sh, sizeof(sh));
            }
        }

        // Ping every 2 seconds
        uint32_t now = (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (now - last_ping > 2000 && g_peer_addr.sin_port != 0) {
            last_ping = now;
            MsgHdr ph{kMagic, kMsgPing, {0}, g_local_seq++, 0};
            sock_send(g_sock, g_peer_addr, &ph, sizeof(ph));
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    sock_close(g_sock);
    g_sock = INVALID_SOCK;
    log("netplay: network thread stopped");
}

}  // namespace

// --- public API ---
void start() {
    if (!sock_init()) {
        log("netplay: socket init failed");
        return;
    }

    const char* host_env = std::getenv("NX_NET_HOST");
    const char* join_env = std::getenv("NX_NET_JOIN");

    if (!host_env && !join_env) {
        log("netplay: no NX_NET_HOST or NX_NET_JOIN, offline mode");
        return;
    }

    g_host = (host_env && host_env[0] == '1');
    g_session_seed = gen_seed();
    g_my_player = g_host ? 0 : -1;  // host is P1, client gets assigned on accept

    // Create socket
    g_sock = sock_create_udp();
    if (g_sock == INVALID_SOCK) {
        log("netplay: socket creation failed");
        return;
    }
    // Host binds to fixed port for discovery; client uses ephemeral port
    uint16_t bind_port = g_host ? kPort : 0;
    if (!sock_bind(g_sock, bind_port)) {
        log("netplay: bind failed on port %u", bind_port);
        sock_close(g_sock);
        g_sock = INVALID_SOCK;
        return;
    }

    log("netplay: %s on port %u, seed=%llu",
        g_host ? "hosting" : "joining", kPort, (unsigned long long)g_session_seed.load());

    if (g_host) {
        // Host starts deterministic mode immediately with its seed
        det::start_session(g_session_seed.load());
        // Enable broadcast discovery
        g_net_stop = false;
        g_net_thread = std::thread(net_thread);
        // Broadcast presence every 2 seconds
        log("netplay: broadcasting for peers...");
    } else {
        // Client: send join to host IP
        g_net_stop = false;
        g_net_thread = std::thread(net_thread);

        sockaddr_in host_addr{};
        host_addr.sin_family = AF_INET;
        host_addr.sin_port = htons(kPort);
        if (inet_pton(AF_INET, join_env, &host_addr.sin_addr) != 1) {
            log("netplay: invalid host IP: %s", join_env);
            g_net_stop = true;
            if (g_net_thread.joinable()) g_net_thread.join();
            return;
        }
        g_peer_addr = host_addr;

        JoinMsg jm{};
        jm.hdr.magic = kMagic;
        jm.hdr.type = kMsgJoin;
        jm.hdr.seq = g_local_seq++;
        jm.hdr.frame = 0;
        jm.seed = g_session_seed.load();
        std::snprintf(jm.name, sizeof(jm.name), "Player2");

        // Client waits for accept before booting the game (so both use the same seed from frame 0).
        // Re-send the join every 500 ms in case the first one arrives before the host is listening.
        const uint64_t timeout_ns = 10'000'000'000ull;  // 10 seconds
        const uint64_t resend_ns = 500'000'000ull;       // 500 ms between retries
        uint64_t t0 = plat::monotonic_ns();
        uint64_t last_send = 0;
        sock_send(g_sock, host_addr, &jm, sizeof(jm));
        last_send = t0;
        log("netplay: sent join to %s", join_env);
        while (!g_active.load() && plat::monotonic_ns() - t0 < timeout_ns) {
            uint64_t now = plat::monotonic_ns();
            if (now - last_send >= resend_ns) {
                sock_send(g_sock, host_addr, &jm, sizeof(jm));
                last_send = now;
                log("netplay: re-sent join to %s", join_env);
            }
            plat::sleep_ns(10'000'000);  // 10 ms
        }
        if (!g_active.load()) {
            log("netplay: timeout waiting for host accept");
            g_net_stop = true;
            if (g_net_thread.joinable()) g_net_thread.join();
            return;
        }
        // Apply the session seed (host's seed) for deterministic mode
        det::start_session(g_session_seed.load());
        log("netplay: client accepted, deterministic mode on with seed %llu", (unsigned long long)g_session_seed.load());
    }
}

bool active() {
    return g_active.load();
}

void on_frame() {
    if (!g_active.load()) return;

    // Feed remote input to player 2 (if host) or player 1 (if client)
    int remote_player = g_host ? 1 : 0;
    uint64_t current_frame = g_frame.load();

    std::lock_guard lk(g_input_mtx);
    while (!g_pending_inputs.empty() && g_pending_inputs.front().frame <= current_frame) {
        const auto& pi = g_pending_inputs.front();
        nx::plat::PadState p{};
        p.buttons = pi.buttons;
        p.lx = pi.lx;
        p.ly = pi.ly;
        p.rx = pi.rx;
        p.ry = pi.ry;
        hid::set_remote_input(remote_player, pi.frame, p);
        g_last_input_frame = pi.frame;
        g_pending_inputs.erase(g_pending_inputs.begin());
    }

    // Check for desync
    if (g_desync.load()) {
        log("netplay: desync detected, stopping");
        g_active = false;
    }
}

}  // namespace nx::netplay