// Network HLE: the Switch's nn::socket / nn::nifm / nn::nsd implemented over real host sockets, so the game's OWN
// online menu can make genuine network calls instead of being told "no network" at every step.
//
// WHY THIS FILE IS DIFFERENT FROM A NORMAL HLE MODULE
// ---------------------------------------------------
// The Switch SDK headers are not in this repository (they are under NDA), so the exact memory layout of the SDK's
// structs (nn::socket::SockAddr, nn::socket::AddrInfo, ...) is NOT known for certain. The layouts below are a
// best-effort reading of the SDK. To turn those guesses into facts, every struct the game hands us is DUMPED to the
// log as raw hex (log_hex), together with the length argument, so the real layout can be read off the log and the
// interpretations corrected. Nothing is dereferenced without first checking the pointer is mapped (vm_query), so a
// wrong guess shows up in the log instead of crashing the game.
//
// The goal of this first cut is to let the game's online menu get as far as it can and to RECORD everything it does:
// which services it calls, with what arguments, to which address. From that log the next iteration is decided.
#include <nx/cpu.h>
#include <nx/runtime.h>

#include "kernel.h"  // KEvent/EventState/handle_add: the pre-signaled event for the account flow below
#include "netplay/netplay.h"  // netplay::active(): the own-online hint knows whether a session runs

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <thread>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace nx {

namespace {

// ---- logging ---------------------------------------------------------------------------------------------
// Inside an HLE function this is the mangled-ish name it was registered for; handy to tell calls apart.
const char* who() {
    const char* n = hle_current_name();
    return n ? n : "?";
}

// Dump the first `n` (<=64) bytes at a guest pointer as hex, so the real SDK struct layout can be read off the log.
// Validates the pointer first: an unmapped pointer is reported, never dereferenced.
void log_hex(const char* tag, uint64_t ptr, uint64_t n) {
    if (!ptr) {
        log("net %s [%s]: null pointer", who(), tag);
        return;
    }
    VmInfo v = vm_query(ptr);
    if (v.state == kMemFree) {
        log("net %s [%s]: ptr %llx is NOT mapped (state %#x) — refusing to read it", who(), tag,
            (unsigned long long)ptr, v.state);
        return;
    }
    if (n > 64) n = 64;
    char hex[64 * 3 + 1];
    int o = 0;
    for (uint64_t i = 0; i < n; i++) o += std::snprintf(hex + o, sizeof hex - o, "%02x ", ld<uint8_t>(ptr + i));
    log("net %s [%s]: %llu bytes @%llx: %s", who(), tag, (unsigned long long)n, (unsigned long long)ptr, hex);
}

// A human-readable sockaddr_in for logs.
std::string addr_str(const sockaddr_in& a) {
    char buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &a.sin_addr, buf, sizeof buf);
    return std::string(buf) + ":" + std::to_string(ntohs(a.sin_port));
}

// ---- the guest<->host socket table ------------------------------------------------------------------------
// The game gets a descriptor from nn::socket::Socket and passes it back to every other call. We hand out our own
// small descriptors and map them to real host sockets, so host fd numbers never leak into the guest.
std::mutex g_mtx;
std::map<int, int> g_fd_map;  // guest descriptor -> host fd
int g_next_fd = 64;           // start high: guest descriptors below this are not ours

int host_fd(int guest_fd) {
    std::lock_guard lk(g_mtx);
    auto it = g_fd_map.find(guest_fd);
    return it == g_fd_map.end() ? -1 : it->second;
}

// Per-thread last error, the way errno works (nn::socket::GetLastError reads it).
thread_local int t_last_error = 0;
void set_last_error(int e) { t_last_error = e ? e : 1; }  // never 0 (0 would mean "no error")

// Set a 32-bit return the way the SDK does (sign-extended into x0, as the stubs did).
void ret_i32(CPU& c, int32_t v) { c.x[0] = uint64_t(int64_t(v)); }
void ret_u32(CPU& c, uint32_t v) { c.x[0] = uint64_t(v); }
void ret_bool(CPU& c, bool v) { c.x[0] = v ? 1 : 0; }

// ---- nn::socket::SockAddr (BEST GUESS — verify against the log_hex dumps) ---------------------------------
// Reading of the SDK's SockAddr. Current guess: u32 family @0, u16 port @4 (network byte order), u32 IPv4 @8.
// Every SockAddr the game passes is hex-dumped by the callers, so if the real layout differs the dump shows it and
// this function is a two-line fix.
bool guest_to_sockaddr(uint64_t g, sockaddr_in& out) {
    if (!g) return false;
    VmInfo v = vm_query(g);
    if (v.state == kMemFree) return false;
    const uint32_t family = ld<uint32_t>(g);       // @0
    const uint16_t port_net = ld<uint16_t>(g + 4);  // @4
    const uint32_t ipv4 = ld<uint32_t>(g + 8);      // @8
    std::memset(&out, 0, sizeof out);
    out.sin_family = AF_INET;  // the online menu is IPv4 in practice; IPv6 handled once the layout is confirmed
    out.sin_port = port_net;
    std::memcpy(&out.sin_addr, &ipv4, 4);
    log("net %s: SockAddr guess family=%u port=%u addr=%s", who(), family, (unsigned)ntohs(port_net), addr_str(out).c_str());
    return true;
}

// Write a host sockaddr_in back into a guest SockAddr (Accept, GetSockName, ...). Mirror of the guess above.
void host_to_guest_sockaddr(const sockaddr_in& in, uint64_t g) {
    if (!g) return;
    VmInfo v = vm_query(g);
    if (v.state == kMemFree) return;
    st<uint32_t>(g, 2);                 // family = AF_INET (guess)
    st<uint16_t>(g + 4, in.sin_port);   // port, network byte order
    uint32_t ipv4;
    std::memcpy(&ipv4, &in.sin_addr, 4);
    st<uint32_t>(g + 8, ipv4);
}

// Map the guest Family/Type/Protocol enums to host values. The enum numbers are a guess (BSD-ish: AF_INET=2,
// SOCK_STREAM=1, SOCK_DGRAM=2, IPPROTO_TCP=6, IPPROTO_UDP=17); the raw values are logged so they can be corrected.
int host_family(int family) {
    switch (family) {
        case 2: return AF_INET;   // AF_INET (guess)
        case 10: return AF_INET6;  // AF_INET6 (guess) — not really supported yet
        case 0: return AF_INET;   // AF_UNSPEC: default to IPv4
        default: return AF_INET;
    }
}
int host_type(int type) {
    switch (type) {
        case 1: return SOCK_STREAM;  // SOCK_STREAM (guess)
        case 2: return SOCK_DGRAM;   // SOCK_DGRAM (guess)
        default: return type;
    }
}

}  // namespace

