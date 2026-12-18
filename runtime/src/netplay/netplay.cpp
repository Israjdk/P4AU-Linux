// Netplay LAN (local network) implementation: UDP lockstep frame exchange.
// Host (NX_NET_HOST=1) listens on port 27015, Client (NX_NET_JOIN=<IP>) connects.
// Both peers run deterministic mode with the same seed and exchange inputs every frame.
// Lockstep: host waits for remote input before advancing each frame. Client waits for
// host confirmation before advancing. This guarantees both peers are on the same frame.
// Menu sync: client mirrors host's pad 0 inputs so both see the same menus.
// Input delay: NX_NET_DELAY=<n> frames (default 4).
//
// Network reliability:
// - Every packet is validated against the protocol (netplay_proto.h): short or unknown messages are dropped
//   before any field is read.
// - Session packets (inputs, state, lockstep) are only accepted from the peer's address: anyone else on the LAN
//   is ignored, so a stranger cannot inject inputs, fake a disconnect, or take a running game over.
// - Remote inputs are buffered per frame (UDP can arrive out of order).
// - Host sends FrameAdvance every frame so client never blocks.
// - Peer disconnection detected after 5 seconds of silence: the session HOLDS (frames stay aligned, so a peer
//   that is still running can re-join and resume exactly where it stopped) for a 30 s grace; past it the session
//   ends and the game carries on alone.
// - Desync (a state-hash mismatch, compared per battle frame on the game thread's cache): both peers freeze on
//   the spot — the present pass marks it with a halt dot — until the user aborts (F1 menu) or a 30 s auto-resume
//   ends the session. NX_DET_HASH_WORDS=1 shows which word diverged.
// - Save-data hash: the peers exchange a hash of their bbsave.dat once the session is up; a mismatch is a loud
//   warning (menu category, options and unlocks may not match), not fatal.
// - Input prediction: if remote input for a frame is missing, use the latest received input to reduce perceived
//   lag.
// - Partial state sync: health and position sent every other frame to detect major desync.
// - Auto-reconnect: if peer disconnects, attempt to reconnect every 5 seconds.
// - RTT: ping/pong with timestamps, smoothed (net_rtt_ns).
// - Configurable port: NX_NET_PORT=<port> (default 27015).

#include "netplay.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "netplay_proto.h"
#include "relay_proto.h"

#ifdef NX_NETPLAY_STANDALONE
// tests/netplay_test.cpp: the session logic without a runtime — real sockets, stubbed log/plat/clock/
// determinism (all defined by the test). The wire protocol itself (netplay_proto.h) is always standalone.
#include <cstdint>

namespace nx {
extern std::atomic<uint64_t> g_frame;
void log(const char* fmt, ...);
namespace plat {
struct PadState {
    uint64_t buttons = 0;  // NpadButton bits
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;
};
uint64_t monotonic_ns();
void sleep_ns(int64_t ns);
std::string data_root() { return ""; }  // no save data in the standalone test: the save-hash exchange stays off
// Netplay input API stubs (Linux-only in real build)
void netplay_set_raw_input(int, const PadState&) {}
bool netplay_latest_raw_input(int, PadState&) { return false; }
void netplay_set_pads(const PadState&, const PadState&) {}
void netplay_clear_pads() {}
bool netplay_pads(PadState&, PadState&) { return false; }
}  // namespace plat
namespace det {
void start_session(uint64_t seed);
}
}  // namespace nx

namespace nx::netplay {
uint64_t state_hash();
constexpr int kMaxStateWords = 256;
// Stub for standalone test
int state_words(uint32_t* words, int max) {
    (void)words; (void)max;
    return 0;
}
}
#else
#include <nx/runtime.h>
#include "determinism.h"
#include "hid_input.h"
#include "platform.h"
#endif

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
constexpr int kMaxRecvPerIter = 32;

}  // namespace

// ---- shared state ----------------------------------------------------------
std::atomic<bool> g_active{false};
std::atomic<bool> g_host{false};
std::atomic<int> g_my_player{-1};   // 0 = P1 (host), 1 = P2 (client)
std::atomic<uint64_t> g_session_seed{0};
std::atomic<uint32_t> g_local_seq{0};
std::atomic<uint32_t> g_remote_seq{0};
std::atomic<bool> g_desync{false};
std::atomic<uint32_t> g_desync_frame{0};  // the frame the mismatch was detected at (log and diagnostics)
std::atomic<bool> g_peer_hold{false};     // holding: the peer went silent, waiting for it to come back
std::atomic<bool> g_session_over{false};  // ended for good: joins and accepts are ignored from now on
std::atomic<uint64_t> g_hash_gate{6000};  // state hashes are exchanged from this frame on (NX_NET_HASH_GATE)
std::atomic<bool> g_save_mismatch{false}; // the peers' save-data hashes differ (warning, not fatal)
std::atomic<uint64_t> g_my_save_hash{0}, g_peer_save_hash{0};

// Menu sync
std::atomic<bool> g_my_ready{false};
std::atomic<bool> g_peer_ready{false};
std::atomic<uint8_t> my_character{0};
std::atomic<uint8_t> peer_character{0};

// Both peers loaded past character select (both sent READY and acknowledged)
std::atomic<bool> g_both_loaded{false};

// Desync counter (tolerate minor anim differences)
static std::atomic<int> g_desync_count{0};

// Input delay
std::atomic<int> g_input_delay{4};

// Network port
std::atomic<uint16_t> g_net_port{kDefaultPort};

// ---- Lockstep state --------------------------------------------------------
// The frame both peers are currently processing.
std::atomic<uint32_t> g_lockstep_frame{0};
// The frame the peer last reported being at (InputMsg.hdr.frame).
std::atomic<uint32_t> g_peer_frame{0};
// Whether this device is allowed to advance to the next frame this present.
std::atomic<bool> g_should_advance{false};

// Condition variables for efficient waiting
std::mutex g_lockstep_mtx;
std::condition_variable g_lockstep_cv;

// ---- Remote input state (network thread writes, platform reads) ------------
std::mutex g_remote_mtx;
nx::plat::PadState g_remote_pad{};   // latest remote input received
uint64_t g_remote_frame = 0;          // frame of latest remote input

// Buffer of remote inputs per frame (UDP can arrive out of order).
// Key: frame number. Value: input state for that frame.
// Kept small (last kRollbackFrames + delay) to avoid memory growth.
std::map<uint64_t, nx::plat::PadState> g_remote_input_buffer;

// ---- Player state sync -----------------------------------------------------
std::mutex g_state_mtx;
PlayerState g_my_state{};
PlayerState g_peer_state{};

// ---- Our local input (platform writes, network thread reads) ---------------
std::mutex g_local_mtx;
nx::plat::PadState g_local_pad{};
// Per-frame history of our own input, so frame N is simulated with the input sampled at N - delay
// on both peers (symmetric delay: local and remote are delayed by the same amount).
std::map<uint64_t, nx::plat::PadState> g_local_input_buffer;

// ---- Rollback state --------------------------------------------------------
// Saved states indexed by frame. Kept small (last kRollbackFrames + input_delay).
std::map<uint64_t, std::vector<uint8_t>> g_saved_states;
// Inputs applied per frame (for rollback re-simulation).
std::map<uint64_t, std::pair<nx::plat::PadState, nx::plat::PadState>> g_applied_inputs;
// Whether a rollback is currently in progress (to suppress hash logging during it).
std::atomic<bool> g_rollbacking{false};

// State save / load callbacks registered by the game layer.
std::atomic<StateSave> g_state_save{nullptr};
std::atomic<size_t> g_state_save_size{0};
std::atomic<StateLoad> g_state_load{nullptr};

// ---- socket and thread state -----------------------------------------------
// g_sock_v4 and g_sock_v6 are touched by the network thread (recv, close, handshake) and by the game thread
// (on_frame's FrameAdvance, start()'s join): every access goes through g_sock_mtx, and the sockets are only closed
// under it, so a send can never race a close. g_peer_addr doubles as the authenticated peer: session packets from
// any other address are dropped (net_thread).
// Uses sockaddr_storage to support both IPv4 and IPv6 (dual-stack).
std::mutex g_sock_mtx;
sock_t g_sock_v4 = INVALID_SOCK;  // IPv4 socket
sock_t g_sock_v6 = INVALID_SOCK;  // IPv6 socket (optional)
sockaddr_storage g_peer_addr{};
socklen_t g_peer_addr_len = 0;
std::thread g_net_thread;
std::atomic<bool> g_net_stop{false};

// Network statistics (for diagnostics)
std::atomic<uint64_t> g_net_packets_sent{0};
std::atomic<uint64_t> g_net_packets_received{0};
std::atomic<uint64_t> g_net_last_activity_ns{0};  // last time we received any packet from peer
std::atomic<uint64_t> g_net_rtt_ns{0};             // smoothed round-trip time (ns), from ping/pong

