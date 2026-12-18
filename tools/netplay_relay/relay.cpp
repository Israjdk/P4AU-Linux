// Private netplay relay: a small dedicated UDP server both peers connect to instead of talking peer-to-peer.
// It pairs a host and a client for a room, then forwards their game packets (the NXNP protocol) between them,
// adding a configurable one-way latency and jitter. That lets you exercise netplay — and later rollback
// prediction — on one machine, or across machines without port-forwarding, through a server you control.
//
//   ./netplay_relay --port 27016 --latency 30 --jitter 10
//
// Then each peer is launched with NX_NET_RELAY=127.0.0.1:27016 and the same NX_NET_ROOM (netplay.cpp).
//
// Control protocol: runtime/src/netplay/relay_proto.h. Game traffic is the NXNP protocol (netplay_proto.h),
// which the relay never parses — it only forwards it. Linux/POSIX only (the project targets Linux for now).
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <netinet/in.h>
#include <poll.h>
#include <random>
#include <string>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <vector>

#include "relay_proto.h"

using namespace nx::relay;

namespace {

std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop = true; }

// ---- config ------------------------------------------------------------------
int g_port = 27016;
std::string g_bind = "0.0.0.0";  // the interface to listen on: 0.0.0.0 (all), 127.0.0.1 (local only), or a LAN/Tailscale IP
uint64_t g_latency_ns = 0;  // one-way, added to every forwarded packet
uint64_t g_jitter_ns = 0;   // extra random 0..jitter per packet
bool g_quiet = false;

void logf(const char* fmt, ...) {
    if (g_quiet) return;
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
    std::fflush(stderr);
}

// ---- addresses ---------------------------------------------------------------
std::string addr_key(const sockaddr_in& a) {
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
    return std::string(ip) + ":" + std::to_string(ntohs(a.sin_port));
}

// ---- rooms and peers ---------------------------------------------------------
struct Room {
    sockaddr_in host{};
    bool has_host = false;
    sockaddr_in client{};
    bool has_client = false;
};

struct Peer {
    std::string room;
    uint8_t role = 0;  // kRoleHost / kRoleClient
    bool paired = false;
    uint64_t last_seen = 0;  // mono_ns of its last packet; a peer silent this long is treated as gone
};

std::map<std::string, Room> g_rooms;
std::map<std::string, Peer> g_peers;  // keyed by addr_key

// A peer that has sent nothing for this long is considered gone, so its slot can be reused: peers get a new
// ephemeral port on every restart, and without this a restarted client would be told the room is "full" by its
// own previous (now dead) address.
constexpr uint64_t kPeerStaleNs = 15'000'000'000ull;  // 15 s

// ---- latency scheduling ------------------------------------------------------
struct Pending {
    uint64_t send_ns;
    sockaddr_in dest{};
    std::vector<uint8_t> data;
    bool operator>(const Pending& o) const { return send_ns > o.send_ns; }
};
// Min-heap by send_ns.
std::vector<Pending> g_pending;

uint64_t mono_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1'000'000'000ull + uint64_t(ts.tv_nsec);
}

std::mt19937_64 g_rng{std::random_device{}()};

void schedule_forward(const sockaddr_in& dest, const uint8_t* data, size_t len, uint64_t now) {
    Pending p;
    uint64_t jitter = g_jitter_ns ? (g_rng() % g_jitter_ns) : 0;
    p.send_ns = now + g_latency_ns + jitter;
    p.dest = dest;
    p.data.assign(data, data + len);
    // Keep the vector sorted by send_ns so g_pending[0] is the earliest (the poll timeout reads it). The queue
    // stays tiny at fighting-game rates, so push_back + bubble-up is plenty.
    g_pending.push_back(std::move(p));
    size_t i = g_pending.size() - 1;
    while (i > 0 && g_pending[i - 1].send_ns > g_pending[i].send_ns) {
        std::swap(g_pending[i - 1], g_pending[i]);
        i--;
    }
}

