// In-game pre-boot netplay lobby: browse the relay's rooms, pick host/client and a room, and configure the
// session (the NX_NET_* environment variables netplay::start() reads) before the guest boots.
//
// It is a self-contained SDL window driven on the platform's main thread, run BEFORE the game thread starts, so
// there is no cross-thread coordination: the lobby blocks until the player chooses, sets the environment, and
// returns; then the game boots and netplay::start() connects with that configuration. The lobby only QUERIES the
// relay (read-only room list); the actual pairing is done by netplay::start(), from its own socket.
//
// Linux only; a no-op elsewhere (lobby_requested() is false, run() returns true).
#pragma once

namespace nx::netplay {

// Whether the lobby should run: NX_NET_LOBBY=1.
bool lobby_requested();

// Run the lobby (blocking; own SDL window + event loop) until the player picks a room or quits. On success it sets
// NX_NET_RELAY / NX_NET_ROOM and NX_NET_HOST=1 (create) or NX_NET_JOIN=1 (join) for netplay::start(), and returns
// true; on "quit" it returns false and the caller should exit. Linux only (returns true elsewhere).
bool run();

}  // namespace nx::netplay