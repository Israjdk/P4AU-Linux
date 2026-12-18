// Netplay wire protocol: message layout, sizes and decoding. Standalone on purpose (no sockets, no platform, no
// runtime): netplay.cpp encodes and decodes with it, and tests/netplay_proto_test.cpp pins the sizes and the
// validation, so the protocol is testable without a network.
//
// Every packet starts with a MsgHdr. Both peers run the same binary, so the structs' sizes are the protocol: a
// packet shorter than the struct its header claims is dropped whole, and every field is read with memcpy (the
// buffer arrives as char[], so casting it to these structs would be an alignment/aliasing violation).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace nx::netplay {

constexpr uint32_t kMagic = 0x4E584E50;  // "NXNP"

constexpr uint8_t kMsgDiscover = 1;
constexpr uint8_t kMsgJoin = 2;
constexpr uint8_t kMsgAccept = 3;
constexpr uint8_t kMsgInput = 4;
constexpr uint8_t kMsgReady = 5;
constexpr uint8_t kMsgStateHash = 6;
constexpr uint8_t kMsgPing = 7;
constexpr uint8_t kMsgDisconnect = 8;
constexpr uint8_t kMsgFrameAdvance = 9;   // host -> client: "I advanced to frame N"
constexpr uint8_t kMsgPlayerState = 10;   // host/client: health/position sync
constexpr uint8_t kMsgPong = 11;          // echoes a Ping's t_ns: the peer's RTT
constexpr uint8_t kMsgSaveHash = 12;      // the peer's save-data hash, exchanged once a session is up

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

// One frame of input in the redundant history carried by every InputMsg. Axes are kStickMax (0x7FFF).
struct InputSample {
    uint32_t frame;
    uint32_t _pad;
    uint64_t buttons;
    int16_t lx, ly, rx, ry;
    uint32_t _pad2;
};

// Every InputMsg repeats the last kInputHistory frames of local input, not just the current one.
// A single UDP loss (or a late packet) would otherwise leave a hole the receiver can never fill:
// it would fall back to a wrong sample and the two simulations would diverge. With the history,
// as long as the delay covers the jitter, the input for every frame arrives before it is needed.
constexpr int kInputHistory = 8;

struct InputMsg {
    MsgHdr hdr;  // hdr.frame: the sender's current frame
    uint64_t buttons;
    int32_t lx, ly, rx, ry;
    uint8_t count;  // valid entries in hist (oldest first, newest last)
    uint8_t _pad[3];
    InputSample hist[kInputHistory];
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

// The two peers must run the same save data (bbsave.dat: menu category, options, unlocks live there). Each side
// hashes its saves once the session is up and exchanges the hashes; a mismatch is a loud warning, not fatal.
struct SaveHashMsg {
    MsgHdr hdr;
    uint64_t hash;
};

// A ping carries the sender's clock; the peer answers with a Pong echoing it, and the sender measures the RTT.
struct PingMsg {
    MsgHdr hdr;
    uint64_t t_ns;
};

struct PongMsg {
    MsgHdr hdr;
    uint64_t t_ns;
};

struct FrameAdvanceMsg {
    MsgHdr hdr;  // hdr.frame: the host's new frame number
};

struct PlayerStateMsg {
    MsgHdr hdr;
    uint8_t player_id;
    int32_t health;
    int32_t max_health;
    int32_t x;
    int32_t y;
};

static_assert(sizeof(MsgHdr) == 16, "MsgHdr is the wire header: keep it 16 bytes");

// The minimum bytes a packet of `type` must hold to be readable; 0 for an unknown type (dropped).
constexpr size_t msg_min_bytes(uint8_t type) {
    switch (type) {
        case kMsgDiscover: return sizeof(DiscoverMsg);
        case kMsgJoin: return sizeof(JoinMsg);
        case kMsgAccept: return sizeof(AcceptMsg);
        case kMsgInput: return sizeof(InputMsg);
        case kMsgReady: return sizeof(ReadyMsg);
        case kMsgStateHash: return sizeof(StateHashMsg);
        case kMsgPing: return sizeof(PingMsg);
        case kMsgDisconnect: return sizeof(MsgHdr);
        case kMsgFrameAdvance: return sizeof(FrameAdvanceMsg);
        case kMsgPlayerState: return sizeof(PlayerStateMsg);
        case kMsgPong: return sizeof(PongMsg);
        case kMsgSaveHash: return sizeof(SaveHashMsg);
        default: return 0;
    }
}

// Handshake messages set a session up; everything else belongs to an established session and netplay.cpp only
// accepts it from the authenticated peer's address.
constexpr bool msg_is_handshake(uint8_t type) {
    return type == kMsgDiscover || type == kMsgJoin || type == kMsgAccept;
}

// Copy the header out of a packet buffer: false when the packet is too short or the magic is wrong.
inline bool msg_decode_hdr(const void* buf, size_t n, MsgHdr& out) {
    if (n < sizeof(MsgHdr)) return false;
    std::memcpy(&out, buf, sizeof(out));
    return out.magic == kMagic;
}

// Copy a whole message of type T out of a packet buffer: false when the packet is too short for it.
template <class T>
inline bool msg_decode(const void* buf, size_t n, T& out) {
    if (n < sizeof(T)) return false;
    std::memcpy(&out, buf, sizeof(out));
    return true;
}

}  // namespace nx::netplay