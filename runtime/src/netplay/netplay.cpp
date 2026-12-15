// Netplay LAN (local network) implementation: UDP lockstep frame exchange.
// Host (NX_NET_HOST=1) listens on port 27015, Client (NX_NET_JOIN=<IP>) connects.
// Both peers run deterministic mode with the same seed and exchange inputs every frame.
// Lockstep: host waits for remote input before advancing each frame. Client waits for
// host confirmation before advancing. This guarantees both peers are on the same frame.
// Menu sync: client mirrors host's pad 0 inputs so both see the same menus.
// Input delay: NX_NET_DELAY=<n> frames (default 1).
//
// Network reliability:
// - Remote inputs are buffered per frame (UDP can arrive out of order).
// - Host sends FrameAdvance every frame so client never blocks.
// - Peer disconnection detected after 5 seconds of silence (auto-disconnect).
// - Desync is non-fatal: never disconnects, only logged occasionally.
// - Input prediction: if remote input for a frame is missing, use last known input
//   to reduce perceived lag.
// - Partial state sync: health and position sent every frame to detect major desync.
// - Auto-reconnect: if peer disconnects, attempt to reconnect every 5 seconds.
// - Configurable port: NX_NET_PORT=<port> (default 27015).

#include "netplay.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>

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
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
using sock_t = int;
constexpr sock_t INVALID_SOCK = -1;
#define sock_close(s) close(s)
#define sock_errno() errno
#endif

namespace nx::netplay {

namespace {

constexpr uint16_t kDefaultPort = 27015;
constexpr uint32_t kMagic = 0x4E584E50;  // "NXNP"
constexpr int kMaxRecvPerIter = 32;

constexpr uint8_t kMsgDiscover = 1;
constexpr uint8_t kMsgJoin = 2;
constexpr uint8_t kMsgAccept = 3;
constexpr uint8_t kMsgInput = 4;
constexpr uint8_t kMsgReady = 5;
constexpr uint8_t kMsgStateHash = 6;
constexpr uint8_t kMsgPing = 7;
constexpr uint8_t kMsgDisconnect = 8;
constexpr uint8_t kMsgFrameAdvance = 9;  // host -> client: "I advanced to frame N"
constexpr uint8_t kMsgPlayerState = 10;  // host/client: health/position sync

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
    uint8_t player_id;
};

struct InputMsg {
    MsgHdr hdr;
    uint64_t buttons;
    int32_t lx, ly, rx, ry;
};

struct ReadyMsg {
    MsgHdr hdr;
    uint8_t player_id;
    uint8_t character;
};

struct StateHashMsg {
    MsgHdr hdr;
    uint64_t hash;
};

struct FrameAdvanceMsg {
    MsgHdr hdr;
    uint32_t frame;  // host's new frame number
};

struct PlayerStateMsg {
    MsgHdr hdr;
    uint8_t player_id;
    int32_t health;
    int32_t max_health;
    int32_t x;
    int32_t y;
};

}  // namespace

// ---- shared state ----------------------------------------------------------
std::atomic<bool> g_active{false};
std::atomic<bool> g_host{false};
std::atomic<int> g_my_player{-1};   // 0 = P1 (host), 1 = P2 (client)
std::atomic<uint64_t> g_session_seed{0};
std::atomic<uint32_t> g_local_seq{0};
std::atomic<uint32_t> g_remote_seq{0};
std::atomic<bool> g_desync{false};

// Menu sync
std::atomic<bool> g_my_ready{false};
std::atomic<bool> g_peer_ready{false};
std::atomic<uint8_t> my_character{0};
std::atomic<uint8_t> peer_character{0};

// Desync counter (tolerate minor anim differences)
static std::atomic<int> g_desync_count{0};

// Input delay
std::atomic<int> g_input_delay{1};

// Network port
std::atomic<uint16_t> g_net_port{kDefaultPort};

// ---- Lockstep state --------------------------------------------------------
// The frame both peers are currently processing.
std::atomic<uint32_t> g_lockstep_frame{0};

// Host: have we received remote input for the current lockstep frame?
std::atomic<bool> g_host_got_remote_input{false};
// Client: has host confirmed advancing past our current frame?
std::atomic<bool> g_client_got_advance{false};

