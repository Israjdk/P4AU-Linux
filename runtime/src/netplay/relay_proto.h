// Relay control protocol for the private netplay relay (tools/netplay_relay). Standalone on purpose (no sockets,
// no runtime), like netplay_proto.h: the relay tool and netplay.cpp both include it, and a test pins the sizes.
//
// The relay is a private "server" both peers connect to instead of talking peer-to-peer. It pairs a host and a
// client for a room, then forwards their game packets (the NXNP protocol of netplay_proto.h) between them, adding
// a configurable one-way latency and jitter so prediction/rollback can be exercised on one machine.
//
// Two message families share the same UDP socket:
//   - relay control (magic kRelayMagic): REG_HOST / REG_JOIN to pair, PAIRED / WAITING / REFUSED as feedback;
//   - game traffic (magic kMagic, netplay_proto.h): the relay does not parse it, it just forwards it.
// The magics differ, so a game packet is never mistaken for control and vice versa.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace nx::relay {

constexpr uint32_t kRelayMagic = 0x524C5901;  // "RLY\x01"

// Control message types.
constexpr uint8_t kRegHost = 1;    // peer -> relay: "host a room"
constexpr uint8_t kRegJoin = 2;    // peer -> relay: "join a room"
constexpr uint8_t kPaired = 3;     // relay -> peer: paired, role says which side
constexpr uint8_t kWaiting = 4;    // relay -> host: registered, no client yet
constexpr uint8_t kRefused = 5;    // relay -> peer: room full / no such room
constexpr uint8_t kListRooms = 6;  // peer -> relay: "what rooms are there?" (read-only, does not register)
constexpr uint8_t kRoomList = 7;   // relay -> peer: the rooms and who is in them

// Role carried by kPaired (and used by netplay.cpp to pick its side).
constexpr uint8_t kRoleHost = 0;
constexpr uint8_t kRoleClient = 1;

constexpr size_t kRoomLen = 32;
constexpr int kMaxRoomsListed = 16;  // how many rooms a kRoomList carries at most

struct RelayHdr {
    uint32_t magic;  // kRelayMagic
    uint8_t type;
    uint8_t _pad[3];
    uint32_t seq;
};

// One room in a kRoomList: its name and who is in it. Packed (no padding) so the list stays small on the wire.
struct RoomInfo {
    char name[kRoomLen];
    uint8_t has_host;    // 1 if a host is registered
    uint8_t has_client;  // 1 if a client is registered
    uint8_t paired;      // 1 if host and client are both in and paired
    uint8_t active;      // 1 if either peer sent us a packet in the last 3 s (not a zombie room)
    uint8_t _pad;
};
static_assert(sizeof(RoomInfo) == kRoomLen + 5);

struct RoomListMsg {
    RelayHdr hdr;
    uint8_t count;             // how many rooms follow (up to kMaxRoomsListed)
    uint8_t _pad[3];
    RoomInfo rooms[kMaxRoomsListed];
};

struct RegHostMsg {
    RelayHdr hdr;
    char room[kRoomLen];
};

struct RegJoinMsg {
    RelayHdr hdr;
    char room[kRoomLen];
};

struct PairedMsg {
    RelayHdr hdr;
    char room[kRoomLen];
    uint8_t role;  // kRoleHost / kRoleClient
};

struct StatusMsg {
    RelayHdr hdr;
    char room[kRoomLen];
    uint8_t status;  // kWaiting / kRefused
};

static_assert(sizeof(RelayHdr) == 12);

// The minimum bytes a control packet of `type` must hold to be readable; 0 for an unknown type (dropped).
constexpr size_t relay_min_bytes(uint8_t type) {
    switch (type) {
        case kRegHost: return sizeof(RegHostMsg);
        case kRegJoin: return sizeof(RegJoinMsg);
        case kPaired: return sizeof(PairedMsg);
        case kWaiting: return sizeof(StatusMsg);
        case kRefused: return sizeof(StatusMsg);
        case kListRooms: return sizeof(RelayHdr);  // no payload: the header's type is the whole request
        case kRoomList: return sizeof(RoomListMsg);
        default: return 0;
    }
}

// Copy the header out of a buffer: false when too short or the magic is wrong.
inline bool relay_decode_hdr(const void* buf, size_t n, RelayHdr& out) {
    if (n < sizeof(RelayHdr)) return false;
    std::memcpy(&out, buf, sizeof(out));
    return out.magic == kRelayMagic;
}

// Copy a whole control message of type T out of a buffer: false when the packet is too short.
template <class T>
inline bool relay_decode(const void* buf, size_t n, T& out) {
    if (n < sizeof(T)) return false;
    std::memcpy(&out, buf, sizeof(out));
    return true;
}

}  // namespace nx::relay