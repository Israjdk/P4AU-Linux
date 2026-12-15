// Netplay LAN (local network) implementation: UDP lockstep frame exchange.
// Host (NX_NET_HOST=1) listens on port 27015, Client (NX_NET_JOIN=<IP>) connects.
// Both peers run deterministic mode with the same seed and exchange inputs every frame.
// Lockstep: host waits for remote input before advancing each frame.
// Menu sync: client mirrors host's pad 0 inputs so both see the same menus.
// Input delay: NX_NET_DELAY=<n> frames (default 2).

#pragma once

#include <cstdint>

namespace nx::plat {
struct PadState;
}

namespace nx::netplay {

// boot(), before the guest starts: sets the session up from the settings and blocks for the handshake.
void start();
bool active();
// After each present: applies remote inputs, checks desync, and manages lockstep.
// Returns true if this device should advance the game frame (host: when both inputs ready;
// client: when host confirms frame advance).
void on_frame();
// Should this device advance the game frame? (host: when both inputs ready;
// client: when host confirms frame advance). Called before each frame advance.
bool should_advance_frame();
// Feed our local input for sending to peer (called from platform sample_input()).
void feed_local_input(uint64_t frame, uint64_t buttons, int32_t lx, int32_t ly, int32_t rx, int32_t ry);
// Get the latest remote input received (for platform to mix into local pads).
bool get_remote_input(nx::plat::PadState& out);
// Input delay in frames (NX_NET_DELAY, default 2).
int input_delay();

// Menu sync API
bool peer_ready();
bool both_ready();
void set_my_ready(bool ready, uint8_t character);
uint8_t get_my_character();
uint8_t get_peer_character();
bool is_client();
bool is_host();

}  // namespace nx::netplay