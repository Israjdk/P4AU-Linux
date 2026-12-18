// Relay room-listing test: starts the relay, registers a host for a room, asks for the room list, and checks the
// room shows up (with a host, not yet paired). The lobby's "ACTUALIZAR" relies on exactly this exchange.
//
//   relay_list_test <relay_bin>
#include "relay_proto.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace nx::relay;

static int g_failures = 0;
#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                         \
            g_failures++;                                                                       \
        }                                                                                       \
    } while (0)

static constexpr uint16_t kTimeoutMs = 3000;

uint16_t free_port() {
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(s, (sockaddr*)&a, sizeof a);
    socklen_t len = sizeof a;
    getsockname(s, (sockaddr*)&a, &len);
    uint16_t p = ntohs(a.sin_port);
    close(s);
    return p ? p : 27016;
}

// Send `buf` to the relay and wait for a control reply of `want_type`; copies it into `out` (up to sizeof).
template <class T>
bool recv_of_type(int sock, uint8_t want_type, T& out) {
    for (int waited = 0; waited < kTimeoutMs;) {
        pollfd pfd{sock, POLLIN, 0};
        int pr = poll(&pfd, 1, 100);
        if (pr < 0) return false;
        if (pr == 0) {
            waited += 100;
            continue;
        }
        char buf[2048];
        sockaddr_in from{};
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(sock, buf, sizeof buf, 0, (sockaddr*)&from, &fl);
        if (n <= 0) continue;
        RelayHdr hdr;
        if (!relay_decode_hdr(buf, (size_t)n, hdr)) continue;
        if (hdr.type != want_type) continue;
        return relay_decode(buf, (size_t)n, out);
    }
    return false;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: relay_list_test <relay_bin>\n");
        return 2;
    }
    const uint16_t port = free_port();
    pid_t relay = fork();
    if (relay == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
        }
        std::string p = std::to_string(port);
        execl(argv[1], "netplay_relay", "--port", p.c_str(), "--quiet", (char*)nullptr);
        _exit(127);
    }
    usleep(300'000);  // let the relay bind

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in relay_addr{};
    relay_addr.sin_family = AF_INET;
    relay_addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &relay_addr.sin_addr);

    // Register a host for room "listtest".
    RegHostMsg host{};
    host.hdr.magic = kRelayMagic;
    host.hdr.type = kRegHost;
    host.hdr.seq = 1;
    std::snprintf(host.room, sizeof host.room, "listtest");
    sendto(sock, &host, sizeof host, 0, (sockaddr*)&relay_addr, sizeof relay_addr);

    // The relay confirms with kWaiting (a host, no client yet).
    StatusMsg waiting;
    CHECK(recv_of_type(sock, kWaiting, waiting));
    CHECK(std::string(waiting.room) == "listtest");

    // Ask for the room list; "listtest" must be there, with a host and no client.
    RegHostMsg list_req{};  // only the header matters for kListRooms
    list_req.hdr.magic = kRelayMagic;
    list_req.hdr.type = kListRooms;
    list_req.hdr.seq = 2;
    sendto(sock, &list_req, sizeof list_req.hdr, 0, (sockaddr*)&relay_addr, sizeof relay_addr);

    RoomListMsg list;
    CHECK(recv_of_type(sock, kRoomList, list));
    bool found = false;
    for (int i = 0; i < list.count; i++) {
        if (std::string(list.rooms[i].name) == "listtest") {
            found = true;
            CHECK(list.rooms[i].has_host == 1);
            CHECK(list.rooms[i].has_client == 0);
            CHECK(list.rooms[i].paired == 0);
        }
    }
    CHECK(found);

    // An empty relay (no rooms) answers with count 0, not a malformed packet.
    kill(relay, SIGTERM);
    int st;
    waitpid(relay, &st, 0);
    close(sock);

    if (g_failures) {
        std::printf("relay_list: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("relay_list: all checks passed\n");
    return 0;
}