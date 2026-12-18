// Netplay integration test over real loopback UDP: host and client are two processes of this same binary
// (fork), so each has its own netplay state. Checks, with the real sockets and the real netplay.cpp
// (compiled NX_NETPLAY_STANDALONE: log/plat/g_frame/det are the stubs below):
//   - the handshake: the client's join is accepted, both become active;
//   - the input exchange: each peer's fed input arrives at the other, per frame;
//   - the lockstep: the host's FrameAdvance lets the client advance (bounded waits, no hang);
//   - authentication (P2P only): packets from a stranger (a different source port) are ignored — an input
//     injection, a fake disconnect and a truncated packet must not change anything.
//
// Topologies and modes, chosen by argv:
//   netplay_test                      peer-to-peer on localhost (the default)
//   netplay_test relay <bin> [lat [jit]]
//                                     through the private relay <bin> (tools/netplay_relay), with optional
//                                     one-way latency/jitter in ms — the same path the game uses with
//                                     NX_NET_RELAY. The orchestrator starts the relay, runs host+client
//                                     through it, and checks the session exactly as in P2P.
//   netplay_test desync               the two peers' state hashes diverge from a frame on: both detect the
//                                     mismatch, freeze (on_frame holds), and the abort ends the session.
//   netplay_test soak <bin> [lat [jit [frames]]]
//                                     a soak through the relay: `frames` (default 600) of pseudo-random,
//                                     peer-distinctive inputs with input delay 1 — the lockstep really waits
//                                     every frame — and every recent input of the peer must arrive exactly.
#include "netplay/netplay.h"
#include "netplay/netplay_proto.h"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

// ---- stubs for the standalone netplay.cpp ----------------------------------
namespace nx {

std::atomic<uint64_t> g_frame{0};

void log(const char* fmt, ...) {
    // The netplay module logs a lot per second; silent unless asked.
    static const bool verbose = std::getenv("NX_NETPLAY_TEST_VERBOSE") != nullptr;
    if (!verbose) return;
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
}

namespace plat {

// Same definition as netplay.cpp's NX_NETPLAY_STANDALONE block: the two translation units of this test must
// agree on it (ODR), and netplay.h only forward-declares it.
struct PadState {
    uint64_t buttons = 0;  // NpadButton bits
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;
};

uint64_t monotonic_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1'000'000'000ull + uint64_t(ts.tv_nsec);
}

void sleep_ns(int64_t ns) {
    timespec ts{ns / 1'000'000'000, ns % 1'000'000'000};
    nanosleep(&ts, nullptr);
}

}  // namespace plat

namespace det {
void start_session(uint64_t) {}
}

}  // namespace nx

namespace nx::netplay {
// A fixed state hash, so both peers agree on it (desync detection has something to compare). In the desync test
// (NX_NETPLAY_TEST_DESYNC_AT=<frame>): from that frame on the host and the client hash differently, so each
// peer sees a mismatch against the other.
uint64_t state_hash() {
    const char* at = std::getenv("NX_NETPLAY_TEST_DESYNC_AT");
    if (at && nx::g_frame.load() >= uint64_t(std::strtoull(at, nullptr, 10)))
        return std::getenv("NX_NET_HOST") ? 0xBEEF000000000001ull : 0xBEEF000000000002ull;
    return 0x5A5A5A5A5A5A5A5Aull;
}
bool has_exact_remote_input(uint64_t frame);  // netplay.cpp: an exact buffer hit (no prediction fallback)
}  // namespace nx::netplay

using namespace nx;
using namespace nx::netplay;

// ---- checks ------------------------------------------------------------------
static int g_failures = 0;

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                         \
            g_failures++;                                                                       \
        }                                                                                       \
    } while (0)

// Each peer feeds a distinctive input, so "whose input arrived" is unambiguous.
constexpr uint64_t kHostButtons = 0xAAAAAAAAAAAAAAAAull;
constexpr uint64_t kClientButtons = 0x5555555555555555ull;
constexpr uint64_t kStrangerButtons = 0xDEADBEEFDEADBEEFull;
constexpr uint32_t kFrames = 20;

