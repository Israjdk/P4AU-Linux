// Phase 2 of the rollback plan: the guest-memory + counters snapshot. See snapshot.h for what it covers and
// what it does NOT do (rewinding a running thread is phase 3; per-frame cost is phase 4's dirty tracking).
#include "snapshot.h"

#include <cstring>
#include <vector>

#include <nx/runtime.h>

#include "determinism.h"
#include "platform.h"

namespace nx::netplay {

namespace {

constexpr uint32_t kMagic = 0x5034534E;  // "P4SN"
constexpr uint32_t kVersion = 1;

// The blob: one header, then the range table (addr, size per captured block, in walk order), then every
// block's bytes concatenated in that same order.
struct SnapHdr {
    uint32_t magic;
    uint32_t version;
    uint64_t frame;           // nx::g_frame when the snapshot was taken
    uint64_t n_ranges;
    uint64_t virtual_clock;   // det: the main thread's virtual clock
    uint64_t reads;           // det: its clock reads this frame
    uint64_t rng_state;       // det: GenerateRandomBytes' splitmix64 state
    uint64_t data_bytes;
};

// What to capture: every block the guest can write that is not an inaccessible gap. Alias ranges mirror other
// memory (or hold transfer memory); capturing them too is a safe superset. The blocks the vm map holds are
// committed by construction (the runtime vm_sets after plat::commit), so reading their bytes is safe.
bool worth_snapshotting(uint32_t state) {
    return state != kMemInaccessible && state != kMemFree;
}

struct Collector {
    std::vector<std::pair<uint64_t, uint64_t>>* ranges;
};

void collect_range(uint64_t addr, uint64_t size, uint32_t state, void* ud) {
    if (!worth_snapshotting(state)) return;
    static_cast<Collector*>(ud)->ranges->push_back({addr, size});
}

void put(std::vector<uint8_t>& buf, const void* p, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    buf.insert(buf.end(), b, b + n);
}

size_t blob_size(const std::vector<std::pair<uint64_t, uint64_t>>& ranges) {
    size_t bytes = 0;
    for (const auto& r : ranges) bytes += r.second;
    return sizeof(SnapHdr) + ranges.size() * 16 + bytes;
}

}  // namespace

bool snapshot_query(size_t& size) {
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    Collector c{&ranges};
    vm_foreach(collect_range, &c);
    size = blob_size(ranges);
    return true;
}

bool snapshot_save(uint8_t* out, size_t& size) {
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    Collector c{&ranges};
    vm_foreach(collect_range, &c);
    const size_t need = blob_size(ranges);
    if (!out) {
        size = need;
        return true;
    }
    if (size < need) {
        size = need;
        return false;
    }
    std::vector<uint8_t> buf;
    buf.reserve(need);
    SnapHdr h{};
    h.magic = kMagic;
    h.version = kVersion;
    h.frame = g_frame.load();
    h.n_ranges = ranges.size();
    uint64_t bytes = 0;
    for (const auto& r : ranges) bytes += r.second;
    h.data_bytes = bytes;
    det::capture_counters(h.virtual_clock, h.reads, h.rng_state);
    put(buf, &h, sizeof h);
    for (const auto& r : ranges) {
        put(buf, &r.first, 8);
        put(buf, &r.second, 8);
    }
    for (const auto& r : ranges)
        put(buf, reinterpret_cast<const void*>(r.first), r.second);  // guest pointers are host pointers
    std::memcpy(out, buf.data(), need);
    size = need;
    return true;
}

bool snapshot_load(const uint8_t* data, size_t size) {
    if (size < sizeof(SnapHdr)) return false;
    SnapHdr h;
    std::memcpy(&h, data, sizeof h);
    if (h.magic != kMagic || h.version != kVersion) return false;
    if (size != sizeof(SnapHdr) + h.n_ranges * 16 + h.data_bytes) return false;
    // First pass: every range must still exist with the same size (the layout is deterministic; a mismatch
    // means the snapshot is from a different run state, so refuse rather than write into a gap).
    const uint8_t* p = data + sizeof h;
    for (uint64_t k = 0; k < h.n_ranges; k++) {
        uint64_t a, s;
        std::memcpy(&a, p, 8);
        std::memcpy(&s, p + 8, 8);
        p += 16;
        const VmInfo v = vm_query(a);
        if (v.state == kMemFree || v.addr != a || v.size < s) return false;
    }
    // Second pass: write the bytes back and restore the counters.
    p = data + sizeof h;
    for (uint64_t k = 0; k < h.n_ranges; k++) {
        uint64_t a, s;
        std::memcpy(&a, p, 8);
        std::memcpy(&s, p + 8, 8);
        p += 16;
        std::memcpy(reinterpret_cast<void*>(a), p, s);
        p += s;
    }
    det::restore_counters(h.virtual_clock, h.reads, h.rng_state);
    g_frame.store(h.frame);  // normally a no-op: the verification run loads at the frame the snapshot was taken
    return true;
}

bool snapshot_save_file(const std::string& path) {
    size_t need = 0;
    snapshot_query(need);
    if (need == 0) return false;
    std::vector<uint8_t> buf(need);
    size_t got = 0;
    if (!snapshot_save(buf.data(), got) || got != need) return false;
    FILE* f = plat::fopen_utf8(path, "wb");
    if (!f) return false;
    const bool ok = std::fwrite(buf.data(), 1, need, f) == need;
    std::fclose(f);
    return ok;
}

bool snapshot_load_file(const std::string& path) {
    FILE* f = plat::fopen_utf8(path, "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (n <= 0) {
        std::fclose(f);
        return false;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(n));
    const bool read_ok = std::fread(buf.data(), 1, buf.size(), f) == buf.size();
    std::fclose(f);
    return read_ok && snapshot_load(buf.data(), buf.size());
}

}  // namespace nx::netplay