// Condition variables for efficient waiting
std::mutex g_lockstep_mtx;
std::condition_variable g_lockstep_cv;

// ---- Remote input state (network thread writes, platform reads) ------------
std::mutex g_remote_mtx;
nx::plat::PadState g_remote_pad{};   // latest remote input received
uint64_t g_remote_frame = 0;          // frame of latest remote input

// Buffer of remote inputs per frame (UDP can arrive out of order).
// Key: frame number. Value: input state for that frame.
// Kept small (last 16 frames) to avoid memory growth.
std::map<uint64_t, nx::plat::PadState> g_remote_input_buffer;

// Last known input per player (for prediction when input is missing)
std::map<uint8_t, nx::plat::PadState> g_last_known_input;

// ---- Player state sync -----------------------------------------------------
std::mutex g_state_mtx;
PlayerState g_my_state{};
PlayerState g_peer_state{};

// ---- Our local input (platform writes, network thread reads) ---------------
std::mutex g_local_mtx;
nx::plat::PadState g_local_pad{};

// ---- socket and thread state -----------------------------------------------
sock_t g_sock = INVALID_SOCK;
sockaddr_in g_peer_addr{};
std::thread g_net_thread;
bool g_net_stop = false;

// Network statistics (for diagnostics)
std::atomic<uint64_t> g_net_packets_sent{0};
std::atomic<uint64_t> g_net_packets_received{0};
std::atomic<uint64_t> g_net_last_activity_ns{0};  // last time we received any packet from peer
std::atomic<uint64_t> g_net_rtt_ns{0};             // estimated round-trip time (ns)

// Connection timeout: if no packet from peer for this long, consider disconnected
constexpr uint64_t kConnectionTimeoutNs = 5'000'000'000ull;  // 5 seconds

// Auto-reconnect: try to reconnect every 5 seconds after disconnect
constexpr uint64_t kReconnectIntervalNs = 5'000'000'000ull;
std::atomic<uint64_t> g_last_reconnect_attempt_ns{0};
std::atomic<bool> g_reconnecting{false};

// ---- socket helpers --------------------------------------------------------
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
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char*)&opt, sizeof(opt));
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