// ---- what the orchestrator decided (inherited by the forked peers) ----------
static bool g_relay = false;       // run through the relay instead of P2P
static uint16_t g_p2p_port = 0;    // P2P: the game port both bind/use
static std::string g_relay_addr;   // relay: "127.0.0.1:port"
static std::string g_relay_room;   // relay: the room name
static bool g_desync_test = false; // argv "desync": the hashes diverge, both peers freeze, an abort resumes
static uint32_t g_soak_frames = 0; // argv "soak": play this many frames with pseudo-random inputs
static std::atomic<bool> g_saw_desync{false};

// ---- desync test ----------------------------------------------------------------
void setup_desync_env() {
    setenv("NX_NET_HASH_GATE", "15", 1);           // exchange hashes from frame 15 on (no need for 6000)
    setenv("NX_NETPLAY_TEST_DESYNC_AT", "17", 1);  // from frame 17 the two peers hash differently
}

// Play past the divergence: both peers freeze (on_frame blocks while desynced); the aborter thread watches for
// the freeze and aborts, ending the session for good — the game then advances alone.
void run_desync_peer() {
    std::thread aborter([] {
        for (int i = 0; i < 400 && !netplay::desynced(); i++) nx::plat::sleep_ns(25'000'000);  // up to 10 s
        if (netplay::desynced()) g_saw_desync = true;
        netplay::abort_session();
    });
    for (uint32_t f = 1; f <= 80; f++) {
        nx::g_frame = f;
        netplay::feed_local_input(f, kHostButtons, 0, 0, 0, 0);
        netplay::on_frame();  // freezes while the session is desynced, until the abort
        nx::plat::sleep_ns(20'000'000);
    }
    aborter.join();
    CHECK(g_saw_desync);         // the mismatch was detected and froze the session
    CHECK(!netplay::active());   // the abort ended it for good
    CHECK(netplay::on_frame());  // the game advances alone from here
}

// ---- soak -------------------------------------------------------------------------
// A peer-distinctive pseudo-random input stream (an LCG, so the peer's expected value at any frame can be
// recomputed here): the session must stay up, and every recent input of the peer must arrive exactly — a hole
// the prediction papered over would show up as a wrong buttons value.
constexpr uint64_t kSoakHostSeed = 0x9E3779B97F4A7C15ull;
constexpr uint64_t kSoakClientSeed = 0xD1B54A32D192ED03ull;
constexpr uint64_t kLcgMul = 6364136223846793005ull, kLcgAdd = 1442695040888963407ull;

uint64_t soak_buttons(uint64_t seed, uint32_t f) {  // the peer's input at frame f: f LCG steps from its seed
    uint64_t s = seed;
    for (uint32_t k = 0; k < f; k++) s = s * kLcgMul + kLcgAdd;
    return s;
}

void run_soak_peer(bool host) {
    uint64_t mine = host ? kSoakHostSeed : kSoakClientSeed;
    const uint64_t peer = host ? kSoakClientSeed : kSoakHostSeed;
    for (uint32_t f = 1; f <= g_soak_frames; f++) {
        nx::g_frame = f;
        mine = mine * kLcgMul + kLcgAdd;
        netplay::feed_local_input(f, mine, int32_t(mine >> 40), int32_t(mine >> 20), 0, 0);
        netplay::on_frame();
        if (f % 300 == 0) {
            CHECK(netplay::active());
            CHECK(!netplay::desynced());
            nx::plat::sleep_ns(2'000'000);
        }
    }
    nx::plat::sleep_ns(300'000'000);  // let the peer's last inputs arrive
    for (uint32_t f = g_soak_frames > 50 ? g_soak_frames - 50 : 1; f + 10 <= g_soak_frames; f++) {
        nx::plat::PadState p{};
        CHECK(netplay::has_exact_remote_input(f));
        CHECK(netplay::get_remote_input(f, p) && p.buttons == soak_buttons(peer, f));
    }
    CHECK(netplay::active());
    CHECK(!netplay::desynced());
}