void flush_due(int sock, uint64_t now) {
    size_t kept = 0;
    for (size_t i = 0; i < g_pending.size(); i++) {
        if (g_pending[i].send_ns > now) {
            if (kept != i) g_pending[kept] = std::move(g_pending[i]);
            kept++;
        } else {
            sendto(sock, g_pending[i].data.data(), g_pending[i].data.size(), 0,
                   (const sockaddr*)&g_pending[i].dest, sizeof(g_pending[i].dest));
        }
    }
    g_pending.resize(kept);
}

// ---- control -----------------------------------------------------------------
int g_seq = 0;

void send_control(int sock, const sockaddr_in& to, uint8_t type, const char* room, uint8_t extra = 0) {
    if (type == kPaired) {
        PairedMsg m{};
        m.hdr.magic = kRelayMagic;
        m.hdr.type = type;
        m.hdr.seq = ++g_seq;
        std::snprintf(m.room, sizeof m.room, "%s", room);
        m.role = extra;
        sendto(sock, &m, sizeof m, 0, (const sockaddr*)&to, sizeof to);
    } else {
        StatusMsg m{};
        m.hdr.magic = kRelayMagic;
        m.hdr.type = type;
        m.hdr.seq = ++g_seq;
        std::snprintf(m.room, sizeof m.room, "%s", room);
        m.status = extra;
        sendto(sock, &m, sizeof m, 0, (const sockaddr*)&to, sizeof to);
    }
}

// Peers re-send their registration every ~500 ms until paired (a control datagram can be lost), so these
// handlers are idempotent: a repeat from the same address re-confirms without re-logging or re-announcing.
// Whether the peer at `key` has sent something recently (so its room slot is genuinely taken, not a dead peer's).
bool peer_alive(const std::string& key, uint64_t now) {
    auto it = g_peers.find(key);
    return it != g_peers.end() && (now - it->second.last_seen) <= kPeerStaleNs;
}

// Whether the peer at `key` sent something within `window_ns` — tighter than peer_alive: the lobby's "active"
// flag tells a room that is being played or pinged from a zombie the reaper has not collected yet.
bool peer_seen_recent(const std::string& key, uint64_t now, uint64_t window_ns) {
    auto it = g_peers.find(key);
    return it != g_peers.end() && (now - it->second.last_seen) <= window_ns;
}

// Drop peers that have gone silent, and rooms nobody can use any more (no live host and no live client). Peers get
// a new ephemeral port on every restart, so without this both maps would grow without bound and a restarted client
// could be told its room is "full" by its own dead address. An active session keeps exchanging packets, so its
// peers' last_seen stays fresh and is never touched here; a host alone in a room keeps itself alive with its pings.
void cleanup_stale(uint64_t now) {
    for (auto it = g_peers.begin(); it != g_peers.end();) {
        if (now - it->second.last_seen > kPeerStaleNs)
            it = g_peers.erase(it);
        else
            ++it;
    }
    for (auto it = g_rooms.begin(); it != g_rooms.end();) {
        const Room& r = it->second;
        const bool host_ok = r.has_host && peer_alive(addr_key(r.host), now);
        const bool client_ok = r.has_client && peer_alive(addr_key(r.client), now);
        if (!host_ok && !client_ok)
            it = g_rooms.erase(it);
        else
            ++it;
    }
}