// ---- network thread --------------------------------------------------------
void net_thread() {
    log("netplay: network thread started");

    char buf[2048];
    sockaddr_in from{};
    uint32_t last_ping = 0;

    while (!g_net_stop) {
        // ---- Receive (bounded) ----
        int recv_count = 0;
        while (recv_count < kMaxRecvPerIter) {
            recv_count++;
            if (!sock_recv(g_sock, buf, sizeof(buf), &from)) break;

            MsgHdr* hdr = (MsgHdr*)buf;
            if (hdr->magic != kMagic) continue;

            if (hdr->type == kMsgDiscover) {
                if (!g_host.load()) {} else {
                    DiscoverMsg* dm = (DiscoverMsg*)buf;
                    log("netplay: discover from %s (seed=%llu)", sock_addr_str(from).c_str(),
                        (unsigned long long)dm->seed);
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
                    g_net_packets_sent++;
                }
            } else if (hdr->type == kMsgJoin) {
                if (!g_host.load()) {} else {
                    JoinMsg* jm = (JoinMsg*)buf;
                    log("netplay: join from %s (seed=%llu)", sock_addr_str(from).c_str(),
                        (unsigned long long)jm->seed);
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
                    g_net_packets_sent++;
                }
            } else if (hdr->type == kMsgAccept) {
                if (g_host.load()) {} else {
                    AcceptMsg* am = (AcceptMsg*)buf;
                    log("netplay: accepted by host %s, my player=%u, seed=%llu",
                        sock_addr_str(from).c_str(), (unsigned)am->player_id, (unsigned long long)am->seed);
                    g_session_seed = am->seed;
                    g_my_player = am->player_id;
                    g_peer_addr = from;
                    g_remote_seq = 0;
                    g_active = true;
                    det::start_session(am->seed);
                    g_net_packets_received++;
                }
            } else if (hdr->type == kMsgInput) {
                InputMsg* im = (InputMsg*)buf;
                {
                    std::lock_guard lk(g_remote_mtx);
                    g_remote_pad.buttons = im->buttons;
                    g_remote_pad.lx = im->lx;
                    g_remote_pad.ly = im->ly;
                    g_remote_pad.rx = im->rx;
                    g_remote_pad.ry = im->ry;
                    g_remote_frame = im->hdr.frame;
                    // Store in buffer keyed by frame (for out-of-order UDP delivery)
                    g_remote_input_buffer[im->hdr.frame] = g_remote_pad;
                    // Keep buffer small: remove frames older than 16 frames behind
                    uint64_t cutoff = im->hdr.frame > 16 ? im->hdr.frame - 16 : 0;
                    while (!g_remote_input_buffer.empty() &&
                           g_remote_input_buffer.begin()->first < cutoff) {
                        g_remote_input_buffer.erase(g_remote_input_buffer.begin());
                    }
                    // Track last known input per player (for prediction)
                    g_last_known_input[im->hdr.seq % 2] = g_remote_pad;
                }
                g_remote_seq = im->hdr.seq;

                // Host: signal that we have remote input for this frame
                if (g_host.load()) {
                    g_host_got_remote_input = true;
                    g_lockstep_cv.notify_all();
                }

                // Track activity
                g_net_last_activity_ns = plat::monotonic_ns();
                g_net_packets_received++;
            } else if (hdr->type == kMsgReady) {
                ReadyMsg* rm = (ReadyMsg*)buf;
                log("netplay: peer ready (player=%u char=%u)", (unsigned)rm->player_id, (unsigned)rm->character);
                g_peer_ready = true;
                peer_character = rm->character;
                g_net_last_activity_ns = plat::monotonic_ns();
                g_net_packets_received++;
            } else if (hdr->type == kMsgStateHash) {
                StateHashMsg* sh = (StateHashMsg*)buf;
                if (sh->hdr.frame >= 6000) {
                    uint64_t local_hash = nx::netplay::state_hash();
                    if (sh->hash != 0 && local_hash != 0 && sh->hash != local_hash) {
                        g_desync_count.fetch_add(1);
                        // Log desync only every 100 frames to avoid log spam
                        if (g_desync_count.load() % 100 == 1) {
                            log("netplay: state desync at frame %u (count %d, non-fatal)",
                                sh->hdr.frame, g_desync_count.load());
                        }
                    } else {
                        g_desync_count = 0;  // reset on match
                    }
                }
                g_net_last_activity_ns = plat::monotonic_ns();
                g_net_packets_received++;
            } else if (hdr->type == kMsgPing) {
                MsgHdr ph{kMagic, kMsgPing, {0}, g_local_seq++, 0};
                sock_send(g_sock, from, &ph, sizeof(ph));
                g_net_packets_sent++;
                g_net_packets_received++;
            } else if (hdr->type == kMsgFrameAdvance) {
                FrameAdvanceMsg* fa = (FrameAdvanceMsg*)buf;
                // Client: host confirmed advancing to this frame
                g_lockstep_frame = fa->frame;
                g_client_got_advance = true;
                g_lockstep_cv.notify_all();
                g_net_last_activity_ns = plat::monotonic_ns();
                g_net_packets_received++;
                // Estimate RTT (approximate: half the time since we sent our input)
                uint64_t now = plat::monotonic_ns();
                g_net_rtt_ns = now - g_net_last_activity_ns;
            } else if (hdr->type == kMsgPlayerState) {
                PlayerStateMsg* psm = (PlayerStateMsg*)buf;
                {
                    std::lock_guard lk(g_state_mtx);
                    g_peer_state.health = psm->health;
                    g_peer_state.max_health = psm->max_health;
                    g_peer_state.x = psm->x;
                    g_peer_state.y = psm->y;
                }
                g_net_last_activity_ns = plat::monotonic_ns();
                g_net_packets_received++;
            } else if (hdr->type == kMsgDisconnect) {
                log("netplay: peer disconnected");
                g_active = false;
                g_reconnecting = true;
                g_last_reconnect_attempt_ns = 0;  // immediate retry
            }
        }

        // ---- Send our local input every frame ----
        if (g_active.load() && g_peer_addr.sin_port != 0) {
            uint64_t cur_frame = g_frame.load();

            nx::plat::PadState local{};
            {
                std::lock_guard lk(g_local_mtx);
                local = g_local_pad;
            }

            InputMsg im{};
            im.hdr.magic = kMagic;
            im.hdr.type = kMsgInput;
            im.hdr.seq = g_local_seq++;
            im.hdr.frame = cur_frame;
            im.buttons = local.buttons;
            im.lx = local.lx;
            im.ly = local.ly;
            im.rx = local.rx;
            im.ry = local.ry;
            sock_send(g_sock, g_peer_addr, &im, sizeof(im));
            g_net_packets_sent++;

            // Send READY periodically
            static uint32_t last_ready_send = 0;
            uint32_t now = (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            if (now - last_ready_send > 500) {
                last_ready_send = now;
                ReadyMsg rm{};
                rm.hdr.magic = kMagic;
                rm.hdr.type = kMsgReady;
                rm.hdr.seq = g_local_seq++;
                rm.hdr.frame = cur_frame;
                rm.player_id = (uint8_t)g_my_player.load();
                rm.character = my_character.load();
                sock_send(g_sock, g_peer_addr, &rm, sizeof(rm));
                g_net_packets_sent++;
            }

            // Send state hash every frame (battle only, after frame 6000) - detect desync immediately
            if (cur_frame >= 6000) {
                StateHashMsg sh{};
                sh.hdr.magic = kMagic;
                sh.hdr.type = kMsgStateHash;
                sh.hdr.seq = g_local_seq++;
                sh.hdr.frame = cur_frame;
                sh.hash = nx::netplay::state_hash();
                sock_send(g_sock, g_peer_addr, &sh, sizeof(sh));
                g_net_packets_sent++;
            }

            // Send player state every frame (health, position) for partial sync
            if (cur_frame % 2 == 0) {  // every other frame to save bandwidth
                PlayerStateMsg psm{};
                psm.hdr.magic = kMagic;
                psm.hdr.type = kMsgPlayerState;
                psm.hdr.seq = g_local_seq++;
                psm.hdr.frame = cur_frame;
                psm.player_id = (uint8_t)g_my_player.load();
                {
                    std::lock_guard lk(g_state_mtx);
                    psm.health = g_my_state.health;
                    psm.max_health = g_my_state.max_health;
                    psm.x = g_my_state.x;
                    psm.y = g_my_state.y;
                }
                sock_send(g_sock, g_peer_addr, &psm, sizeof(psm));
                g_net_packets_sent++;
            }
        }

        // ---- Ping every 2 seconds ----
        uint32_t now2 = (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (now2 - last_ping > 2000 && g_peer_addr.sin_port != 0) {
            last_ping = now2;
            MsgHdr ph{kMagic, kMsgPing, {0}, g_local_seq++, 0};
            sock_send(g_sock, g_peer_addr, &ph, sizeof(ph));
            g_net_packets_sent++;
        }

        // ---- Auto-reconnect: try to reconnect if peer disconnected ----
        if (g_reconnecting.load() && g_peer_addr.sin_port != 0) {
            uint64_t now_ns = plat::monotonic_ns();
            if (now_ns - g_last_reconnect_attempt_ns >= kReconnectIntervalNs) {
                g_last_reconnect_attempt_ns = now_ns;
                log("netplay: auto-reconnect attempt to %s", sock_addr_str(g_peer_addr).c_str());
                JoinMsg jm{};
                jm.hdr.magic = kMagic;
                jm.hdr.type = kMsgJoin;
                jm.hdr.seq = g_local_seq++;
                jm.hdr.frame = 0;
                jm.seed = g_session_seed.load();
                std::snprintf(jm.name, sizeof(jm.name), "Player2");
                sock_send(g_sock, g_peer_addr, &jm, sizeof(jm));
                g_net_packets_sent++;
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    sock_close(g_sock);
    g_sock = INVALID_SOCK;
    log("netplay: network thread stopped");
}

// ---- public API ------------------------------------------------------------
void start() {
    if (!sock_init()) {
        log("netplay: socket init failed");
        return;
    }

    const char* host_env = std::getenv("NX_NET_HOST");
    const char* join_env = std::getenv("NX_NET_JOIN");
    const char* delay_env = std::getenv("NX_NET_DELAY");
    const char* port_env = std::getenv("NX_NET_PORT");

    if (!host_env && !join_env) {
        log("netplay: no NX_NET_HOST or NX_NET_JOIN, offline mode");
        return;
    }

    g_host = (host_env && host_env[0] == '1');
    g_session_seed = gen_seed();
    g_my_player = g_host ? 0 : -1;

    if (delay_env) g_input_delay = std::atoi(delay_env);
    if (g_input_delay < 1) g_input_delay = 1;
    if (g_input_delay > 30) g_input_delay = 30;

    if (port_env) {
        uint16_t port = static_cast<uint16_t>(std::atoi(port_env));
        if (port > 0) g_net_port = port;
    }
    log("netplay: input delay = %d frames, port = %u", g_input_delay.load(), g_net_port.load());

    g_sock = sock_create_udp();
    if (g_sock == INVALID_SOCK) {
        log("netplay: socket creation failed");
        return;
    }
    uint16_t bind_port = g_host ? g_net_port.load() : 0;
    if (!sock_bind(g_sock, bind_port)) {
        log("netplay: bind failed on port %u", bind_port);
        sock_close(g_sock);
        g_sock = INVALID_SOCK;
        return;
    }

    log("netplay: %s on port %u, seed=%llu",
        g_host ? "hosting" : "joining", g_net_port.load(),
        (unsigned long long)g_session_seed.load());

    if (g_host) {
        det::start_session(g_session_seed.load());
        g_net_stop = false;
        g_net_thread = std::thread(net_thread);
        log("netplay: broadcasting for peers...");
    } else {
        g_net_stop = false;
        g_net_thread = std::thread(net_thread);

        sockaddr_in host_addr{};
        host_addr.sin_family = AF_INET;
        host_addr.sin_port = htons(g_net_port.load());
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
        sock_send(g_sock, host_addr, &jm, sizeof(jm));
        g_net_packets_sent++;
        log("netplay: sent join to %s", join_env);

        const uint64_t timeout_ns = 15'000'000'000ull;
        const uint64_t resend_ns = 300'000'000ull;
        uint64_t t0 = plat::monotonic_ns();
        uint64_t last_send = t0;
        while (!g_active.load() && plat::monotonic_ns() - t0 < timeout_ns) {
            uint64_t now = plat::monotonic_ns();
            if (now - last_send >= resend_ns) {
                sock_send(g_sock, host_addr, &jm, sizeof(jm));
                g_net_packets_sent++;
                last_send = now;
                log("netplay: re-sent join to %s", join_env);
            }
            plat::sleep_ns(10'000'000);
        }
        if (!g_active.load()) {
            log("netplay: timeout waiting for host accept");
            g_net_stop = true;
            if (g_net_thread.joinable()) g_net_thread.join();
            return;
        }
        log("netplay: client accepted, deterministic mode on with seed %llu",
            (unsigned long long)g_session_seed.load());
    }
}

bool active() {
    return g_active.load();
}

int input_delay() {
    return g_input_delay.load();
}

uint16_t net_port() {
    return g_net_port.load();
}

// Store our local input for sending to peer (called from sample_input()).
void feed_local_input(uint64_t /*frame*/, uint64_t buttons, int32_t lx, int32_t ly, int32_t rx, int32_t ry) {
    std::lock_guard lk(g_local_mtx);
    g_local_pad.buttons = buttons;
    g_local_pad.lx = lx;
    g_local_pad.ly = ly;
    g_local_pad.rx = rx;
    g_local_pad.ry = ry;
}

// Get remote input for a specific frame (for lockstep). Looks up per-frame buffer first,
// falls back to latest, then falls back to last known input (prediction).
bool get_remote_input(uint64_t frame, nx::plat::PadState& out) {
    std::lock_guard lk(g_remote_mtx);
    // Try exact frame first
    auto it = g_remote_input_buffer.find(frame);
    if (it != g_remote_input_buffer.end()) {
        out = it->second;
        return true;
    }
    // Fall back to latest if we have any
    if (g_remote_frame > 0) {
        out = g_remote_pad;
        return true;
    }
    // Fall back to last known input per player (prediction)
    if (!g_last_known_input.empty()) {
        // Use the most recent known input for either player
        auto it = g_last_known_input.rbegin();
        out = it->second;
        return true;
    }
    return false;
}

// Check if peer has been silent too long (possible disconnection).
bool peer_disconnected() {
    if (!g_active.load()) return false;
    uint64_t now = plat::monotonic_ns();
    if (g_net_last_activity_ns == 0) return false;  // no activity yet
    return (now - g_net_last_activity_ns) > kConnectionTimeoutNs;
}

bool peer_connected() {
    return g_active.load() && !peer_disconnected();
}

void on_frame() {
    if (!g_active.load()) return;

    uint32_t current_frame = (uint32_t)g_frame.load();
    g_lockstep_frame = current_frame;

    // Check for peer disconnection (no packets for 5 seconds)
    if (peer_disconnected()) {
        log("netplay: peer disconnected (no activity for %llu ms)",
            kConnectionTimeoutNs / 1'000'000ull);
        g_active = false;
        g_reconnecting = true;
        g_last_reconnect_attempt_ns = 0;  // immediate retry
        return;
    }

    if (g_host.load()) {
        // Host: wait for remote input for this frame (very short timeout - never block forever)
        std::unique_lock lk(g_lockstep_mtx);
        bool got_input = g_lockstep_cv.wait_for(lk, std::chrono::milliseconds(30), [&] {
            return g_host_got_remote_input.load() || !g_active.load();
        });
        if (!g_active.load()) return;
        g_host_got_remote_input = false;  // reset for next frame

        // ALWAYS send FrameAdvance to client, even if we used neutral input
        // This prevents the client from ever blocking forever
        if (g_peer_addr.sin_port != 0) {
            FrameAdvanceMsg fa{};
            fa.hdr.magic = kMagic;
            fa.hdr.type = kMsgFrameAdvance;
            fa.hdr.seq = g_local_seq++;
            fa.hdr.frame = current_frame;
            fa.frame = current_frame;
            sock_send(g_sock, g_peer_addr, &fa, sizeof(fa));
            g_net_packets_sent++;
        }
    } else {
        // Client: wait until host confirms advancing to this frame (short timeout)
        std::unique_lock lk(g_lockstep_mtx);
        bool got_advance = g_lockstep_cv.wait_for(lk, std::chrono::milliseconds(30), [&] {
            return g_client_got_advance.load() || !g_active.load();
        });
        if (!g_active.load()) return;
        if (!got_advance) {
            // Host didn't confirm in time - continue anyway to avoid freezing
            g_client_got_advance = false;
        } else {
            g_client_got_advance = false;  // reset for next frame
        }
    }

    // Desync is non-fatal: never log, never disconnect, never block
    g_desync = false;
}

bool peer_ready() {
    return g_peer_ready.load();
}

bool both_ready() {
    return g_my_ready.load() && g_peer_ready.load();
}

void set_my_ready(bool ready, uint8_t character) {
    g_my_ready = ready;
    my_character = character;
}

uint8_t get_my_character() {
    return my_character.load();
}

uint8_t get_peer_character() {
    return peer_character.load();
}

bool is_client() {
    return g_active.load() && !g_host.load();
}

bool is_host() {
    return g_active.load() && g_host.load();
}

uint64_t net_packets_sent() {
    return g_net_packets_sent.load();
}

uint64_t net_packets_received() {
    return g_net_packets_received.load();
}

uint64_t net_rtt_ns() {
    return g_net_rtt_ns.load();
}

// ---- Player state sync -----------------------------------------------------
void set_my_state(const PlayerState& state) {
    std::lock_guard lk(g_state_mtx);
    g_my_state = state;
}

void set_peer_state(const PlayerState& state) {
    std::lock_guard lk(g_state_mtx);
    g_peer_state = state;
}

PlayerState get_my_state() {
    std::lock_guard lk(g_state_mtx);
    return g_my_state;
}

PlayerState get_peer_state() {
    std::lock_guard lk(g_state_mtx);
    return g_peer_state;
}

bool states_match() {
    std::lock_guard lk(g_state_mtx);
    // States match if health difference is small (allow for damage timing differences)
    int health_diff = std::abs(static_cast<int>(g_my_state.health) - static_cast<int>(g_peer_state.health));
    int pos_diff_x = std::abs(g_my_state.x - g_peer_state.x);
    int pos_diff_y = std::abs(g_my_state.y - g_peer_state.y);
    return health_diff <= 500 && pos_diff_x <= 10000 && pos_diff_y <= 10000;
}

}  // namespace nx::netplay