// ---- nn::nifm: the game asks "is there a network?" — from now on, yes -----------------------------------------------------------------
// A submitted network request is "on hold" (being processed) for a short window, as on real hardware: the game
// submits it, polls IsNetworkRequestOnHold until it clears, then proceeds. Returning "not on hold" the instant the
// request is submitted made the game conclude the network never came up (it went straight to the error applet).
std::atomic<int64_t> g_net_req_until_ns{0};
int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void nifm_ok(CPU& c) {
    log("net %s: -> ok", who());  // Initialize / Cancel / socket::Initialize
    ret_u32(c, 0);
}
void nifm_submit_request(CPU& c) {
    // SubmitNetworkRequest / SubmitNetworkRequestAndWait: the request is now being processed.
    g_net_req_until_ns.store(now_ns() + 250'000'000);  // "on hold" for a quarter of a second
    // caller = guest link register: which game function is driving the online flow (to disassemble it later).
    log("net %s: SubmitNetworkRequest -> ok (request on hold), caller %s", who(), describe(c.x[30]).c_str());
    ret_u32(c, 0);
}
void nifm_is_network_available(CPU& c) {
    log("net %s: IsNetworkAvailable -> TRUE, caller %s", who(), describe(c.x[30]).c_str());  // THE gate: the online menu checks this first
    ret_bool(c, true);
}
void nifm_request_on_hold(CPU& c) {
    const bool on_hold = now_ns() < g_net_req_until_ns.load();
    static int n = 0;
    if (n < 40 || (n++ & 0x3F) == 0)
        log("net %s: IsNetworkRequestOnHold -> %s (call %d)", who(), on_hold ? "true" : "false", n);
    ret_bool(c, on_hold);
}
void nifm_error_result(CPU& c) {
    log("net %s: HandleNetworkRequestErrorResult -> ok", who());
    ret_u32(c, 0);
}
void nifm_proxy_setting(CPU& c) {
    log("net %s: GetCurrentProxySetting -> no proxy", who());
    ret_u32(c, 0);
}
// The game asks the system for its own IP before going online. The real SDK calls the nifm sysmodule over IPC and
// there is no nifm service here, so the call fails and the game ends up in the error path (ShowError -> applet ->
// crash). Answer with the host's primary IPv4 — the address the host itself would use to reach the network — so the
// online flow can proceed. in_addr is 4 bytes in network byte order, same as sockaddr_in::sin_addr.
void nifm_primary_ip(CPU& c) {
    const uint64_t out = c.x[0];
    uint32_t ip = 0;
    // A UDP "connect" to a public address picks the outgoing interface without sending a packet.
    int s = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (s >= 0) {
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(7);
        ::inet_pton(AF_INET, "192.0.2.1", &dst.sin_addr);  // TEST-NET-1: nothing real routes there
        sockaddr_in local{};
        socklen_t len = sizeof local;
        if (::connect(s, (const sockaddr*)&dst, sizeof dst) == 0 && ::getsockname(s, (sockaddr*)&local, &len) == 0)
            ip = local.sin_addr.s_addr;
        ::close(s);
    }
    if (!ip) ip = htonl(INADDR_LOOPBACK);  // offline host: loopback, the launcher tests over it anyway
    if (out) {
        VmInfo v = vm_query(out);
        if (v.state != kMemFree) st<uint32_t>(out, ip);
        else log("net %s: GetCurrentPrimaryIpAddress out pointer %llx unmapped", who(), (unsigned long long)out);
    }
    char buf[INET_ADDRSTRLEN];
    ::inet_ntop(AF_INET, &ip, buf, sizeof buf);
    log("net %s: GetCurrentPrimaryIpAddress -> %s, caller %s", who(), buf, describe(c.x[30]).c_str());
    ret_u32(c, 0);
}