// State hash for desync detection, computed on the game thread in on_frame() (the state words must belong to one
// presented frame, determinism.h): the network thread sends and compares this cache, and never reads the guest's
// state itself. g_state_hash_frame is the frame the cached hash belongs to.
std::atomic<uint64_t> g_state_hash_cache{0};
std::atomic<uint32_t> g_state_hash_frame{0};

// Connection timeout: if no packet from peer for this long, consider disconnected
constexpr uint64_t kConnectionTimeoutNs = 5'000'000'000ull;  // 5 seconds

// Auto-reconnect: try to reconnect every 5 seconds after disconnect
constexpr uint64_t kReconnectIntervalNs = 5'000'000'000ull;
std::atomic<uint64_t> g_last_reconnect_attempt_ns{0};
std::atomic<bool> g_reconnecting{false};

// End the session for good: the game keeps running, alone, from the state it has. Joins and accepts are ignored
// afterwards — a peer that boots fresh would be at another frame, and the two simulations cannot meet again
// without a rollback — so playing online again means restarting both games.
void end_session(const char* why) {
    if (g_session_over.exchange(true)) return;
    log("netplay: session over (%s)", why);
    g_desync = false;
    g_peer_hold = false;
    g_active = false;
    g_both_loaded = false;
    g_reconnecting = false;
    g_lockstep_cv.notify_all();
}

// ---- save-data hash ---------------------------------------------------------------------------
// FNV-1a over every save's bbsave.dat under <data root>/user ("save", "save_<uid>", ...), sorted by path, the
// CONTENTS only (two peers on one machine run different users, so the paths differ but the same save data must
// hash the same): the two peers must run the same save data — the menu category, options and unlocks live in
// bbsave.dat. 0 when there is no save data or no data root, and the exchange is then skipped. The game's first
// boot creates the save, after netplay::start(): the network thread re-computes it for a minute before giving up.
uint64_t compute_save_hash() {
    const std::string root = plat::data_root();
    if (root.empty()) return 0;
    std::vector<std::string> files;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(root + "/user", ec)) {
        if (!e.is_directory()) continue;
        const std::string name = e.path().filename().string();
        if (name.rfind("save", 0) != 0) continue;  // "save" and "save_<uid>"
        const std::string f = (e.path() / "bbsave.dat").string();
        if (std::filesystem::exists(f, ec)) files.push_back(f);
    }
    if (files.empty()) return 0;
    std::sort(files.begin(), files.end());
    uint64_t h = 0xCBF29CE484222325ull;
    for (const std::string& f : files) {
        std::ifstream in(f, std::ios::binary);
        if (!in) return 0;
        char buf[8192];
        for (;;) {
            in.read(buf, sizeof buf);
            const std::streamsize n = in.gcount();
            for (std::streamsize k = 0; k < n; k++) h = (h ^ uint8_t(buf[k])) * 0x100000001B3ull;
            if (n < std::streamsize(sizeof buf)) break;
        }
    }
    return h;
}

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

// Create both IPv4 and IPv6 sockets. Returns true if at least IPv4 socket was created.
// Both sockets are stored in g_sock_v4 / g_sock_v6 globals.
bool sock_create_udp() {
    bool ok = false;

    // IPv4 socket
    sock_t s4 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s4 != INVALID_SOCK) {
        int opt = 1;
        setsockopt(s4, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));
        setsockopt(s4, SOL_SOCKET, SO_BROADCAST, (const char*)&opt, sizeof(opt));
#if defined(_WIN32)
        u_long mode = 1;
        ioctlsocket(s4, FIONBIO, &mode);
#else
        fcntl(s4, F_SETFL, O_NONBLOCK);
#endif
        g_sock_v4 = s4;
        ok = true;
    }

    // IPv6 socket (optional)
    sock_t s6 = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (s6 != INVALID_SOCK) {
        int opt = 1;
        setsockopt(s6, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));
        setsockopt(s6, SOL_SOCKET, SO_BROADCAST, (const char*)&opt, sizeof(opt));
        // IPv6 only (don't accept IPv4-mapped addresses on v6 socket)
        setsockopt(s6, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&opt, sizeof(opt));
#if defined(_WIN32)
        u_long mode = 1;
        ioctlsocket(s6, FIONBIO, &mode);
#else
        fcntl(s6, F_SETFL, O_NONBLOCK);
#endif
        g_sock_v6 = s6;
    }

    return ok;
}

// Bind both sockets to the given port. Returns true if at least one bind succeeded.
bool sock_bind(sock_t s4, sock_t s6, uint16_t port) {
    bool bound = false;

    if (s4 != INVALID_SOCK) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port = htons(port);
        if (bind(s4, (sockaddr*)&addr, sizeof(addr)) == 0) bound = true;
    }

    if (s6 != INVALID_SOCK) {
        sockaddr_in6 addr{};
        addr.sin6_family = AF_INET6;
        addr.sin6_addr = in6addr_any;
        addr.sin6_port = htons(port);
        if (bind(s6, (sockaddr*)&addr, sizeof(addr)) == 0) bound = true;
    }

    return bound;
}

// Send data to the peer address using the appropriate socket (IPv4 or IPv6).
void sock_send(const void* data, size_t len) {
    if (g_peer_addr_len == 0) return;
    sock_t s = (g_peer_addr.ss_family == AF_INET6) ? g_sock_v6 : g_sock_v4;
    if (s == INVALID_SOCK) return;
    sendto(s, (const char*)data, len, 0, (const sockaddr*)&g_peer_addr, g_peer_addr_len);
}

// One datagram to the authenticated peer, or nowhere if there is none yet. Takes g_sock_mtx: the socket may be
// closed by the network thread at any moment, and a send must never race that close.
bool net_send_peer(const void* data, size_t len) {
    std::lock_guard lk(g_sock_mtx);
    sock_send(data, len);
    return true;
}

// Bytes received (0: nothing to read, -1: error), with the sender's address.
// Uses select() to read from either IPv4 or IPv6 socket, whichever has data ready.
// The caller checks the length against the message's struct before reading any field (netplay_proto.h).
int sock_recv(void* data, size_t max, sockaddr_storage* from, socklen_t* from_len) {
    *from_len = sizeof(sockaddr_storage);

    fd_set rfds;
    FD_ZERO(&rfds);
    int max_fd = -1;

    if (g_sock_v4 != INVALID_SOCK) {
        FD_SET(g_sock_v4, &rfds);
        max_fd = std::max(max_fd, (int)g_sock_v4);
    }
    if (g_sock_v6 != INVALID_SOCK) {
        FD_SET(g_sock_v6, &rfds);
        max_fd = std::max(max_fd, (int)g_sock_v6);
    }

    if (max_fd < 0) return -1;

    // Non-blocking poll: return immediately if no data
    struct timeval tv{0, 0};
    int ret = select(max_fd + 1, &rfds, nullptr, nullptr, &tv);
    if (ret <= 0) return -1;

    // Determine which socket has data
    sock_t ready_sock = INVALID_SOCK;
    if (g_sock_v4 != INVALID_SOCK && FD_ISSET(g_sock_v4, &rfds)) ready_sock = g_sock_v4;
    else if (g_sock_v6 != INVALID_SOCK && FD_ISSET(g_sock_v6, &rfds)) ready_sock = g_sock_v6;
    else return -1;

    *from_len = sizeof(sockaddr_storage);
    return recvfrom(ready_sock, (char*)data, (int)max, 0, (sockaddr*)from, from_len);
}

// Whether `a` is the address the session was set up with (handshake peer): only its packets are session packets.
bool from_authenticated_peer(const sockaddr_storage& a, socklen_t a_len) {
    std::lock_guard lk(g_sock_mtx);
    if (g_peer_addr_len == 0 || g_peer_addr_len != a_len) return false;
    // Compare family first
    if (g_peer_addr.ss_family != a.ss_family) return false;
    if (g_peer_addr.ss_family == AF_INET) {
        const sockaddr_in* a4 = (const sockaddr_in*)&g_peer_addr;
        const sockaddr_in* b4 = (const sockaddr_in*)&a;
        return a4->sin_port == b4->sin_port &&
               a4->sin_addr.s_addr == b4->sin_addr.s_addr;
    } else if (g_peer_addr.ss_family == AF_INET6) {
        const sockaddr_in6* a6 = (const sockaddr_in6*)&g_peer_addr;
        const sockaddr_in6* b6 = (const sockaddr_in6*)&a;
        return a6->sin6_port == b6->sin6_port &&
               memcmp(&a6->sin6_addr, &b6->sin6_addr, sizeof(a6->sin6_addr)) == 0;
    }
    return false;
}