void handle_control(int sock, const sockaddr_in& from, const uint8_t* buf, size_t n, uint64_t now) {
    RelayHdr hdr;
    if (!relay_decode_hdr(buf, n, hdr)) return;

    if (hdr.type == kRegHost) {
        RegHostMsg m;
        if (!relay_decode(buf, n, m)) return;
        std::string room(m.room);
        if (room.empty()) room = "default";
        Room& r = g_rooms[room];
        const bool same = r.has_host && addr_key(r.host) == addr_key(from);
        // A different address only blocks us if that host is still around; a stale one is replaced (it restarted).
        if (r.has_host && !same && peer_alive(addr_key(r.host), now)) {
            logf("refused host %s: room '%s' already has a host", addr_key(from).c_str(), room.c_str());
            send_control(sock, from, kRefused, room.c_str(), 1);  // 1 = full
            return;
        }
        r.host = from;
        r.has_host = true;
        Peer& p = g_peers[addr_key(from)];
        p.room = room;
        p.role = kRoleHost;
        p.last_seen = now;
        if (r.has_client) {
            if (!same) logf("host %s joined room '%s' (client already waiting)", addr_key(from).c_str(), room.c_str());
            p.paired = true;
            g_peers[addr_key(r.client)].paired = true;
            send_control(sock, from, kPaired, room.c_str(), kRoleHost);
            send_control(sock, r.client, kPaired, room.c_str(), kRoleClient);
            if (!same)
                logf("room '%s' paired: host %s <-> client %s", room.c_str(), addr_key(r.host).c_str(),
                     addr_key(r.client).c_str());
        } else {
            p.paired = false;
            if (!same) {
                logf("host %s registered for room '%s', waiting for a client", addr_key(from).c_str(), room.c_str());
                send_control(sock, from, kWaiting, room.c_str(), kWaiting);
            }
        }
    } else if (hdr.type == kRegJoin) {
        RegJoinMsg m;
        if (!relay_decode(buf, n, m)) return;
        std::string room(m.room);
        if (room.empty()) room = "default";
        auto it = g_rooms.find(room);
        // No host yet (or its host went stale): the client will re-send its join; tell it to keep trying
        // (status 2 = no host) rather than pairing it with a dead address.
        if (it == g_rooms.end() || !it->second.has_host || !peer_alive(addr_key(it->second.host), now)) {
            send_control(sock, from, kRefused, room.c_str(), 2);
            return;
        }
        Room& r = it->second;
        const bool same = r.has_client && addr_key(r.client) == addr_key(from);
        // A different address only makes the room "full" if that client is still around; a stale one is replaced
        // (it restarted, with a new ephemeral port).
        if (r.has_client && !same && peer_alive(addr_key(r.client), now)) {
            logf("refused join %s: room '%s' is full", addr_key(from).c_str(), room.c_str());
            send_control(sock, from, kRefused, room.c_str(), 1);  // 1 = full
            return;
        }
        r.client = from;
        r.has_client = true;
        Peer& pc = g_peers[addr_key(from)];
        pc.room = room;
        pc.role = kRoleClient;
        pc.paired = true;
        pc.last_seen = now;
        if (auto h = g_peers.find(addr_key(r.host)); h != g_peers.end()) h->second.paired = true;
        if (!same) logf("client %s joined room '%s'", addr_key(from).c_str(), room.c_str());
        send_control(sock, r.host, kPaired, room.c_str(), kRoleHost);
        send_control(sock, from, kPaired, room.c_str(), kRoleClient);
        if (!same)
            logf("room '%s' paired: host %s <-> client %s", room.c_str(), addr_key(r.host).c_str(),
                 addr_key(r.client).c_str());
    } else if (hdr.type == kListRooms) {
        // Read-only room browser support: report the current rooms. The sender is not registered (the in-game
        // lobby asks before choosing a room), so this never affects pairing or forwarding.
        RoomListMsg list{};
        list.hdr.magic = kRelayMagic;
        list.hdr.type = kRoomList;
        list.hdr.seq = ++g_seq;
        int n_rooms = 0;
        for (const auto& [name, r] : g_rooms) {
            if (n_rooms >= kMaxRoomsListed) break;
            if (!r.has_host || !peer_alive(addr_key(r.host), now)) continue;  // skip empty or gone rooms
            RoomInfo& ri = list.rooms[n_rooms++];
            std::snprintf(ri.name, sizeof ri.name, "%s", name.c_str());
            ri.has_host = 1;
            ri.has_client = r.has_client ? 1 : 0;
            ri.paired = (r.has_host && r.has_client) ? 1 : 0;
            ri.active = (peer_seen_recent(addr_key(r.host), now, 3'000'000'000ull) ||
                         (r.has_client && peer_seen_recent(addr_key(r.client), now, 3'000'000'000ull)))
                            ? 1
                            : 0;
        }
        list.count = (uint8_t)n_rooms;
        sendto(sock, &list, sizeof list, 0, (const sockaddr*)&from, sizeof from);
        logf("room list for %s: %d room(s)", addr_key(from).c_str(), n_rooms);
    }
}

// ---- game traffic ------------------------------------------------------------
void forward_game(const sockaddr_in& from, const uint8_t* buf, size_t n, uint64_t now) {
    auto it = g_peers.find(addr_key(from));
    if (it == g_peers.end() || !it->second.paired) return;  // not paired: drop
    const Peer& p = it->second;
    auto rit = g_rooms.find(p.room);
    if (rit == g_rooms.end()) return;
    const Room& r = rit->second;
    const sockaddr_in* dest = (p.role == kRoleHost) ? (r.has_client ? &r.client : nullptr)
                                                     : (r.has_host ? &r.host : nullptr);
    if (!dest) return;
    schedule_forward(*dest, buf, n, now);
}

}  // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; i++) {
        auto need = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", name);
                std::exit(2);
            }
            return argv[++i];
        };
        if (!std::strcmp(argv[i], "--port")) g_port = std::atoi(need("--port"));
        else if (!std::strcmp(argv[i], "--bind")) g_bind = need("--bind");
        else if (!std::strcmp(argv[i], "--latency")) g_latency_ns = (uint64_t)std::atol(need("--latency")) * 1'000'000ull;
        else if (!std::strcmp(argv[i], "--jitter")) g_jitter_ns = (uint64_t)std::atol(need("--jitter")) * 1'000'000ull;
        else if (!std::strcmp(argv[i], "--quiet")) g_quiet = true;
        else if (!std::strcmp(argv[i], "--help") || !std::strcmp(argv[i], "-h")) {
            std::printf("usage: netplay_relay [--bind IP] [--port N] [--latency MS] [--jitter MS] [--quiet]\n"
                        "  --bind IP   the interface to listen on: 0.0.0.0 (default, all), 127.0.0.1 (this machine\n"
                        "              only), or a specific LAN / Tailscale address the peers will reach you at\n");
            return 0;
        } else {
            std::fprintf(stderr, "unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        std::perror("socket");
        return 1;
    }
    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof opt);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)g_port);
    if (inet_pton(AF_INET, g_bind.c_str(), &addr.sin_addr) != 1) {
        std::fprintf(stderr, "invalid --bind address: %s\n", g_bind.c_str());
        return 2;
    }
    if (bind(sock, (sockaddr*)&addr, sizeof addr) != 0) {
        std::perror("bind");
        return 1;
    }

    logf("netplay relay listening on %s udp/%d (latency %llu ms, jitter %llu ms)", g_bind.c_str(), g_port,
         (unsigned long long)(g_latency_ns / 1'000'000), (unsigned long long)(g_jitter_ns / 1'000'000));

    uint8_t buf[2048];
    uint64_t last_cleanup = mono_ns();
    while (!g_stop.load()) {
        uint64_t now = mono_ns();
        // Periodically drop stale peers and rooms so the maps do not grow without bound (see cleanup_stale).
        if (now - last_cleanup > 5'000'000'000ull) {
            cleanup_stale(now);
            last_cleanup = now;
        }
        int timeout_ms = 100;
        if (!g_pending.empty()) {
            int64_t delta = (int64_t)(g_pending[0].send_ns - now);  // g_pending[0] is the earliest
            timeout_ms = delta > 0 ? (int)((delta + 999'999) / 1'000'000) : 0;
        }
        pollfd pfd{sock, POLLIN, 0};
        poll(&pfd, 1, timeout_ms);
        if (pfd.revents & POLLIN) {
            sockaddr_in from{};
            socklen_t flen = sizeof from;
            ssize_t n = recvfrom(sock, buf, sizeof buf, 0, (sockaddr*)&from, &flen);
            if (n > 0) {
                now = mono_ns();
                // Keep a known peer's liveness fresh (its slot can then be reused once it goes stale).
                if (auto pit = g_peers.find(addr_key(from)); pit != g_peers.end()) pit->second.last_seen = now;
                uint32_t magic;
                std::memcpy(&magic, buf, sizeof magic);
                if (magic == kRelayMagic) {
                    handle_control(sock, from, buf, (size_t)n, now);
                } else {
                    // Anything else is game traffic (the NXNP protocol): forward it, never parse it.
                    forward_game(from, buf, (size_t)n, now);
                }
            }
        }
        flush_due(sock, mono_ns());
    }

    logf("netplay relay stopping");
    close(sock);
    return 0;
}