// ---- nn::socket -----------------------------------------------------------------------------------------------
void socket_socket(CPU& c) {
    const int family = int32_t(c.x[0]), type = int32_t(c.x[1]), proto = int32_t(c.x[2]);
    log("net %s(family=%d type=%d proto=%d)", who(), family, type, proto);
    int h = ::socket(host_family(family), host_type(type), proto);
    if (h < 0) {
        set_last_error(errno);
        log("net %s: socket() failed: %s", who(), std::strerror(errno));
        ret_i32(c, -1);
        return;
    }
    int gfd;
    {
        std::lock_guard lk(g_mtx);
        gfd = g_next_fd++;
        g_fd_map[gfd] = h;
    }
    log("net %s: guest fd %d -> host fd %d", who(), gfd, h);
    ret_i32(c, gfd);
}

// The game's own online (its network menu) reaches for official servers that no longer exist: the attempt
// fails or hangs, and the player cannot tell why. Our netplay is the launcher's relay lobby, which needs no
// official servers. One loud hint, the first time the game connects somewhere without a netplay session.
void hint_own_online() {
    static std::atomic<bool> shown{false};
    if (!netplay::active() && !shown.exchange(true))
        log("net: the game is trying its OWN online menu: the official servers are gone and this will fail or "
            "hang. For netplay use the launcher's lobby (mode 4 / NX_NET_LOBBY) — it needs no official servers.");
}

void socket_connect(CPU& c) {
    hint_own_online();
    const int gfd = int32_t(c.x[0]);
    const uint64_t addr = c.x[1];
    const uint64_t len = c.x[2];
    log_hex("Connect SockAddr", addr, len);
    int h = host_fd(gfd);
    if (h < 0) {
        set_last_error(ENOTSOCK);
        ret_i32(c, -1);
        return;
    }
    sockaddr_in sin{};
    if (!guest_to_sockaddr(addr, sin)) {
        set_last_error(EAFNOSUPPORT);
        ret_i32(c, -1);
        return;
    }
    log("net %s: fd %d (host %d) -> connect %s", who(), gfd, h, addr_str(sin).c_str());
    int r = ::connect(h, (const sockaddr*)&sin, sizeof sin);
    if (r < 0) {
        set_last_error(errno);
        log("net %s: connect to %s failed: %s", who(), addr_str(sin).c_str(), std::strerror(errno));
    } else {
        log("net %s: connect to %s OK", who(), addr_str(sin).c_str());
    }
    ret_i32(c, r);
}