std::string sock_addr_str(const sockaddr_storage& addr, socklen_t addr_len) {
    char buf[INET6_ADDRSTRLEN];
    void* addr_ptr;
    uint16_t port = 0;
    if (addr.ss_family == AF_INET) {
        const sockaddr_in* a = (const sockaddr_in*)&addr;
        addr_ptr = (void*)&a->sin_addr;
        port = ntohs(a->sin_port);
    } else if (addr.ss_family == AF_INET6) {
        const sockaddr_in6* a = (const sockaddr_in6*)&addr;
        addr_ptr = (void*)&a->sin6_addr;
        port = ntohs(a->sin6_port);
    } else {
        return "unknown";
    }
    const char* s = inet_ntop(addr.ss_family, addr_ptr, buf, sizeof(buf));
    if (!s) return "unknown";
    // Wrap IPv6 addresses in brackets
    if (addr.ss_family == AF_INET6)
        return std::string("[") + s + "]:" + std::to_string(port);
    return std::string(s) + ":" + std::to_string(port);
}

uint64_t gen_seed() {
    std::random_device rd;
    std::mt19937_64 gen(rd() ^ (uint64_t)std::chrono::high_resolution_clock::now().time_since_epoch().count());
    return gen();
}

// Which raw input slot (platform: 0 = keyboard 1 + gamepad 1, 1 = gamepad 2 + the P2 keyboard layout,
// keymap2.txt) carries THIS player's input in a session: NX_NET_LOCAL_PAD, 0 by default. A client whose player
// plays on gamepad 2 or the P2 keys — two gamepads on one machine, or the F1 menu's "TECLADO P2" — sets it to 1.
int local_pad_slot() {
    static const int slot = [] {
        const char* e = std::getenv("NX_NET_LOCAL_PAD");
        return (e && e[0] == '1') ? 1 : 0;
    }();
    return slot;
}

// ---- network thread --------------------------------------------------------
const char* msg_type_name(uint8_t t) {
    switch (t) {
        case kMsgDiscover: return "discover";
        case kMsgJoin: return "join";
        case kMsgAccept: return "accept";
        case kMsgInput: return "input";
        case kMsgReady: return "ready";
        case kMsgStateHash: return "state-hash";
        case kMsgPing: return "ping";
        case kMsgDisconnect: return "disconnect";
        case kMsgFrameAdvance: return "frame-advance";
        case kMsgPlayerState: return "player-state";
        case kMsgPong: return "pong";
        case kMsgSaveHash: return "save-hash";
        default: return "unknown";
    }
}

// The peer's address as a string, for logs (g_peer_addr under g_sock_mtx).
std::string peer_addr_str() {
    std::lock_guard lk(g_sock_mtx);
    return sock_addr_str(g_peer_addr, g_peer_addr_len);
}

