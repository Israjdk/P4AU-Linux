// Netplay LAN (local network) implementation: UDP lockstep frame exchange.
// Host (NX_NET_HOST=1) listens on port 27015, Client (NX_NET_JOIN=<IP>) connects.
// Both peers run deterministic mode with the same seed and exchange inputs every frame.
// Lockstep: host waits for remote input before advancing each frame. Client waits for
// host confirmation before advancing. This guarantees both peers are on the same frame.
// Menu sync: client mirrors host's pad 0 inputs so both see the same menus.
// Input delay: NX_NET_DELAY=<n> frames (default 4).
//
// Network reliability:
// - Remote inputs are buffered per frame (UDP can arrive out of order).
// - Host sends FrameAdvance every frame so client never blocks.
// - Peer disconnection detected after 5 seconds of silence: the session HOLDS (frames stay aligned, so a peer
//   that is still running can re-join and resume exactly where it stopped) for a 30 s grace; past it the session
//   ends and the game carries on alone.
// - Desync (a state-hash mismatch, compared per battle frame on the game thread's cache): both peers freeze on
//   the spot — the present pass marks it with a halt dot — until the user aborts (F1 menu) or a 30 s auto-resume
//   ends the session. NX_DET_HASH_WORDS=1 shows which word diverged.
// - Input prediction: if remote input for a frame is missing, use last known input
//   to reduce perceived lag.
// - Partial state sync: health and position sent every other frame to detect major desync.
// - Save-data hash: the peers exchange a hash of their bbsave.dat once the session is up; a mismatch is a loud
//   warning (menu category, options and unlocks may not match), not fatal.
// - Configurable port: NX_NET_PORT=<port> (default 27015).

#pragma once

#include <cstddef>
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
// client: when host confirms frame advance). Called before each frame advance.
bool on_frame();
bool should_advance_frame();

// Save / restore full frame state for rollback. The game registers callbacks that copy its
// entire battle state (health, positions, anims, narrators, RNG, ...) into / out of a byte blob.
// Keep it small: one blob per frame, last kRollbackFrames kept.
using StateSave = void (*)(uint8_t* out, size_t* size);   // serialize current state (out==nullptr: write required size)
using StateLoad = void (*)(const uint8_t* data, size_t size); // restore state from blob
void set_state_save_load(StateSave save, StateLoad load);
// Roll back `frames` frames and re-simulate with corrected remote input. Returns the frame
// we rolled back to, or 0 if nothing to roll back.
uint32_t rollback(uint32_t frames);
constexpr uint32_t kRollbackFrames = 12;
// Feed our local input for sending to peer (called from platform sample_input()).
void feed_local_input(uint64_t frame, uint64_t buttons, int32_t lx, int32_t ly, int32_t rx, int32_t ry);
// Our own input for a specific frame, so both peers can apply the same delayed pair
// (local and remote) to the same simulation frame. False if we have no record of it.
bool get_local_input(uint64_t frame, nx::plat::PadState& out);
// Get remote input for a specific frame (for lockstep). Looks up per-frame buffer first,
// falls back to latest, then falls back to last known input (prediction). Called from
// read_pad()/read_pad2().
bool get_remote_input(uint64_t frame, nx::plat::PadState& out);
// True once both character objects hold a sane max HP: the fight is running (not a menu).
bool battle_active();
// Input delay in frames (NX_NET_DELAY, default 4).
int input_delay();
// Port to use for LAN (NX_NET_PORT, default 27015).
uint16_t net_port();

// Connection health
bool peer_disconnected();  // true if no packets from peer for 5+ seconds
bool peer_connected();     // true if we have an active peer

// Network statistics (for diagnostics)
uint64_t net_packets_sent();
uint64_t net_packets_received();
uint64_t net_rtt_ns();  // estimated round-trip time in nanoseconds

// Session health (desync / hold / abort). A desynced or held session freezes the game (on_frame blocks);
// abort_session() ends it for good and the game carries on alone from the state it has. Once a session is over,
// joins and accepts are ignored — a peer that boots fresh would be at another frame — so playing online again
// means restarting both games.
bool desynced();        // a state-hash mismatch was detected: frames are held
bool session_halted();  // desynced() or holding for a silent peer
bool save_mismatch();   // the peers' save-data hashes differ (a warning, not fatal)
uint64_t my_save_hash();
uint64_t peer_save_hash();
void abort_session();

// Partial state sync: health and position for both players
struct PlayerState {
    int32_t health = 0;
    int32_t max_health = 0;
    int32_t x = 0;
    int32_t y = 0;
};
void set_my_state(const PlayerState& state);
void set_peer_state(const PlayerState& state);
PlayerState get_my_state();
PlayerState get_peer_state();
bool states_match();  // true if both peers' states are close enough

// Menu sync API
bool peer_ready();
bool both_ready();
void set_my_ready(bool ready, uint8_t character);
uint8_t get_my_character();
uint8_t get_peer_character();
bool is_client();
bool is_host();

}  // namespace nx::netplay