void socket_bind(CPU& c) {
    const int gfd = int32_t(c.x[0]);
    log_hex("Bind SockAddr", c.x[1], c.x[2]);
    int h = host_fd(gfd);
    if (h < 0) {
        set_last_error(ENOTSOCK);
        ret_i32(c, -1);
        return;
    }
    sockaddr_in sin{};
    if (!guest_to_sockaddr(c.x[1], sin)) {
        set_last_error(EAFNOSUPPORT);
        ret_i32(c, -1);
        return;
    }
    int r = ::bind(h, (const sockaddr*)&sin, sizeof sin);
    if (r < 0) set_last_error(errno);
    ret_i32(c, r);
}

void socket_listen(CPU& c) {
    int h = host_fd(int32_t(c.x[0]));
    int r = (h < 0) ? -1 : ::listen(h, int32_t(c.x[1]));
    if (r < 0) set_last_error(ENOTSOCK);
    ret_i32(c, r);
}

void socket_accept(CPU& c) {
    int h = host_fd(int32_t(c.x[0]));
    sockaddr_in sin{};
    socklen_t slen = sizeof sin;
    int nh = (h < 0) ? -1 : ::accept(h, (sockaddr*)&sin, &slen);
    if (nh < 0) {
        set_last_error(errno);
        ret_i32(c, -1);
        return;
    }
    int gfd;
    {
        std::lock_guard lk(g_mtx);
        gfd = g_next_fd++;
        g_fd_map[gfd] = nh;
    }
    host_to_guest_sockaddr(sin, c.x[2]);
    if (c.x[3]) st<uint32_t>(c.x[3], uint32_t(slen));
    log("net %s: accepted %s -> guest fd %d", who(), addr_str(sin).c_str(), gfd);
    ret_i32(c, gfd);
}

// A guest buffer is usable only if its first byte is mapped; an unmapped one is reported, not touched.
bool guest_buf_ok(uint64_t p) {
    if (!p) return false;
    return vm_query(p).state != kMemFree;
}

void socket_send(CPU& c) {
    int h = host_fd(int32_t(c.x[0]));
    if (!guest_buf_ok(c.x[1])) {
        set_last_error(EFAULT);
        log("net %s: send buffer %llx unmapped", who(), (unsigned long long)c.x[1]);
        ret_i32(c, -1);
        return;
    }
    const void* buf = reinterpret_cast<const void*>(c.x[1]);
    size_t len = c.x[2];
    int r = (h < 0) ? -1 : (int)::send(h, buf, len, int32_t(c.x[3]));
    if (r < 0) set_last_error(errno);
    else log("net %s: fd sent %d bytes", who(), r);
    ret_i32(c, r);
}

void socket_recv(CPU& c) {
    int h = host_fd(int32_t(c.x[0]));
    if (!guest_buf_ok(c.x[1])) {
        set_last_error(EFAULT);
        log("net %s: recv buffer %llx unmapped", who(), (unsigned long long)c.x[1]);
        ret_i32(c, -1);
        return;
    }
    void* buf = reinterpret_cast<void*>(c.x[1]);
    size_t len = c.x[2];
    int r = (h < 0) ? -1 : (int)::recv(h, buf, len, int32_t(c.x[3]));
    if (r < 0) set_last_error(errno);
    ret_i32(c, r);
}

void socket_close(CPU& c) {
    const int gfd = int32_t(c.x[0]);
    int h;
    {
        std::lock_guard lk(g_mtx);
        auto it = g_fd_map.find(gfd);
        h = it == g_fd_map.end() ? -1 : it->second;
        if (it != g_fd_map.end()) g_fd_map.erase(it);
    }
    int r = (h < 0) ? -1 : ::close(h);
    if (r < 0) set_last_error(errno);
    ret_i32(c, r);
}

