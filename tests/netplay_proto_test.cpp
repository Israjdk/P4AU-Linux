// netplay_proto.h protocol tests: wire sizes, header decoding, per-type validation, round-trips.
// Standalone (the header has no sockets or platform deps), like keymap_test.
#include "netplay/netplay_proto.h"

#include <cstdio>
#include <cstring>

using namespace nx::netplay;

static int g_failures = 0;

#define CHECK(cond)                                                                 \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            g_failures++;                                                            \
        }                                                                            \
    } while (0)

// Every message type round-trips through a buffer: encode, decode by its own struct, fields survive, and a
// packet one byte short is refused.
template <class T>
void roundtrip(uint8_t type, const T& src) {
    char buf[sizeof(T)];
    std::memcpy(buf, &src, sizeof src);

    T out{};
    CHECK(msg_decode(buf, sizeof buf, out));
    CHECK(std::memcmp(&src, &out, sizeof src) == 0);

    MsgHdr hdr;
    CHECK(msg_decode_hdr(buf, sizeof buf, hdr));
    CHECK(hdr.magic == kMagic);
    CHECK(hdr.type == type);

    // Truncated by one byte: too short for the struct, refused (this is what a short or truncated UDP packet
    // used to do: read past its end).
    CHECK(!msg_decode(buf, sizeof buf - 1, out));
}

int main() {
    // The header is the wire's fixed part.
    static_assert(sizeof(MsgHdr) == 16);

    // Every known type needs at least a header, and its struct's exact size; unknown types are dropped.
    const uint8_t known[] = {kMsgDiscover, kMsgJoin,    kMsgAccept, kMsgInput,
                             kMsgReady,    kMsgStateHash, kMsgPing, kMsgDisconnect,
                             kMsgFrameAdvance, kMsgPlayerState, kMsgPong, kMsgSaveHash};
    for (uint8_t t : known) {
        CHECK(msg_min_bytes(t) > 0);
        CHECK(msg_min_bytes(t) >= sizeof(MsgHdr));
    }
    CHECK(msg_min_bytes(kMsgDisconnect) == sizeof(MsgHdr));  // the only type that is just a header
    CHECK(msg_min_bytes(0) == 0);
    CHECK(msg_min_bytes(kMsgSaveHash + 1) == 0);
    CHECK(msg_min_bytes(255) == 0);

    // Handshake vs session classification: only the three setup messages are handshake; everything else belongs
    // to an established session and is only accepted from the authenticated peer.
    CHECK(msg_is_handshake(kMsgDiscover));
    CHECK(msg_is_handshake(kMsgJoin));
    CHECK(msg_is_handshake(kMsgAccept));
    for (uint8_t t : known)
        if (t != kMsgDiscover && t != kMsgJoin && t != kMsgAccept) CHECK(!msg_is_handshake(t));

    // Header decoding: too short, no magic to check, wrong magic, valid.
    char buf[64] = {};
    MsgHdr hdr;
    CHECK(!msg_decode_hdr(buf, 0, hdr));
    CHECK(!msg_decode_hdr(buf, sizeof(MsgHdr) - 1, hdr));

    MsgHdr wrong{kMagic ^ 1, kMsgInput, {0}, 0, 0};
    std::memcpy(buf, &wrong, sizeof wrong);
    CHECK(!msg_decode_hdr(buf, sizeof buf, hdr));

    MsgHdr good{kMagic, kMsgInput, {0}, 42, 7};
    std::memcpy(buf, &good, sizeof good);
    CHECK(msg_decode_hdr(buf, sizeof buf, hdr));
    CHECK(hdr.type == kMsgInput && hdr.seq == 42 && hdr.frame == 7);

    // Round-trips of every message type, with distinctive field values.
    {
        DiscoverMsg m{};
        m.hdr = {kMagic, kMsgDiscover, {0}, 1, 0};
        m.seed = 0x0123456789ABCDEFull;
        std::snprintf(m.version, sizeof m.version, "p4au-test");
        roundtrip(kMsgDiscover, m);
    }
    {
        JoinMsg m{};
        m.hdr = {kMagic, kMsgJoin, {0}, 2, 0};
        m.seed = 0xFEDCBA9876543210ull;
        std::snprintf(m.name, sizeof m.name, "Player2");
        roundtrip(kMsgJoin, m);
    }
    {
        AcceptMsg m{};
        m.hdr = {kMagic, kMsgAccept, {0}, 3, 0};
        m.seed = 0x1122334455667788ull;
        m.player_id = 1;
        roundtrip(kMsgAccept, m);
    }
    {
        InputMsg m{};
        m.hdr = {kMagic, kMsgInput, {0}, 4, 1234};
        m.buttons = 0xDEADBEEFCAFEBABEull;
        m.lx = -1000;
        m.ly = 2000;
        m.rx = -3000;
        m.ry = 4000;
        roundtrip(kMsgInput, m);
    }
    {
        ReadyMsg m{};
        m.hdr = {kMagic, kMsgReady, {0}, 5, 0};
        m.player_id = 1;
        m.character = 7;
        roundtrip(kMsgReady, m);
    }
    {
        StateHashMsg m{};
        m.hdr = {kMagic, kMsgStateHash, {0}, 6, 6001};
        m.hash = 0xCBF29CE484222325ull;
        roundtrip(kMsgStateHash, m);
    }
    {
        PingMsg m{};
        m.hdr = {kMagic, kMsgPing, {0}, 7, 0};
        m.t_ns = 123456789012345ull;
        roundtrip(kMsgPing, m);
    }
    {
        PongMsg m{};
        m.hdr = {kMagic, kMsgPong, {0}, 8, 0};
        m.t_ns = 98765432109876ull;
        roundtrip(kMsgPong, m);
    }
    {
        FrameAdvanceMsg m{};
        m.hdr = {kMagic, kMsgFrameAdvance, {0}, 9, 4321};
        roundtrip(kMsgFrameAdvance, m);
    }
    {
        PlayerStateMsg m{};
        m.hdr = {kMagic, kMsgPlayerState, {0}, 10, 0};
        m.player_id = 0;
        m.health = 1000;
        m.max_health = 1000;
        m.x = -512;
        m.y = 2048;
        roundtrip(kMsgPlayerState, m);
    }
    {
        // Disconnect is just a header.
        MsgHdr m{kMagic, kMsgDisconnect, {0}, 11, 0};
        roundtrip(kMsgDisconnect, m);
    }
    {
        SaveHashMsg m{};
        m.hdr = {kMagic, kMsgSaveHash, {0}, 12, 0};
        m.hash = 0x9E3779B97F4A7C15ull;
        roundtrip(kMsgSaveHash, m);
    }

    if (g_failures) {
        std::printf("netplay_proto: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("netplay_proto: all checks passed\n");
    return 0;
}