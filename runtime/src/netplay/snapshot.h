// Phase 2 of the rollback plan (docs/netplay-rollback.md): capture and restore everything a deterministic
// re-simulation needs — the guest's memory (module images, heaps, stacks: every vm block that is not an
// inaccessible gap) plus deterministic mode's own counters (the virtual clock, its read count and the
// GenerateRandomBytes stream state) and the frame number.
//
// The blob is as big as the guest's committed memory (hundreds of MB to GBs in P4AU): this is a correctness
// tool and the seed of per-frame snapshots — making it cheap enough for every frame is dirty-page tracking
// (phase 4 in the plan). Restoring under a running thread does NOT rewind its execution (phase 3): what phase 2
// proves is completeness, through the two-run protocol in the docs — run B, diverging from run A only BEFORE
// the snapshot frame, loads A's snapshot there and must produce A's hashes from then on.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace nx::netplay {

// Query / fill / restore. snapshot_save(out, size): out == nullptr -> store the required size in size.
// All of them run on the game thread (the present), where the deterministic mode has the loaders idle.
bool snapshot_query(size_t& size);
bool snapshot_save(uint8_t* out, size_t& size);
bool snapshot_load(const uint8_t* data, size_t size);

// File helpers (det::on_present uses them through NX_SNAP_SAVE / NX_SNAP_LOAD).
bool snapshot_save_file(const std::string& path);
bool snapshot_load_file(const std::string& path);

}  // namespace nx::netplay