void socket_fcntl(CPU& c) {
    // Only the non-blocking toggle matters in practice; everything else is accepted and reported as OK.
    int h = host_fd(int32_t(c.x[0]));
    const int cmd = int32_t(c.x[1]);
    log("net %s: fcntl fd=%d cmd=%d arg=%lld", who(), int32_t(c.x[0]), cmd, (long long)c.x[2]);
    if (h < 0) {
        set_last_error(ENOTSOCK);
        ret_i32(c, -1);
        return;
    }
    // F_SETFL=4 with O_NONBLOCK=0x800 (Linux) — the guest's enum numbers are guessed; the arg is logged.
    const int arg = int32_t(c.x[2]);
    int flags = fcntl(h, F_GETFL, 0);
    int r = -1;
    if (cmd == 4) r = fcntl(h, F_SETFL, (arg & 0x800) ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
    else r = 0;  // anything else: pretend it worked
    if (r < 0) set_last_error(errno);
    ret_i32(c, r);
}

void socket_select(CPU& c) {
    // Not implemented yet: report "no fds ready" (0) so the game does not spin, and log the call.
    log("net %s: select (not implemented, returning 0)", who());
    ret_i32(c, 0);
}

void socket_shutdown(CPU& c) {
    int h = host_fd(int32_t(c.x[0]));
    int r = (h < 0) ? -1 : ::shutdown(h, int32_t(c.x[1]));
    if (r < 0) set_last_error(errno);
    ret_i32(c, r);
}

void socket_getsockopt(CPU& c) {
    log("net %s: getsockopt (not implemented, returning 0)", who());
    ret_i32(c, 0);
}

void socket_setsockopt(CPU& c) { ret_i32(c, 0); }

void socket_getlasterror(CPU& c) { ret_i32(c, t_last_error); }

void socket_inet_htonl(CPU& c) { ret_u32(c, htonl(uint32_t(c.x[0]))); }
void socket_inet_htons(CPU& c) { ret_u32(c, htons(uint16_t(c.x[0]))); }

// GetAddrInfo(node, service, hints, **res): resolve via the host. The AddrInfo list layout is unknown, so this only
// logs what is asked for and returns "not found" until the layout is confirmed from a dump.
void socket_getaddrinfo(CPU& c) {
    const char* node = reinterpret_cast<const char*>(c.x[0]);
    const char* service = reinterpret_cast<const char*>(c.x[1]);
    log("net %s: node=%s service=%s", who(), node ? node : "(null)", service ? service : "(null)");
    // TODO: fill the AddrInfo list once its layout is known. For now: host not found.
    ret_i32(c, 4);  // EAI_FAIL-ish
}

void socket_freeaddrinfo(CPU& c) { ret_u32(c, 0); }

// ---- nn::nsd (name resolution) ----------------------------------------------------------------------------
void nsd_resolve(CPU& c) {
    log("net %s: (Fqdn at %llx) — not implemented yet", who(), (unsigned long long)c.x[0]);
    ret_u32(c, (1u << 9) | 110u);  // generic fail, as before
}

// ---- nn::ssl / nn::err ------------------------------------------------------------------------------------
void ssl_create(CPU& c) {
    log("net %s: ssl context create (version %lld) — NOT implemented", who(), (long long)c.x[0]);
    ret_u32(c, (1u << 9) | 110u);
}
void err_show_error(CPU& c) {
    log("net %s: err::ShowError result=%#x, caller %s", who(), uint32_t(c.x[0]), describe(c.x[30]).c_str());
}

// ErrorResultVariant::operator=(Result const&): the game's netcode stores the error it is about to show through this.
// The online mode keeps failing in a loop (SubmitNetworkRequest -> IsNetworkAvailable TRUE -> ShowError {1, 0x767c, 0,
// 1} -> retry) with NO network call in between, so the failing Result is produced inside the game's own session
// object. Logging the assigned value here is the only way to see WHICH error that is (the variant's u32@4 held 0x767c
// after the real SDK's operator= ran, but that is the SDK's encoding, not necessarily the argument). Log-only: the
// variant is read solely by ShowError, which is swallowed, so not writing it changes nothing.
void err_variant_assign(CPU& c) {
    const uint64_t variant = c.x[0];
    const uint64_t result_ptr = c.x[1];
    uint32_t result = 0;
    if (result_ptr) {
        VmInfo v = vm_query(result_ptr);
        if (v.state != kMemFree) result = ld<uint32_t>(result_ptr);
    }
    log("net %s: ErrorResultVariant::operator= result=%#x (variant %llx), caller %s", who(), result,
        (unsigned long long)variant, describe(c.x[30]).c_str());
    c.x[0] = variant;  // returns ErrorResultVariant&
}

// The game imports ShowError(ErrorResultVariant const&) — NOT ShowError(Result) — so the registration for the Result
// overload above never matched an import and the REAL SDK ran: it launches the error applet over IPC (am:
// CreateLibraryApplet 0xe) and the process died inside hipc::SendSyncRequest. HLE the imported overload: hexdump the
// variant (its layout is not known yet — read it off the log), and return without launching anything, so the game
// survives the error path instead of crashing. The variant's constructor/operator= are NOT imported-from-SDK problems
// (pure struct code in the SDK, no IPC), so only ShowError is intercepted.
void err_show_error_variant(CPU& c) {
    log_hex("ErrorResultVariant", c.x[0], 16);
    log("net %s: err::ShowError(variant) swallowed — no error applet launched", who());
    ret_u32(c, 0);
}

// ---- nn::account: the network-service token-cache flow (the game's online-mode setup) ------------------------
// Entering the game's online mode runs an account setup. EnsureNetworkServiceAccountAvailable and
// GetNetworkServiceAccountId work through the acc:u0 emulation, but the next step —
// EnsureNetworkServiceAccountIdTokenCacheAsync — issues IManagerForApplication cmd 2, which this account
// service does not implement: the stub answered "success" with an empty output, the sdk's async state stayed
// null, and AsyncContext::GetSystemEvent dereferenced it (SIGSEGV at address 0). A real token cache belongs
// to a real Nintendo Account and there is none here, so HLE the async step from the game's imports: it
// completes "successfully" with an empty cache and a pre-signaled event, and the online setup can proceed to
// its connection stage.
void account_ensure_token_cache_async(CPU& c) {
    log("net %s: EnsureNetworkServiceAccountIdTokenCacheAsync -> 0 (no Nintendo Account here, empty cache), caller %s",
        who(), describe(c.x[30]).c_str());
    ret_u32(c, 0);
}

// GetSystemEvent fills the game's buffer and the game hands it to os::WaitSystemEvent right after, which
// dispatches on a type tag at +0x28. Tag 1 (InterProcessEventType) is the simple one: a mode byte at +0x10
// and the kernel handle at +0x14. Hand out a pre-signaled KEvent there, so the wait returns immediately —
// instead of dereferencing the null state the real flow would have built (the crash) or hanging on a handle
// that does not exist.
void account_get_system_event(CPU& c) {
    const uint64_t out = c.x[1];
    uint32_t h = 0;
    if (out) {
        VmInfo v = vm_query(out);
        if (v.state != kMemFree) {
            auto ev_state = std::make_shared<EventState>();
            ev_state->signaled = true;
            auto e = std::make_shared<KEvent>();
            e->state = ev_state;
            h = handle_add(e);
            st<uint8_t>(out + 0x10, 0);   // wait mode/hint
            st<uint32_t>(out + 0x14, h);  // kernel event handle
            st<uint8_t>(out + 0x28, 1);   // SystemEventType tag: InterProcessEventType
        } else {
            log("net %s: GetSystemEvent out pointer %llx unmapped", who(), (unsigned long long)out);
        }
    }
    log("net %s: AsyncContext::GetSystemEvent -> 0 (pre-signaled event %u), caller %s", who(), h,
        describe(c.x[30]).c_str());
    ret_u32(c, 0);
}

void account_get_result(CPU& c) {
    log("net %s: AsyncContext::GetResult -> 0, caller %s", who(), describe(c.x[30]).c_str());
    ret_u32(c, 0);
}

void account_load_token_cache(CPU& c) {
    if (c.x[0]) st<uint64_t>(c.x[0], 0);  // *size_out = 0: no cached token data
    log("net %s: LoadNetworkServiceAccountIdTokenCache -> 0 (empty cache), caller %s", who(),
        describe(c.x[30]).c_str());
    ret_u32(c, 0);
}

// os::WaitSystemEvent / DestroySystemEvent: el flujo de cuenta crea un evento (GetSystemEvent -> pre-signaled),
// espera en él (tag 1 = InterProcessEventType -> InterProcessEventImplByHorizon::Wait) y luego lo destruye. Un
// KEvent pre-señalizado no sirve ahí: ese camino espera en su propia condición interna y nunca se despierta. Como
// no hay un evento real que signalizar, HLEamos ambas: WaitSystemEvent retorna OK tras un pequeño sleep (evita
// que el sdk haga busy-polling infinito cuando no hay notificaciones; PopNotificationMessageEv), y DestroySystemEvent es un no-op.
void os_wait_system_event(CPU& c) {
    uint64_t lr = c.x[30];
    // PopNotificationMessageEv está en sdk+3399b8. El SDK lo llama en loop esperando que
    // WaitSystemEvent bloquee. Detectamos por LR (evita describe() corrupto) y para ese
    // caller dormimos y retornamos success; el SDK procesa el "evento" y sale del loop.
    // Otros callers (flujo de cuenta) reciben timeout para no colgarse.
    bool is_pop_notification = (lr >= 0x4010000000ull + 0x3399b8 && lr < 0x4010000000ull + 0x340000);
    if (is_pop_notification) {
        log("net %s: os::WaitSystemEvent (PopNotification) -> 0 after 50ms, lr=%llx", who(), (unsigned long long)lr);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        ret_u32(c, 0);
    } else {
        // El hilo de audio (main+35a14) y otros llaman esto en bucle y reciben timeout casi siempre. Loguearlo cada
        // vez satura nx.log (miles de escrituras/s: E/envio y tapa el log real), asi que registramos 1 de cada 1024
        // con el acumulado. El retorno (timeout) no cambia: solo el ruido.
        static std::atomic<uint64_t> timeouts{0};
        uint64_t k = ++timeouts;
        if ((k & 0x3FF) == 1)
            log("net %s: os::WaitSystemEvent -> 0xEA01 (timeout), lr=%llx (x%llu en total)", who(),
                (unsigned long long)lr, (unsigned long long)k);
        ret_u32(c, 0xEA01u);
    }
}
void os_destroy_system_event(CPU& c) {
    log("net %s: os::DestroySystemEvent(type=%u) -> 0 (no-op), caller %s", who(),
        c.x[0] ? uint32_t(c.x[0]) : 0, describe(c.x[30]).c_str());
    ret_u32(c, 0);
}

// ---- nifm as seen from INSIDE the sdk -----------------------------------------------------------------------
// The game's online mode asks nn::account for its network-service account, and the sdk's first step there is
// account::detail::CheckInternetAvailability, which calls nifm::GetClientId + nifm::IsAnyInternetRequestAccepted
// through the sdk's OWN PLT stubs (the game never imports them, so an import-level HLE could never match). The
// real sdk code talked to the nonexistent nifm sysmodule, GetClientId came back 0, the check returned 0x767c and
// the game sat in its error loop (0x80680010 -> ShowError -> retry). The loader fills every module's GOT through
// hle_lookup, so registering these intercepts the sdk's internal calls too.
void nifm_get_client_id(CPU& c) {
    log("net %s: GetClientId -> 1 (fake), caller %s", who(), describe(c.x[30]).c_str());
    ret_u32(c, 1);  // odd on purpose: CheckInternetAvailability tests bit 0 of the result
}
void nifm_any_internet_accepted(CPU& c) {
    log("net %s: IsAnyInternetRequestAccepted(%u) -> true, caller %s", who(), uint32_t(c.x[0]),
        describe(c.x[30]).c_str());
    ret_bool(c, true);
}

// ---- registrations ----------------------------------------------------------------------------------------
NX_HLE("_ZN2nn4nifm10InitializeEv", nifm_ok);
NX_HLE("_ZN2nn4nifm20SubmitNetworkRequestEv", nifm_submit_request);
NX_HLE("_ZN2nn4nifm27SubmitNetworkRequestAndWaitEv", nifm_submit_request);
NX_HLE("_ZN2nn4nifm22IsNetworkRequestOnHoldEv", nifm_request_on_hold);
NX_HLE("_ZN2nn4nifm20CancelNetworkRequestEv", nifm_ok);
NX_HLE("_ZN2nn4nifm18IsNetworkAvailableEv", nifm_is_network_available);
NX_HLE("_ZN2nn4nifm31HandleNetworkRequestErrorResultEv", nifm_error_result);
NX_HLE("_ZN2nn4nifm22GetCurrentProxySettingEPNS0_12ProxySettingE", nifm_proxy_setting);
NX_HLE("_ZN2nn4nifm26GetCurrentPrimaryIpAddressEP7in_addr", nifm_primary_ip);
// Called from INSIDE the sdk (CheckInternetAvailability), not imported by the game: the loader still fills the
// sdk's GOT slots through hle_lookup, so these intercept the sdk's own PLT stubs.
NX_HLE("_ZN2nn4nifm11GetClientIdEv", nifm_get_client_id);
NX_HLE("_ZN2nn4nifm28IsAnyInternetRequestAcceptedENS0_8ClientIdE", nifm_any_internet_accepted);
// The account token-cache flow, HLE'd from the game's imports (see account_ensure_token_cache_async).
NX_HLE("_ZN2nn7account44EnsureNetworkServiceAccountIdTokenCacheAsyncEPNS0_12AsyncContextERKNS0_10UserHandleE",
       account_ensure_token_cache_async);
NX_HLE("_ZN2nn7account12AsyncContext14GetSystemEventEPNS_2os11SystemEventE", account_get_system_event);
NX_HLE("_ZN2nn7account12AsyncContext9GetResultEv", account_get_result);
NX_HLE("_ZN2nn7account37LoadNetworkServiceAccountIdTokenCacheEPmPcmRKNS0_10UserHandleE", account_load_token_cache);
// os::WaitSystemEvent / DestroySystemEvent: el flujo de cuenta espera en el evento de GetSystemEvent (tag 1) y
// luego lo destruye. HLEados para no bloquear en un evento que no existe realmente.
NX_HLE("_ZN2nn2os15WaitSystemEventEPNS0_15SystemEventTypeE", os_wait_system_event);
NX_HLE("_ZN2nn2os18DestroySystemEventEPNS0_15SystemEventTypeE", os_destroy_system_event);

NX_HLE("_ZN2nn6socket10InitializeERKNS0_6ConfigE", nifm_ok);
NX_HLE("_ZN2nn6socket6SocketENS0_6FamilyENS0_4TypeENS0_8ProtocolE", socket_socket);
NX_HLE("_ZN2nn6socket7ConnectEiPKNS0_8SockAddrEj", socket_connect);
NX_HLE("_ZN2nn6socket4BindEiPKNS0_8SockAddrEj", socket_bind);
NX_HLE("_ZN2nn6socket6ListenEii", socket_listen);
NX_HLE("_ZN2nn6socket6AcceptEiPNS0_8SockAddrEPj", socket_accept);
NX_HLE("_ZN2nn6socket4RecvEiPvmNS0_7MsgFlagE", socket_recv);
NX_HLE("_ZN2nn6socket4SendEiPKvmNS0_7MsgFlagE", socket_send);
NX_HLE("_ZN2nn6socket5CloseEi", socket_close);
NX_HLE("_ZN2nn6socket5FcntlEiNS0_12FcntlCommandEz", socket_fcntl);
NX_HLE("_ZN2nn6socket6SelectEiPNS0_5FdSetES2_S2_PNS0_7TimeValE", socket_select);
NX_HLE("_ZN2nn6socket8ShutdownEiNS0_14ShutdownMethodE", socket_shutdown);
NX_HLE("_ZN2nn6socket10GetSockOptEiNS0_5LevelENS0_6OptionEPvPj", socket_getsockopt);
NX_HLE("_ZN2nn6socket10SetSockOptEiNS0_5LevelENS0_6OptionEPKvj", socket_setsockopt);
NX_HLE("_ZN2nn6socket12GetLastErrorEv", socket_getlasterror);
NX_HLE("_ZN2nn6socket11GetAddrInfoEPKcS2_PKNS0_8AddrInfoEPPS3_", socket_getaddrinfo);
NX_HLE("_ZN2nn6socket12FreeAddrInfoEPNS0_8AddrInfoE", socket_freeaddrinfo);
NX_HLE("_ZN2nn6socket9InetHtonlEj", socket_inet_htonl);
NX_HLE("_ZN2nn6socket9InetHtonsEt", socket_inet_htons);
NX_HLE("_ZN2nn3nsd9ResolveExEPNS0_4FqdnERKS1_", nsd_resolve);
NX_HLE("_ZN2nn3ssl7Context6CreateENS1_10SslVersionE", ssl_create);
NX_HLE("_ZN2nn3err9ShowErrorENS_6ResultE", err_show_error);
// The overload the game ACTUALLY imports (verified in its NSO symbol table): the Result one above matches nothing.
NX_HLE("_ZN2nn3err9ShowErrorERKNS0_18ErrorResultVariantE", err_show_error_variant);
// Log the Result the game's netcode stores as its pending error (see err_variant_assign).
NX_HLE("_ZN2nn3err18ErrorResultVariantaSERKNS_6ResultE", err_variant_assign);

}  // namespace nx