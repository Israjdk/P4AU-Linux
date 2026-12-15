// Netplay LAN (local network) implementation: UDP lockstep frame exchange.
// Host (NX_NET_HOST=1) listens on port 27015, Client (NX_NET_JOIN=<IP>) connects.
// Both peers run deterministic mode with the same seed and exchange inputs every frame.
// Menu sync: both peers must send READY before advancing to Versus.

#pragma once

#include <cstdint>

namespace nx::netplay {

// boot(), before the guest starts: sets the session up from the settings and blocks for the handshake. On failure
// the game runs offline.
void start();
bool active();
// After each present, with g_frame at its new value (nvnQueuePresentTexture, after det::on_present): the state
// check, this device's input for frame + delay, then the stall until both inputs of this frame are known.
void on_frame();

// ---- Menu sync API ----
// Whether the peer has sent READY (wants to enter Versus).
bool peer_ready();
// Whether both peers are ready.
bool both_ready();
// Mark this peer as ready (called from the game's menu when the player confirms).
void set_my_ready(bool ready, uint8_t character);
// Selected character index (0..7) for this peer.
uint8_t get_my_character();
// Selected character index (0..7) for the peer.
uint8_t get_peer_character();

// Whether this instance is a LAN client (not host). Used by platform to disable local keyboard for pad 0.
bool is_client();

}  // namespace nx::netplay