void run_host() {
    if (g_desync_test) setup_desync_env();
    setenv("NX_NET_HOST", "1", 1);
    unsetenv("NX_NET_JOIN");
    if (g_relay) {
        setenv("NX_NET_RELAY", g_relay_addr.c_str(), 1);
        setenv("NX_NET_ROOM", g_relay_room.c_str(), 1);
    } else {
        char portbuf[8];
        std::snprintf(portbuf, sizeof portbuf, "%u", g_p2p_port);
        setenv("NX_NET_PORT", portbuf, 1);
    }

    netplay::start();

    // The handshake must complete (P2P: the client's join; relay: the relay pairs us). Bounded.
    bool active = false;
    for (int i = 0; i < 300 && !active; i++) {
        nx::plat::sleep_ns(50'000'000);
        active = netplay::active();
    }
    CHECK(active);
    CHECK(netplay::is_host());
    if (!active) {
        std::printf("host: never became active\n");
        std::fflush(stdout);
        _exit(1);
    }

    if (g_desync_test) {
        run_desync_peer();
        std::printf("host: %s (%d failure(s))\n", g_failures ? "FAILED" : "ok", g_failures);
        std::fflush(stdout);
        _exit(g_failures ? 1 : 0);
    }
    if (g_soak_frames) {
        run_soak_peer(true);
        std::printf("host: %s (%d failure(s))\n", g_failures ? "FAILED" : "ok", g_failures);
        std::fflush(stdout);
        _exit(g_failures ? 1 : 0);
    }

    // Play a few frames: advance, feed our input, run the lockstep (sends a FrameAdvance per frame).
    for (uint32_t f = 1; f <= kFrames; f++) {
        nx::g_frame = f;
        netplay::feed_local_input(f, kHostButtons, 100, -200, 300, -400);
        netplay::on_frame();
    }

    // The client's input reached us.
    nx::plat::PadState pad{};
    bool got = false;
    for (int i = 0; i < 50 && !got; i++) {
        got = netplay::get_remote_input(nx::g_frame.load(), pad) && pad.buttons == kClientButtons;
        if (!got) nx::plat::sleep_ns(20'000'000);
    }
    CHECK(got);
    if (!got) std::printf("host: client input never arrived\n");

    if (!g_relay) {
        // P2P only: a stranger — a different source port, so not the authenticated peer — must not be able to
        // inject an input, fake a disconnect, or crash us with a truncated packet. (Through the relay every
        // packet arrives from the relay, so there is no "stranger" to test here.)
        int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        CHECK(s >= 0);
        sockaddr_in host_addr{};
        host_addr.sin_family = AF_INET;
        host_addr.sin_port = htons(g_p2p_port);
        inet_pton(AF_INET, "127.0.0.1", &host_addr.sin_addr);

        InputMsg im{};
        im.hdr.magic = kMagic;
        im.hdr.type = kMsgInput;
        im.hdr.seq = 999;
        im.hdr.frame = (uint32_t)nx::g_frame.load();
        im.buttons = kStrangerButtons;
        sendto(s, &im, sizeof im, 0, (sockaddr*)&host_addr, sizeof host_addr);

        MsgHdr dh{kMagic, kMsgDisconnect, {0}, 998, 0};
        sendto(s, &dh, sizeof dh, 0, (sockaddr*)&host_addr, sizeof host_addr);
        sendto(s, &dh, 5, 0, (sockaddr*)&host_addr, sizeof host_addr);  // truncated: no full header

        nx::plat::sleep_ns(300'000'000);  // let the net thread have (not) processed them
        close(s);

        CHECK(netplay::active());  // the fake disconnect did not end the session
        CHECK(netplay::get_remote_input(nx::g_frame.load(), pad) && pad.buttons == kClientButtons);
    }

    std::printf("host: %s (%d failure(s))\n", g_failures ? "FAILED" : "ok", g_failures);
    std::fflush(stdout);  // _exit does not flush: the orchestrator reads this through a pipe
    _exit(g_failures ? 1 : 0);
}