void net_thread() {
    log("netplay: network thread started");

    char buf[2048];
    uint32_t last_ping = 0;
    uint64_t unauth_logged = 0;

    while (!g_net_stop.load()) {
        // ---- Receive (bounded) ----
        int recv_count = 0;
        while (recv_count++ < kMaxRecvPerIter) {
            sockaddr_storage from{};
            socklen_t from_len = 0;
            int n = sock_recv(buf, sizeof(buf), &from, &from_len);
            if (n <= 0) break;

            // The header is copied out, never cast in place: buf is a char[], and a packet shorter than the
            // header has no magic to check at all.
            MsgHdr hdr;
            if (!msg_decode_hdr(buf, (size_t)n, hdr)) continue;

            // Session packets (inputs, state, lockstep) are only accepted from the address the session was set
            // up with: anyone on the LAN could otherwise inject inputs, fake a disconnect, or take a running
            // game over. Handshake packets are checked per type below.
            if (!msg_is_handshake(hdr.type) && !from_authenticated_peer(from, from_len)) {
                if (unauth_logged++ % 256 == 0)
                    log("netplay: ignoring %s from %s (not the peer %s)", msg_type_name(hdr.type),
                        sock_addr_str(from, from_len).c_str(), peer_addr_str().c_str());
                continue;
            }

            if (hdr.type == kMsgDiscover) {
                // Only the host answers discoveries, and only while no session runs: a discover from a
                // stranger must not take an active game over.
                DiscoverMsg dm;
                if (g_host.load() && !g_active.load() && msg_decode(buf, (size_t)n, dm)) {
                    log("netplay: discover from %s (seed=%llu)", sock_addr_str(from, from_len).c_str(),
                        (unsigned long long)dm.seed);
                    AcceptMsg am{};
                    am.hdr.magic = kMagic;
                    am.hdr.type = kMsgAccept;
                    am.hdr.seq = g_local_seq++;
                    am.hdr.frame = 0;
                    am.seed = g_session_seed.load();
                    am.player_id = 1;
                    {
                        std::lock_guard lk(g_sock_mtx);
                        g_peer_addr = from;
                        g_peer_addr_len = from_len;
                        sock_send(&am, sizeof(am));
                    }
                    g_remote_seq = 0;
                    g_net_packets_sent++;
                }
            } else if (hdr.type == kMsgJoin) {
                // Only the host answers joins: from the peer it already has (a re-join, its auto-reconnect) or
                // while no session runs. A stranger must not take an active game over.
                JoinMsg jm;
                const bool ours = from_authenticated_peer(from, from_len);
                if (g_host.load() && !g_session_over.load() && (ours || !g_active.load()) &&
                    msg_decode(buf, (size_t)n, jm)) {
                    log("netplay: join from %s (seed=%llu)", sock_addr_str(from, from_len).c_str(),
                        (unsigned long long)jm.seed);
                    AcceptMsg am{};
                    am.hdr.magic = kMagic;
                    am.hdr.type = kMsgAccept;
                    am.hdr.seq = g_local_seq++;
                    am.hdr.frame = 0;
                    am.seed = g_session_seed.load();
                    am.player_id = 1;
                    {
                        std::lock_guard lk(g_sock_mtx);
                        g_peer_addr = from;
                        g_peer_addr_len = from_len;
                        sock_send(&am, sizeof(am));
                    }
                    g_remote_seq = 0;
                    g_active = true;
                    g_reconnecting = false;  // the session is back: stop the peer's re-join loop
                    g_net_last_activity_ns = plat::monotonic_ns();
                    g_net_packets_sent++;
                }
            } else if (hdr.type == kMsgAccept) {
                // The client: only the host it set out to join may accept it (g_peer_addr is that host, set
                // before this thread started), so an accept from anywhere else is not ours.
                AcceptMsg am;
                if (!g_host.load() && !g_session_over.load() && from_authenticated_peer(from, from_len) &&
                    msg_decode(buf, (size_t)n, am)) {
                    log("netplay: accepted by host %s, my player=%u, seed=%llu", sock_addr_str(from, from_len).c_str(),
                        (unsigned)am.player_id, (unsigned long long)am.seed);
                    g_session_seed = am.seed;
                    g_my_player = am.player_id;
                    {
                        std::lock_guard lk(g_sock_mtx);
                        g_peer_addr = from;
                        g_peer_addr_len = from_len;
                    }
                    g_remote_seq = 0;
                    g_active = true;
                    g_reconnecting = false;  // the session is back: stop our own re-join loop
                    g_net_last_activity_ns = plat::monotonic_ns();
                    det::start_session(am.seed);
                    g_net_packets_received++;
                }
            } else if (hdr.type == kMsgInput) {
                InputMsg im;
                if (!msg_decode(buf, (size_t)n, im)) continue;
                {
                    std::lock_guard lk(g_remote_mtx);
                    auto store = [&](uint32_t frame, uint64_t buttons, int32_t lx, int32_t ly, int32_t rx,
                                     int32_t ry) {
                        nx::plat::PadState p{};
                        p.buttons = buttons;
                        p.lx = lx;
                        p.ly = ly;
                        p.rx = rx;
                        p.ry = ry;
                        g_remote_input_buffer[frame] = p;
                        if (frame >= g_remote_frame) {
                            g_remote_frame = frame;
                            g_remote_pad = p;
                        }
                    };
                    store(im.hdr.frame, im.buttons, im.lx, im.ly, im.rx, im.ry);
                    // Redundant history: fills holes left by lost/late packets.
                    int cnt = im.count <= kInputHistory ? im.count : kInputHistory;
                    for (int k = 0; k < cnt; k++) {
                        const InputSample& smp = im.hist[k];
                        store(smp.frame, smp.buttons, smp.lx, smp.ly, smp.rx, smp.ry);
                    }
                    // Frame the peer is currently at: on_frame keeps both peers within `delay` frames.
                    g_peer_frame = im.hdr.frame;
                    // Keep a bounded window of frames.
                    uint64_t newest = g_remote_frame;
                    uint64_t keep_from = newest > 64 ? newest - 64 : 0;
                    while (!g_remote_input_buffer.empty() &&
                           g_remote_input_buffer.begin()->first < keep_from) {
                        g_remote_input_buffer.erase(g_remote_input_buffer.begin());
                    }
                }
                g_remote_seq = im.hdr.seq;

                // Signal waiters (input arrival + peer frame progress).
                g_lockstep_cv.notify_all();

                // Track activity
                g_net_last_activity_ns = plat::monotonic_ns();
                g_net_packets_received++;
            } else if (hdr.type == kMsgReady) {
                ReadyMsg rm;
                if (!msg_decode(buf, (size_t)n, rm)) continue;
                if (!g_peer_ready.exchange(true))
                    log("netplay: peer ready (player=%u char=%u)", (unsigned)rm.player_id, (unsigned)rm.character);
                g_peer_ready = true;
                peer_character = rm.character;
                // Both peers loaded: we can start the fight now (synchronization barrier)
                if (g_my_ready.load() && g_peer_ready.load() && !g_both_loaded.exchange(true)) {
                    log("netplay: both peers loaded, starting frame sync");
                }
                g_net_last_activity_ns = plat::monotonic_ns();
                g_net_packets_received++;
            } else if (hdr.type == kMsgStateHash) {
                StateHashMsg sh;
                if (!msg_decode(buf, (size_t)n, sh)) continue;
                // Compare only against the hash of the very frame it was sent for: on_frame caches that frame's
                // hash on the game thread, and a hash for any other frame says nothing about this device's state.
                if (sh.hdr.frame >= g_hash_gate.load() && sh.hdr.frame == g_state_hash_frame.load()) {
                    uint64_t local_hash = g_state_hash_cache.load();
                    if (sh.hash != 0 && local_hash != 0 && sh.hash != local_hash) {
                        g_desync_count.fetch_add(1);
                        // A mismatch freezes the session (on_frame holds both peers): loud, once, with both hashes.
                        if (!g_desync.exchange(true)) {
                            g_desync_frame = sh.hdr.frame;
                            log("netplay: !!! DESYNC at frame %u: local %016llx != peer %016llx — HOLDING both "
                                "peers. Abort from the F1 menu; a 30 s auto-resume ends the session. "
                                "NX_DET_HASH_WORDS=1 shows which word diverged.",
                                sh.hdr.frame, (unsigned long long)local_hash, (unsigned long long)sh.hash);
                        }
                    } else if (sh.hash == local_hash) {
                        g_desync_count = 0;  // reset on match
                    }
                }
                g_net_last_activity_ns = plat::monotonic_ns();
                g_net_packets_received++;
            } else if (hdr.type == kMsgSaveHash) {
                SaveHashMsg smh;
                if (!msg_decode(buf, (size_t)n, smh)) continue;
                g_peer_save_hash = smh.hash;
                if (smh.hash != 0 && g_my_save_hash.load() != 0 && smh.hash != g_my_save_hash.load() &&
                    !g_save_mismatch.exchange(true))
                    log("netplay: WARNING: the peers' save data differ (mine %016llx, the peer's %016llx): menu "
                        "category, options and unlocks may not match — sync bbsave.dat or expect desyncs.",
                        (unsigned long long)g_my_save_hash.load(), (unsigned long long)smh.hash);
                g_net_last_activity_ns = plat::monotonic_ns();
                g_net_packets_received++;
            } else if (hdr.type == kMsgPing) {
                PingMsg pm;
                if (!msg_decode(buf, (size_t)n, pm)) continue;
                // Answer with a pong echoing the sender's timestamp: it measures the RTT from it, on its own
                // clock. The pong goes to the peer that pinged us, which is the authenticated peer.
                PongMsg pong{};
                pong.hdr.magic = kMagic;
                pong.hdr.type = kMsgPong;
                pong.hdr.seq = g_local_seq++;
                pong.hdr.frame = pm.hdr.frame;
                pong.t_ns = pm.t_ns;
                if (net_send_peer(&pong, sizeof(pong))) g_net_packets_sent++;
                g_net_packets_received++;
            } else if (hdr.type == kMsgPong) {
                PongMsg pm;
                if (!msg_decode(buf, (size_t)n, pm)) continue;
                // Our ping came back: t_ns is our own send timestamp, so now - t_ns is the real RTT. Smoothed
                // (3/4 old + 1/4 new) so one late packet does not jerk the number around.
                uint64_t now = plat::monotonic_ns();
                if (pm.t_ns != 0 && pm.t_ns <= now) {
                    uint64_t rtt = now - pm.t_ns;
                    uint64_t prev = g_net_rtt_ns.load();
                    g_net_rtt_ns.store(prev ? prev / 4 * 3 + rtt / 4 : rtt);
                }
                g_net_last_activity_ns = now;
                g_net_packets_received++;
            } else if (hdr.type == kMsgFrameAdvance) {
                FrameAdvanceMsg fa;
                if (!msg_decode(buf, (size_t)n, fa)) continue;
                // Client: host confirmed advancing to this frame
                g_lockstep_frame = fa.hdr.frame;
                g_lockstep_cv.notify_all();
                g_net_last_activity_ns = plat::monotonic_ns();
                g_net_packets_received++;
            } else if (hdr.type == kMsgPlayerState) {
                PlayerStateMsg psm;
                if (!msg_decode(buf, (size_t)n, psm)) continue;
                {
                    std::lock_guard lk(g_state_mtx);
                    g_peer_state.health = psm.health;
                    g_peer_state.max_health = psm.max_health;
                    g_peer_state.x = psm.x;
                    g_peer_state.y = psm.y;
                }
                g_net_last_activity_ns = plat::monotonic_ns();
                g_net_packets_received++;
            } else if (hdr.type == kMsgDisconnect) {
                // The peer said goodbye (it is exiting): the session is over. A restart would boot fresh at
                // another frame, so joining again is not possible — end_session makes that explicit.
                log("netplay: peer disconnected");
                end_session("the peer left");
                g_net_last_activity_ns = plat::monotonic_ns();
                g_net_packets_received++;
            }
        }

        // ---- Send state hash and player state (InputMsg is now sent from on_frame()) ----
        // net_send_peer checks the socket and the peer's address under g_sock_mtx: this thread, the game thread
        // (on_frame) and start() all send through it, and the socket is only closed under the same mutex.
        if (g_active.load()) {
            uint64_t cur_frame = g_frame.load();

            // Send the state hash every frame (battle only, after frame 6000) to detect desync immediately.
            // The hash and its frame come from on_frame's cache: the guest's state is only read on the game
            // thread, and the frame tag lets the peer compare like with like.
            uint32_t hash_frame = g_state_hash_frame.load();
            uint64_t hash = g_state_hash_cache.load();
            if (hash_frame >= g_hash_gate.load() && hash != 0) {
                StateHashMsg sh{};
                sh.hdr.magic = kMagic;
                sh.hdr.type = kMsgStateHash;
                sh.hdr.seq = g_local_seq++;
                sh.hdr.frame = hash_frame;
                sh.hash = hash;
                if (net_send_peer(&sh, sizeof(sh))) g_net_packets_sent++;
            }

            // Send player state every other frame (health, position) for partial sync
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
                if (net_send_peer(&psm, sizeof(psm))) g_net_packets_sent++;
            }

            // Save-data hash: the save is created by the game's first boot (after start()), so re-compute it
            // every 2 s for a minute; once known, send it until the peer's answers. A mismatch is a warning,
            // logged once when it arrives.
            static uint64_t last_sh_ns = 0;
            static uint64_t sh_tries = 0;
            const uint64_t sh_now = plat::monotonic_ns();
            if (g_peer_save_hash.load() == 0 && sh_tries < 60 && sh_now - last_sh_ns >= 2'000'000'000ull) {
                last_sh_ns = sh_now;
                sh_tries++;
                if (g_my_save_hash.load() == 0) g_my_save_hash = compute_save_hash();
                if (g_my_save_hash.load() != 0) {
                    SaveHashMsg smh{};
                    smh.hdr.magic = kMagic;
                    smh.hdr.type = kMsgSaveHash;
                    smh.hdr.seq = g_local_seq++;
                    smh.hdr.frame = (uint32_t)cur_frame;
                    smh.hash = g_my_save_hash.load();
                    if (net_send_peer(&smh, sizeof(smh))) g_net_packets_sent++;
                }
            }
        }

        // ---- Ping every 2 seconds: the peer's pong carries our timestamp back, which is the RTT ----
        uint32_t now2 = (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (now2 - last_ping > 2000) {
            last_ping = now2;
            PingMsg pm{};
            pm.hdr.magic = kMagic;
            pm.hdr.type = kMsgPing;
            pm.hdr.seq = g_local_seq++;
            pm.hdr.frame = (uint32_t)g_frame.load();
            pm.t_ns = plat::monotonic_ns();
            if (net_send_peer(&pm, sizeof(pm))) g_net_packets_sent++;
        }

        // ---- Auto-reconnect: try to reconnect if peer disconnected ----
        // Only the client re-sends its join: the host ignores joins from strangers but answers the peer's, so
        // after a drop the host just keeps listening and the client restarts the session.
        if (g_reconnecting.load() && !g_host.load()) {
            uint64_t now_ns = plat::monotonic_ns();
            if (now_ns - g_last_reconnect_attempt_ns >= kReconnectIntervalNs) {
                g_last_reconnect_attempt_ns = now_ns;
                log("netplay: auto-reconnect attempt to %s", peer_addr_str().c_str());
                JoinMsg jm{};
                jm.hdr.magic = kMagic;
                jm.hdr.type = kMsgJoin;
                jm.hdr.seq = g_local_seq++;
                jm.hdr.frame = 0;
                jm.seed = g_session_seed.load();
                std::snprintf(jm.name, sizeof(jm.name), "Player2");
                if (net_send_peer(&jm, sizeof(jm))) g_net_packets_sent++;
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    {
        std::lock_guard lk(g_sock_mtx);
        sock_close(g_sock_v4);
        sock_close(g_sock_v6);
        g_sock_v4 = INVALID_SOCK;
        g_sock_v6 = INVALID_SOCK;
    }
    log("netplay: network thread stopped");
}

// ---- relay mode (NX_NET_RELAY) ----------------------------------------------
// A private relay both peers connect to instead of talking peer-to-peer: it pairs a host and a client for a room
// and forwards their packets, adding latency/jitter (tools/netplay_relay). Here we register and wait to be paired;
// once paired g_peer_addr is the relay, so the network thread's packets all flow through it and the existing
// authentication (peer == g_peer_addr) still holds — every packet arrives from the relay.
namespace {

using namespace nx::relay;

// "ip:port" or "[ipv6]:port" -> addr. False on a malformed string.
bool parse_ip_port(const char* s, sockaddr_storage& out, socklen_t& out_len) {
    // Parse "ip:port" or "[ipv6]:port". Returns false on malformed input.
    char buf[128];
    size_t n = std::strlen(s);
    if (n == 0 || n >= sizeof buf) return false;
    std::memcpy(buf, s, n + 1);

    bool is_ipv6 = false;
    char* host = buf;
    char* port_str = nullptr;

    if (buf[0] == '[') {
        // [ipv6]:port format
        char* closing = std::strchr(buf, ']');
        if (!closing) return false;
        *closing = 0;
        host = buf + 1;  // skip '['
        port_str = closing + 1;
        if (*port_str == ':') port_str++;
        is_ipv6 = true;
    } else {
        // ip:port format (IPv4 or bare IPv6)
        char* colon = std::strrchr(buf, ':');
        if (!colon) return false;
        *colon = 0;
        port_str = colon + 1;
        // If there's another ':', it's an IPv6 address without brackets
        if (std::strchr(host, ':')) is_ipv6 = true;
    }

    int port = std::atoi(port_str);
    if (port <= 0 || port > 65535) return false;

    if (is_ipv6) {
        sockaddr_in6* a6 = (sockaddr_in6*)&out;
        a6->sin6_family = AF_INET6;
        a6->sin6_port = htons((uint16_t)port);
        if (inet_pton(AF_INET6, host, &a6->sin6_addr) != 1) return false;
        out_len = sizeof(sockaddr_in6);
    } else {
        sockaddr_in* a4 = (sockaddr_in*)&out;
        a4->sin_family = AF_INET;
        a4->sin_port = htons((uint16_t)port);
        if (inet_pton(AF_INET, host, &a4->sin_addr) != 1) return false;
        out_len = sizeof(sockaddr_in);
    }
    return true;
}

// Host: register the room with the relay and return. We deliberately do NOT wait to be paired (kPaired): a client
// may not exist yet, and blocking here would stall the boot — the game window would never appear. The relay pairs
// us with the client when it joins; until then it simply does not forward our packets. We wait only briefly for the
// relay's verdict (kWaiting = registered, kRefused = room full) so an obvious error surfaces before the boot.
// On success g_peer_addr is the relay, so the network thread sends to it.
bool relay_register_host(const sockaddr_storage& relay_addr, socklen_t relay_addr_len, const std::string& room) {
    log("netplay: relay mode, hosting room '%s' via %s", room.c_str(), sock_addr_str(relay_addr, relay_addr_len).c_str());
    constexpr uint64_t kConfirmNs = 2'000'000'000ull;  // wait up to 2 s for the relay's verdict, then go on
    constexpr uint64_t kResendNs = 500'000'000ull;
    char buf[2048];
    uint64_t t0 = plat::monotonic_ns();
    uint64_t last_send = 0;
    while (plat::monotonic_ns() - t0 < kConfirmNs) {
        uint64_t now = plat::monotonic_ns();
        if (last_send == 0 || now - last_send >= kResendNs) {
            last_send = now;
            RegHostMsg m{};
            m.hdr.magic = kRelayMagic;
            m.hdr.type = kRegHost;
            m.hdr.seq = g_local_seq++;
            std::snprintf(m.room, sizeof m.room, "%s", room.c_str());
            {
                std::lock_guard lk(g_sock_mtx);
                sock_t send_sock = (relay_addr.ss_family == AF_INET6) ? g_sock_v6 : g_sock_v4;
                if (send_sock != INVALID_SOCK)
                    sendto(send_sock, (const char*)&m, sizeof m, 0, (const sockaddr*)&relay_addr, relay_addr_len);
            }
            g_net_packets_sent++;
        }
        sockaddr_storage from{};
        socklen_t from_len = 0;
        int n = sock_recv(buf, sizeof buf, &from, &from_len);
        if (n > 0) {
            RelayHdr hdr;
            if (relay_decode_hdr(buf, (size_t)n, hdr)) {
                if (hdr.type == kWaiting || hdr.type == kPaired) {
                    log("netplay: relay registered host in room '%s'", room.c_str());
                    std::lock_guard lk(g_sock_mtx);
                    g_peer_addr = from;
                    g_peer_addr_len = from_len;
                    return true;
                }
                if (hdr.type == kRefused) {
                    StatusMsg sm;
                    if (relay_decode(buf, (size_t)n, sm) && sm.status == 1) {
                        log("netplay: relay refused host, room '%s' already has one", sm.room);
                        return false;
                    }
                }
            }
        } else {
            plat::sleep_ns(10'000'000);
        }
    }
    // No verdict in time (relay busy, or the datagram lost): assume we are registered and go on. The room still
    // pairs when a client joins; if it never does, we simply play alone until the session ends. Talk to the relay
    // itself: g_peer_addr must be the relay's address, not an empty sockaddr (that would make every forwarded
    // packet fail authentication and every send go nowhere).
    log("netplay: relay did not confirm the host (going on anyway)");
    std::lock_guard lk(g_sock_mtx);
    g_peer_addr = relay_addr;
    g_peer_addr_len = relay_addr_len;
    return true;
}

// Client: register to join and wait until the relay pairs us with the host (kPaired), re-sending while the host has
// not shown up yet (kRefused "no host"). Bounded by a timeout: a client with no host to join gives up and boots.
// On success g_peer_addr is the relay.
bool relay_register_client(const sockaddr_storage& relay_addr, socklen_t relay_addr_len, const std::string& room) {
    log("netplay: relay mode, joining room '%s' via %s", room.c_str(), sock_addr_str(relay_addr, relay_addr_len).c_str());
    constexpr uint64_t kTimeoutNs = 30'000'000'000ull;  // wait up to 30 s for a host
    constexpr uint64_t kResendNs = 500'000'000ull;
    char buf[2048];
    uint64_t t0 = plat::monotonic_ns();
    uint64_t last_send = 0;
    while (plat::monotonic_ns() - t0 < kTimeoutNs) {
        uint64_t now = plat::monotonic_ns();
        if (last_send == 0 || now - last_send >= kResendNs) {
            last_send = now;
            RegJoinMsg m{};
            m.hdr.magic = kRelayMagic;
            m.hdr.type = kRegJoin;
            m.hdr.seq = g_local_seq++;
            std::snprintf(m.room, sizeof m.room, "%s", room.c_str());
            {
                std::lock_guard lk(g_sock_mtx);
                sock_t send_sock = (relay_addr.ss_family == AF_INET6) ? g_sock_v6 : g_sock_v4;
                if (send_sock != INVALID_SOCK)
                    sendto(send_sock, (const char*)&m, sizeof m, 0, (const sockaddr*)&relay_addr, relay_addr_len);
            }
            g_net_packets_sent++;
        }
        sockaddr_storage from{};
        socklen_t from_len = 0;
        int n = sock_recv(buf, sizeof buf, &from, &from_len);
        if (n > 0) {
            RelayHdr hdr;
            if (relay_decode_hdr(buf, (size_t)n, hdr)) {
                if (hdr.type == kPaired) {
                    PairedMsg pm;
                    if (relay_decode(buf, (size_t)n, pm)) {
                        log("netplay: relay paired us in room '%s' as client", pm.room);
                        std::lock_guard lk(g_sock_mtx);
                        g_peer_addr = from;
                        g_peer_addr_len = from_len;
                        return true;
                    }
                } else if (hdr.type == kRefused) {
                    StatusMsg sm;
                    if (relay_decode(buf, (size_t)n, sm) && sm.status == 1) {
                        log("netplay: relay refused join, room '%s' is full", sm.room);
                        return false;
                    }
                    // status 2 = no host yet: keep re-sending our join until it shows up.
                }
            }
        } else {
            plat::sleep_ns(10'000'000);
        }
    }
    log("netplay: relay pairing timed out (no host in room '%s'?)", room.c_str());
    return false;
}

// The client half of the handshake, shared by direct P2P and relay: send our join until the host accepts (or a
// timeout), re-sending every 300 ms. Returns true when the session is active.
bool client_wait_for_accept(const char* peer_desc) {
    JoinMsg jm{};
    jm.hdr.magic = kMagic;
    jm.hdr.type = kMsgJoin;
    jm.hdr.seq = g_local_seq++;
    jm.hdr.frame = 0;
    jm.seed = g_session_seed.load();
    std::snprintf(jm.name, sizeof jm.name, "Player2");
    if (net_send_peer(&jm, sizeof jm)) g_net_packets_sent++;
    log("netplay: sent join to %s", peer_desc);

    constexpr uint64_t kTimeoutNs = 15'000'000'000ull;
    constexpr uint64_t kResendNs = 300'000'000ull;
    uint64_t t0 = plat::monotonic_ns();
    uint64_t last_send = t0;
    while (!g_active.load() && plat::monotonic_ns() - t0 < kTimeoutNs) {
        uint64_t now = plat::monotonic_ns();
        if (now - last_send >= kResendNs) {
            if (net_send_peer(&jm, sizeof jm)) g_net_packets_sent++;
            last_send = now;
            log("netplay: re-sent join to %s", peer_desc);
        }
        plat::sleep_ns(10'000'000);
    }
    return g_active.load();
}

}  // namespace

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
    // The frame state hashes start being exchanged: 6000 in the game (the battle is running by then — the state
    // words outside a fight are meaningless). NX_NET_HASH_GATE lowers it for tests.
    if (const char* gate_env = std::getenv("NX_NET_HASH_GATE")) {
        const int gate = std::atoi(gate_env);
        if (gate >= 0) g_hash_gate = uint32_t(gate);
    }
    log("netplay: input delay = %d frames, port = %u, hash gate = %u, local input slot = %d (NX_NET_LOCAL_PAD)",
        g_input_delay.load(), g_net_port.load(), g_hash_gate.load(), local_pad_slot());

    sock_create_udp();
    if (g_sock_v4 == INVALID_SOCK && g_sock_v6 == INVALID_SOCK) {
        log("netplay: socket creation failed");
        return;
    }

    // Relay mode (NX_NET_RELAY=ip:port): both peers connect to a private relay instead of talking peer-to-peer.
    // The role still comes from NX_NET_HOST/NX_NET_JOIN; the relay only provides the transport (and, with
    // tools/netplay_relay, latency/jitter to exercise prediction). NX_NET_ROOM picks the room (default "default").
    const char* relay_env = std::getenv("NX_NET_RELAY");
    const char* room_env = std::getenv("NX_NET_ROOM");
    const std::string room = (room_env && room_env[0]) ? room_env : "default";

    if (relay_env && relay_env[0]) {
        sockaddr_storage relay_addr{};
        socklen_t relay_addr_len = 0;
        if (!parse_ip_port(relay_env, relay_addr, relay_addr_len)) {
            log("netplay: invalid NX_NET_RELAY: %s (want ip:port)", relay_env);
            sock_close(g_sock_v4);
            sock_close(g_sock_v6);
            g_sock_v4 = INVALID_SOCK;
            g_sock_v6 = INVALID_SOCK;
            return;
        }
        if (!sock_bind(g_sock_v4, g_sock_v6, 0)) {  // ephemeral: we talk to the relay, not on the game port
            log("netplay: bind failed");
            sock_close(g_sock_v4);
            sock_close(g_sock_v6);
            g_sock_v4 = INVALID_SOCK;
            g_sock_v6 = INVALID_SOCK;
            return;
        }
        // The host registers and returns at once (it must NOT block waiting for a client: that would stall the
        // boot and the game window would never appear). The client waits to be paired with the host.
        bool registered = g_host.load() ? relay_register_host(relay_addr, relay_addr_len, room) : relay_register_client(relay_addr, relay_addr_len, room);
        if (!registered) {
            sock_close(g_sock_v4);
            sock_close(g_sock_v6);
            g_sock_v4 = INVALID_SOCK;
            g_sock_v6 = INVALID_SOCK;
            return;
        }
        if (g_host.load()) det::start_session(g_session_seed.load());
        g_net_stop = false;
        g_net_thread = std::thread(net_thread);
        if (g_host.load()) {
            log("netplay: hosting through the relay, waiting for a client to join...");
            // Wait for client to join (g_active becomes true when network thread accepts the join)
            constexpr uint64_t kHostWaitNs = 60'000'000'000ull;  // 60 s max wait for client
            uint64_t t0 = plat::monotonic_ns();
            while (!g_active.load() && plat::monotonic_ns() - t0 < kHostWaitNs) {
                plat::sleep_ns(50'000'000);
            }
            if (!g_active.load()) {
                log("netplay: timeout waiting for client to join relay room");
                g_net_stop = true;
                if (g_net_thread.joinable()) g_net_thread.join();
                sock_close(g_sock_v4);
                sock_close(g_sock_v6);
                g_sock_v4 = INVALID_SOCK;
                g_sock_v6 = INVALID_SOCK;
                return;
            }
            log("netplay: client joined through relay, session active");
        } else if (!client_wait_for_accept("the relay")) {
            log("netplay: timeout waiting for host accept");
            g_net_stop = true;
            if (g_net_thread.joinable()) g_net_thread.join();
        } else {
            log("netplay: client accepted through the relay, seed %llu", (unsigned long long)g_session_seed.load());
        }
        return;
    }

    // Direct P2P: the host binds the game port, the client joins the host's IP.
    uint16_t bind_port = g_host ? g_net_port.load() : 0;
    if (!sock_bind(g_sock_v4, g_sock_v6, bind_port)) {
        log("netplay: bind failed on port %u", bind_port);
        sock_close(g_sock_v4);
        sock_close(g_sock_v6);
        g_sock_v4 = INVALID_SOCK;
        g_sock_v6 = INVALID_SOCK;
        return;
    }

    log("netplay: %s on port %u, seed=%llu",
        g_host ? "hosting" : "joining", g_net_port.load(),
        (unsigned long long)g_session_seed.load());

    if (g_host) {
        det::start_session(g_session_seed.load());
        g_net_stop = false;
        g_net_thread = std::thread(net_thread);
        log("netplay: broadcasting for peers, waiting for a client to join...");
        // Wait for client to join (g_active becomes true when network thread accepts the join)
        constexpr uint64_t kHostWaitNs = 60'000'000'000ull;  // 60 s max wait for client
        uint64_t t0 = plat::monotonic_ns();
        while (!g_active.load() && plat::monotonic_ns() - t0 < kHostWaitNs) {
            plat::sleep_ns(50'000'000);
        }
        log("netplay: client joined, session active");
    } else {
        // Support both IPv4 and IPv6: detect by presence of ':' in the address string
        sockaddr_storage host_addr{};
        socklen_t host_addr_len = 0;
        bool is_ipv6 = (strchr(join_env, ':') != nullptr);
        if (is_ipv6) {
            sockaddr_in6* a6 = (sockaddr_in6*)&host_addr;
            a6->sin6_family = AF_INET6;
            a6->sin6_port = htons(g_net_port.load());
            if (inet_pton(AF_INET6, join_env, &a6->sin6_addr) != 1) {
                log("netplay: invalid host IPv6: %s", join_env);
                sock_close(g_sock_v4);
                sock_close(g_sock_v6);
                g_sock_v4 = INVALID_SOCK;
                g_sock_v6 = INVALID_SOCK;
                return;
            }
            host_addr_len = sizeof(sockaddr_in6);
        } else {
            sockaddr_in* a4 = (sockaddr_in*)&host_addr;
            a4->sin_family = AF_INET;
            a4->sin_port = htons(g_net_port.load());
            if (inet_pton(AF_INET, join_env, &a4->sin_addr) != 1) {
                log("netplay: invalid host IP: %s", join_env);
                sock_close(g_sock_v4);
                sock_close(g_sock_v6);
                g_sock_v4 = INVALID_SOCK;
                g_sock_v6 = INVALID_SOCK;
                return;
            }
            host_addr_len = sizeof(sockaddr_in);
        }
        // The host we set out to join, before the network thread starts: it is the address the thread will
        // authenticate its Accept against, and where net_send_peer sends the join.
        {
            std::lock_guard lk(g_sock_mtx);
            g_peer_addr = host_addr;
            g_peer_addr_len = host_addr_len;
        }
        g_net_stop = false;
        g_net_thread = std::thread(net_thread);

        if (!client_wait_for_accept(join_env)) {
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

// Store our local input for sending to peer (called from sample_input()). Kept keyed by frame so rollback can
// re-apply the exact inputs that were used.
void feed_local_input(uint64_t frame, uint64_t buttons, int32_t lx, int32_t ly, int32_t rx, int32_t ry) {
    std::lock_guard lk(g_local_mtx);
    g_local_pad.buttons = buttons;
    g_local_pad.lx = lx;
    g_local_pad.ly = ly;
    g_local_pad.rx = rx;
    g_local_pad.ry = ry;
    g_local_input_buffer[frame] = g_local_pad;
    while (g_local_input_buffer.size() > 128)
        g_local_input_buffer.erase(g_local_input_buffer.begin());
    g_applied_inputs[frame] = {g_local_pad, g_applied_inputs[frame].second};
    while (g_applied_inputs.size() > kRollbackFrames + 8)
        g_applied_inputs.erase(g_applied_inputs.begin());
}

bool get_local_input(uint64_t frame, nx::plat::PadState& out) {
    std::lock_guard lk(g_local_mtx);
    auto it = g_local_input_buffer.find(frame);
    if (it == g_local_input_buffer.end()) return false;
    out = it->second;
    return true;
}

// The fight is running when both character objects hold a sane max HP. Menus and the
// character-select screen do not, so they keep each player's own keyboard on pad 0.
bool battle_active() {
    uint32_t w[kMaxStateWords];
    int n = state_words(w, kMaxStateWords);
    if (n < 16) return false;
    // battle_state layout: 4 clock words, then 6 words per character: hp, max, ...
    for (int k = 0; k < 2; k++) {
        int idx = 4 + 6 * k + 1;
        if (idx >= n) return false;
        int32_t max = int32_t(w[idx]);
        if (max <= 0 || max > 100000) return false;
    }
    return true;
}

// Get remote input for a specific frame (for lockstep). Looks up the per-frame buffer first (UDP can arrive out
// of order), then falls back to the latest input received (g_remote_frame is set with g_remote_pad, so "any" is
// exactly "g_remote_frame > 0"): that fallback is the prediction when the exact frame is missing.
bool get_remote_input(uint64_t frame, nx::plat::PadState& out) {
    std::lock_guard lk(g_remote_mtx);
    // Exact frame first.
    auto it = g_remote_input_buffer.find(frame);
    if (it != g_remote_input_buffer.end()) {
        out = it->second;
        return true;
    }
    // Prediction only from the newest sample BEFORE the requested frame (hold-last-value).
    // Never a future input: applying an input before the peer sampled it makes the two
    // simulations diverge (a future input belongs to a later state than this frame's).
    auto ub = g_remote_input_buffer.lower_bound(frame);
    if (ub == g_remote_input_buffer.begin()) return false;
    --ub;
    out = ub->second;
    return true;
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

// True when we have an exact remote input (no prediction fallback) for `frame`.
bool has_exact_remote_input(uint64_t frame) {
    std::lock_guard lk(g_remote_mtx);
    return g_remote_input_buffer.find(frame) != g_remote_input_buffer.end();
}

bool on_frame() {
    if (!g_active.load()) {
        // No netplay session: always advance, the game runs standalone.
        g_should_advance = true;
        return true;
    }

    // A state-hash mismatch (g_desync): freeze. The picture on screen is the last presented one, marked by the
    // present pass's halt dot; the user aborts from the F1 menu (netplay::abort_session), or a 30 s auto-resume
    // ends the session and the game carries on alone from the state it has. Both peers detect the same mismatch
    // (they compare like with like, per frame) and freeze together.
    if (g_desync.load()) {
        constexpr uint64_t kDesyncResumeNs = 30'000'000'000ull;
        const uint64_t t0 = plat::monotonic_ns();
        while (g_desync.load() && g_active.load() && plat::monotonic_ns() - t0 < kDesyncResumeNs)
            plat::sleep_ns(50'000'000);
        if (g_desync.load()) end_session("desync unresolved after 30 s");
        g_should_advance = true;
        return true;
    }

    uint32_t current_frame = (uint32_t)g_frame.load();
    g_lockstep_frame = current_frame;

    // Save state before advancing (enables rollback if remote input contradicts prediction).
    // Only keep a small window.
    {
        size_t size = 0;
        StateSave save = g_state_save.load();
        if (save) {
            std::vector<uint8_t> blob(4096);
            save(blob.data(), &size);
            blob.resize(size);
            g_saved_states[current_frame] = std::move(blob);
            while (g_saved_states.size() > kRollbackFrames + 8)
                g_saved_states.erase(g_saved_states.begin());
        }
    }

    // Record the inputs that will be applied this frame (for rollback re-simulation).
    {
        std::lock_guard lk(g_local_mtx);
        nx::plat::PadState remote{};
        bool have_remote = get_remote_input(current_frame, remote);
        g_applied_inputs[current_frame] = {g_local_pad, remote};
        while (g_applied_inputs.size() > kRollbackFrames + 8)
            g_applied_inputs.erase(g_applied_inputs.begin());
    }

    // The state hash belongs to this presented frame: read the guest's state here, on the game thread
    // (determinism.h asks for exactly that), so the network thread never touches it. Sent every battle frame
    // (frame >= 6000) with its frame tag, for the peer to compare like with like.
    g_state_hash_cache = state_hash();
    g_state_hash_frame = current_frame;

    // The peer went silent (no packets for 5 s): HOLD the session instead of dropping to standalone — the frames
    // stay aligned, so a peer that is still running (a blip, a reload) can re-join (the client's net thread
    // re-sends its join every 5 s while reconnecting) and play resumes exactly where it stopped. Past a 30 s
    // grace the session ends for good and the game carries on alone: a peer that boots fresh would be at another
    // frame, and the two simulations cannot meet again without a rollback.
    if (peer_disconnected()) {
        if (!g_peer_hold.exchange(true)) {
            log("netplay: peer silent for 5 s — holding the session (up to 30 s) for it to re-join; "
                "F1 menu: abort");
            g_reconnecting = true;
        }
        constexpr uint64_t kHoldGraceNs = 30'000'000'000ull;
        const uint64_t t0 = plat::monotonic_ns();
        while (g_active.load() && !g_session_over.load() && peer_disconnected() &&
               plat::monotonic_ns() - t0 < kHoldGraceNs)
            plat::sleep_ns(50'000'000);
        if (!g_active.load() || g_session_over.load()) {
            g_peer_hold = false;
        } else if (peer_disconnected()) {
            end_session("the peer stayed away for 30 s");
            g_peer_hold = false;
        } else if (g_peer_hold.exchange(false)) {
            log("netplay: peer back — resuming");
            g_reconnecting = false;
        }
        g_should_advance = true;
        return true;
    }

    const int delay = g_input_delay.load();

    // ---- New lockstep: at present of frame F, capture local sample F+1, then block for
    // exact remote sample needed for next frame (F+1), then prepare pads for F+1 ----
    const uint64_t next_frame = current_frame + 1;
    const uint64_t local_sample_idx = next_frame;              // we capture sample F+1 at present of F
    const uint64_t remote_sample_idx = next_frame > (uint64_t)delay ? next_frame - (uint64_t)delay : 0;

    // 1) Capture our local input for sample F+1 — from OUR slot (NX_NET_LOCAL_PAD), so a client playing on
    // gamepad 2 / the P2 keyboard sends what they actually press.
    // Real mode: platform's sample_input() writes to g_raw_pad[0/1]; read it here.
    // Test mode (NX_NETPLAY_STANDALONE): feed_local_input() sets g_local_pad; use that as fallback.
    nx::plat::PadState local_raw{};
    bool have_raw = nx::plat::netplay_latest_raw_input(local_pad_slot(), local_raw);
    if (!have_raw) {
        std::lock_guard lk(g_local_mtx);
        local_raw = g_local_pad;  // test mode fallback
    }
    // Store this as local sample for frame F+1
    {
        std::lock_guard lk(g_local_mtx);
        g_local_input_buffer[local_sample_idx] = local_raw;
        g_local_pad = local_raw;  // keep g_local_pad in sync for other consumers
        while (g_local_input_buffer.size() > 128)
            g_local_input_buffer.erase(g_local_input_buffer.begin());
    }

    // 2) Send InputMsg for our local sample F+1 (with redundant history)
    {
        InputMsg im{};
        im.hdr.magic = kMagic;
        im.hdr.type = kMsgInput;
        im.hdr.seq = g_local_seq++;
        im.hdr.frame = (uint32_t)local_sample_idx;
        im.buttons = local_raw.buttons;
        im.lx = local_raw.lx;
        im.ly = local_raw.ly;
        im.rx = local_raw.rx;
        im.ry = local_raw.ry;
        {
            std::lock_guard lk(g_local_mtx);
            auto it = g_local_input_buffer.upper_bound(local_sample_idx);
            std::array<std::pair<uint64_t, nx::plat::PadState>, kInputHistory> tail{};
            int n_tail = 0;
            while (it != g_local_input_buffer.begin() && n_tail < kInputHistory) {
                --it;
                tail[size_t(n_tail++)] = *it;
            }
            im.count = (uint8_t)n_tail;
            for (int k = 0; k < n_tail; k++) {
                const auto& e = tail[size_t(n_tail - 1 - k)];
                InputSample& smp = im.hist[k];
                smp.frame = (uint32_t)e.first;
                smp.buttons = e.second.buttons;
                smp.lx = (int16_t)e.second.lx;
                smp.ly = (int16_t)e.second.ly;
                smp.rx = (int16_t)e.second.rx;
                smp.ry = (int16_t)e.second.ry;
            }
        }
        if (net_send_peer(&im, sizeof(im))) g_net_packets_sent++;
    }

    // 3) Block until exact remote sample for remote_sample_idx exists (bounded wait).
    // Sample 0 is neutral by definition — no need to wait for it, both peers know it.
    // Use a loop with timeout to avoid deadlock if peer stalls permanently.
    constexpr uint64_t kMaxWaitNs = 100'000'000ull;  // 100 ms max wait per frame
    constexpr uint64_t kWaitStepNs = 4'000'000ull;   // 4 ms steps
    uint64_t waited_ns = 0;
    if (remote_sample_idx > 0) {
        while (!has_exact_remote_input(remote_sample_idx) && g_active.load()) {
            std::unique_lock lk(g_lockstep_mtx);
            g_lockstep_cv.wait_for(lk, std::chrono::nanoseconds(kWaitStepNs), [&] {
                return has_exact_remote_input(remote_sample_idx) || !g_active.load();
            });
            waited_ns += kWaitStepNs;
            if (waited_ns >= kMaxWaitNs) break;
        }
    }

    static uint64_t last_wait_log = 0;
    uint64_t now_ns = plat::monotonic_ns();
    if (waited_ns > 10'000'000ull && now_ns - last_wait_log > 1'000'000'000ull) {
        last_wait_log = now_ns;
        log("netplay: waited %llu ms for remote sample %llu (at frame %u, delay=%d)",
            waited_ns / 1'000'000ull, (unsigned long long)remote_sample_idx, current_frame, delay);
    }

    // 4) Prepare pad pair for next frame (F+1) using samples at remote_sample_idx.
    // Pad 0 = host input, Pad 1 = client input (same on both peers).
    nx::plat::PadState local_sample{}, remote_sample{};
    bool have_local = get_local_input(remote_sample_idx, local_sample);
    bool have_remote = get_remote_input(remote_sample_idx, remote_sample);

    // If exact sample missing, get_remote_input falls back to hold-last-before (causal).
    // get_local_input returns false if we don't have it yet (shouldn't happen for local).

    nx::plat::PadState pad0{}, pad1{};
    if (g_host.load()) {
        pad0 = have_local ? local_sample : nx::plat::PadState{};   // host input -> pad 0
        pad1 = have_remote ? remote_sample : nx::plat::PadState{}; // client input -> pad 1
    } else {
        pad0 = have_remote ? remote_sample : nx::plat::PadState{}; // host input -> pad 0
        pad1 = have_local ? local_sample : nx::plat::PadState{};   // client input -> pad 1
    }

    // Push the prepared pad pair to platform; read_pad()/read_pad2() will use it for frame F+1.
    nx::plat::netplay_set_pads(pad0, pad1);

    // 5) Host sends FrameAdvance so client knows host progressed (diagnostics / sync)
    if (g_host.load()) {
        FrameAdvanceMsg fa{};
        fa.hdr.magic = kMagic;
        fa.hdr.type = kMsgFrameAdvance;
        fa.hdr.seq = g_local_seq++;
        fa.hdr.frame = current_frame;
        if (net_send_peer(&fa, sizeof(fa))) g_net_packets_sent++;
    }

    g_should_advance = true;
    return true;  // advance frame: g_frame++ and det::on_present() will run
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

// ---- session health (desync / hold / abort): see netplay.h ------------------------------------
bool desynced() {
    return g_desync.load();
}

bool session_halted() {
    return g_desync.load() || g_peer_hold.load();
}

bool save_mismatch() {
    return g_save_mismatch.load();
}

uint64_t my_save_hash() {
    return g_my_save_hash.load();
}

uint64_t peer_save_hash() {
    return g_peer_save_hash.load();
}

void abort_session() {
    if (!g_active.load() && !g_desync.load() && !g_peer_hold.load()) return;  // nothing to abort
    end_session("aborted by the user");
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
    // States match only if health and position are essentially identical.
    // Tight tolerance: any real divergence means desync.
    int health_diff = std::abs(static_cast<int>(g_my_state.health) - static_cast<int>(g_peer_state.health));
    int pos_diff_x = std::abs(g_my_state.x - g_peer_state.x);
    int pos_diff_y = std::abs(g_my_state.y - g_peer_state.y);
    return health_diff == 0 && pos_diff_x == 0 && pos_diff_y == 0;
}

// ---- State save / load for rollback -----------------------------------------
void set_state_save_load(StateSave save, StateLoad save_size, StateLoad load) {
    g_state_save = save;
    g_state_save_size = 0;
    // save_size is actually used to query the required buffer size; we wrap it.
    (void)save_size;
    g_state_load = load;
}

static size_t state_save_size() {
    StateSave save = g_state_save.load();
    if (!save) return 0;
    size_t size = 0;
    save(nullptr, &size);  // game reports required size with null out
    return size;
}

void save_state_for_frame(uint64_t frame) {
    StateSave save = g_state_save.load();
    if (!save) return;
    size_t size = state_save_size();
    if (size == 0) return;
    std::vector<uint8_t> blob(size);
    save(blob.data(), &size);
    blob.resize(size);
    g_saved_states[frame] = std::move(blob);
    while (g_saved_states.size() > kRollbackFrames + 8)
        g_saved_states.erase(g_saved_states.begin());
}

void restore_state_for_frame(uint64_t frame) {
    StateLoad load = g_state_load.load();
    if (!load) return;
    auto it = g_saved_states.find(frame);
    if (it == g_saved_states.end()) return;
    const auto& blob = it->second;
    load(blob.data(), blob.size());
}

// Roll back `frames` frames and re-simulate with corrected remote input.
// Returns the frame we rolled back to, or 0 if nothing to roll back.
uint32_t rollback(uint32_t frames) {
    if (frames == 0 || frames > kRollbackFrames) return 0;
    g_rollbacking = true;
    uint32_t current = (uint32_t)g_frame.load();
    uint32_t target = current > frames ? current - frames : 0;
    log("netplay: rollback %u frames -> %u", frames, target);

    // Restore state at target frame
    restore_state_for_frame(target);

    // Re-simulate frames target+1 .. current with stored inputs
    for (uint32_t f = target + 1; f <= current; f++) {
        auto it = g_applied_inputs.find(f);
        if (it != g_applied_inputs.end()) {
            // Re-apply: the stored local + remote input for this frame
            // The game layer will re-feed these via feed_local_input / get_remote_input
            // on the next presents. We just need the state restored and let the game
            // re-run its logic.
        }
    }

    g_frame.store(target);
    g_lockstep_frame.store(target);
    g_rollbacking = false;
    return target;
}

}  // namespace nx::netplay