void run_client() {
    if (g_desync_test) setup_desync_env();
    unsetenv("NX_NET_HOST");
    if (g_relay) {
        setenv("NX_NET_JOIN", "1", 1);  // the role; the address comes from NX_NET_RELAY
        setenv("NX_NET_RELAY", g_relay_addr.c_str(), 1);
        setenv("NX_NET_ROOM", g_relay_room.c_str(), 1);
    } else {
        setenv("NX_NET_JOIN", "127.0.0.1", 1);
        char portbuf[8];
        std::snprintf(portbuf, sizeof portbuf, "%u", g_p2p_port);
        setenv("NX_NET_PORT", portbuf, 1);
    }

    netplay::start();  // blocks until accepted/paired, or a timeout
    CHECK(netplay::active());
    CHECK(netplay::is_client());
    if (!netplay::active()) {
        std::printf("client: never became active (no host?)\n");
        std::fflush(stdout);
        _exit(1);
    }

    if (g_desync_test) {
        run_desync_peer();
        std::printf("client: %s (%d failure(s))\n", g_failures ? "FAILED" : "ok", g_failures);
        std::fflush(stdout);
        _exit(g_failures ? 1 : 0);
    }
    if (g_soak_frames) {
        run_soak_peer(false);
        std::printf("client: %s (%d failure(s))\n", g_failures ? "FAILED" : "ok", g_failures);
        std::fflush(stdout);
        _exit(g_failures ? 1 : 0);
    }

    // Play the same frames: advance, feed our input, wait for the host's FrameAdvance (bounded per frame).
    for (uint32_t f = 1; f <= kFrames; f++) {
        nx::g_frame = f;
        netplay::feed_local_input(f, kClientButtons, -100, 200, -300, 400);
        netplay::on_frame();
    }

    // The host's input reached us.
    nx::plat::PadState pad{};
    bool got = false;
    for (int i = 0; i < 50 && !got; i++) {
        got = netplay::get_remote_input(nx::g_frame.load(), pad) && pad.buttons == kHostButtons;
        if (!got) nx::plat::sleep_ns(20'000'000);
    }
    CHECK(got);
    if (!got) std::printf("client: host input never arrived\n");

    std::printf("client: %s (%d failure(s))\n", g_failures ? "FAILED" : "ok", g_failures);
    std::fflush(stdout);  // _exit does not flush: the orchestrator reads this through a pipe
    _exit(g_failures ? 1 : 0);
}

// A free UDP port: bind to 0, read what the OS assigned, close it. (A race is possible in principle; for a
// test run on a dev machine it is fine, and a collision fails the test loudly rather than hanging it.)
uint16_t free_port() {
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) return 27015;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    bind(s, (sockaddr*)&addr, sizeof addr);
    socklen_t len = sizeof addr;
    getsockname(s, (sockaddr*)&addr, &len);
    uint16_t port = ntohs(addr.sin_port);
    close(s);
    return port ? port : 27015;
}

// Fork+exec the relay binary; returns its pid (the orchestrator kills it at the end).
pid_t start_relay(const std::string& bin, uint16_t port, int latency_ms, int jitter_ms) {
    pid_t pid = fork();
    if (pid == 0) {
        // Child: become the relay. Silence it unless NETPLAY_TEST_RELAY_VERBOSE (debugging).
        if (!getenv("NETPLAY_TEST_RELAY_VERBOSE")) {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
        }
        std::string portarg = std::to_string(port);
        std::string latarg = std::to_string(latency_ms);
        std::string jitarg = std::to_string(jitter_ms);
        // No --quiet: in normal runs the relay's stderr goes to /dev/null; with NETPLAY_TEST_RELAY_VERBOSE it
        // reaches the terminal for debugging.
        execl(bin.c_str(), "netplay_relay", "--port", portarg.c_str(), "--latency", latarg.c_str(), "--jitter",
              jitarg.c_str(), (char*)nullptr);
        _exit(127);  // exec failed
    }
    return pid;
}

int main(int argc, char** argv) {
    // Line-buffered: the children are forked with whatever stdout holds, and an inherited unflushed line would
    // print twice (once here, once in the child).
    setvbuf(stdout, nullptr, _IOLBF, 0);

    int latency_ms = 0, jitter_ms = 0;
    std::string relay_bin;
    if (argc >= 2 && std::strcmp(argv[1], "relay") == 0) {
        g_relay = true;
        if (argc < 3) {
            std::printf("usage: netplay_test relay <relay_bin> [latency_ms] [jitter_ms]\n");
            return 2;
        }
        relay_bin = argv[2];
        if (argc >= 4) latency_ms = std::atoi(argv[3]);
        if (argc >= 5) jitter_ms = std::atoi(argv[4]);
    } else if (argc >= 2 && std::strcmp(argv[1], "desync") == 0) {
        g_desync_test = true;  // P2P: the divergence is in the hashes, not the path
    } else if (argc >= 2 && std::strcmp(argv[1], "soak") == 0) {
        // netplay_test soak <relay_bin> [latency_ms] [jitter_ms] [frames]
        if (argc < 3) {
            std::printf("usage: netplay_test soak <relay_bin> [latency_ms] [jitter_ms] [frames]\n");
            return 2;
        }
        g_relay = true;
        g_soak_frames = argc >= 6 ? std::atoi(argv[5]) : 600;
        if (g_soak_frames < 60) g_soak_frames = 60;
        relay_bin = argv[2];
        if (argc >= 4) latency_ms = std::atoi(argv[3]);
        if (argc >= 5) jitter_ms = std::atoi(argv[4]);
        // Input delay 1 + the relay's latency: the lockstep really waits every frame (the stress this soak is
        // for; a game-level soak with the real deterministic mode — two game instances through the relay with
        // scripted inputs and matching state hashes — is future work).
        setenv("NX_NET_DELAY", "1", 1);
    }

    pid_t relay_pid = -1;
    if (g_relay) {
        const uint16_t relay_port = free_port();
        g_relay_addr = "127.0.0.1:" + std::to_string(relay_port);
        g_relay_room = "netplay_test";
        relay_pid = start_relay(relay_bin, relay_port, latency_ms, jitter_ms);
        std::printf("netplay: relay on %s (latency %d ms, jitter %d ms), room '%s'\n", g_relay_addr.c_str(),
                    latency_ms, jitter_ms, g_relay_room.c_str());
        nx::plat::sleep_ns(300'000'000);  // let the relay bind before the peers register
    } else {
        g_p2p_port = free_port();
        std::printf("netplay: host+client peer-to-peer on 127.0.0.1:%u\n", g_p2p_port);
    }

    pid_t host_pid = fork();
    if (host_pid == 0) run_host();  // _exits inside
    CHECK(host_pid > 0);

    nx::plat::sleep_ns(200'000'000);  // the host is up before the client knocks

    pid_t client_pid = fork();
    if (client_pid == 0) run_client();  // _exits inside
    CHECK(client_pid > 0);

    int host_status = 0, client_status = 0;
    waitpid(host_pid, &host_status, 0);
    waitpid(client_pid, &client_status, 0);

    if (relay_pid > 0) {
        kill(relay_pid, SIGTERM);
        int st;
        waitpid(relay_pid, &st, 0);
    }

    const bool host_ok = WIFEXITED(host_status) && WEXITSTATUS(host_status) == 0;
    const bool client_ok = WIFEXITED(client_status) && WEXITSTATUS(client_status) == 0;
    if (host_ok && client_ok) {
        std::printf("netplay: all checks passed\n");
        return 0;
    }
    std::printf("netplay: FAILED (host %s, client %s)\n", host_ok ? "ok" : "fail", client_ok ? "ok" : "fail");
    return 1;
}