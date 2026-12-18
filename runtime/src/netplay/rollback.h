// Rollback netcode framework for P4AU netplay — Phase 1 (see docs/netplay-rollback.md). Nothing here touches the
// game yet: this is the rollback *logic* on its own, so it can be tested against a deterministic simulated state
// with injected network latency (tests/rollback_test.cpp). Phase 2 plugs the real snapshot/restore of the game's
// memory into the same interface; Phase 3 wires the re-simulation to the native main thread.
//
// WHY ROLLBACK
// ------------
// The current netplay (netplay.cpp) is lockstep with an input delay: each peer waits for the remote input before
// advancing, so the whole round trip is paid as latency. Rollback replaces waiting with prediction: every peer
// simulates the next frames right away using a PREDICTED remote input (the last one it saw, or neutral), keeps a
// snapshot of the state after each frame, and when the real remote input arrives and differs from the prediction,
// it ROLLS BACK to the last correct snapshot and RE-SIMULATES forward with the corrected input. The perceived
// latency drops to about one frame of prediction instead of the round trip — the difference between playing a
// fighting game at distance and playing it well.
//
// MODEL
// -----
// - Frames are numbered from 1. simulate_to(F) simulates every frame up to and including F.
// - To simulate frame F the engine needs the local input for F (set_local_input) and a remote input for F. The
//   remote input is the REAL one if it has arrived (set_remote_input), otherwise it is PREDICTED as the most recent
//   real remote input from an earlier frame (hold-last), or neutral when there is none — the same causal
//   prediction netplay.cpp uses, never a future input.
// - A real remote input that arrives for a frame already simulated with a different prediction triggers a rollback:
//   the state is restored to just before that frame and every frame up to the present is re-simulated with the
//   corrected input (re-predicting where the real one is still missing). Re-simulation re-checks each frame, so the
//   session converges as more real inputs arrive.
// - Only frames whose snapshot is still within `rollback_window` of the present can be corrected. A real input that
//   arrives for an older frame is too late to fix: overdue() is set (in a real match that would be a desync the
//   window is too small to repair, so the window must cover the worst-case latency).
//
// The simulation state is opaque here: the owner saves and loads it through the callbacks (SaveFn/LoadFn) and
// advances it one frame at a time (StepFn). The engine never interprets it.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <vector>

namespace nx::netplay::rollback {

// One frame of one player's input: the pad state netplay exchanges (buttons + the four axes).
struct FrameInput {
    uint64_t buttons = 0;
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;
};

inline bool operator==(const FrameInput& a, const FrameInput& b) {
    return a.buttons == b.buttons && a.lx == b.lx && a.ly == b.ly && a.rx == b.rx && a.ry == b.ry;
}
inline bool operator!=(const FrameInput& a, const FrameInput& b) { return !(a == b); }

// save(out, size): out == nullptr -> store how many bytes the state needs in size; otherwise write them there.
// load(data, size): restore the state from those bytes.
// step(frame, local, remote): advance the simulation one frame with these two inputs. The engine calls it while
// advancing normally and again, with corrected inputs, while re-simulating after a rollback.
using SaveFn = std::function<void(uint8_t* out, size_t& size)>;
using LoadFn = std::function<void(const uint8_t* data, size_t size)>;
using StepFn = std::function<void(uint64_t frame, const FrameInput& local, const FrameInput& remote)>;

class Engine {
public:
    Engine() = default;
    Engine(SaveFn save, LoadFn load, StepFn step, uint32_t window = 60)
        : save_(std::move(save)), load_(std::move(load)), step_(std::move(step)), window_(window) {}

    void set_callbacks(SaveFn save, LoadFn load, StepFn step) {
        save_ = std::move(save);
        load_ = std::move(load);
        step_ = std::move(step);
    }
    void set_window(uint32_t w) { window_ = w; }
    uint32_t window() const { return window_; }

    // The last frame simulated (0 before the first simulate_to).
    uint64_t current_frame() const { return current_; }
    // How many rollbacks re-simulated at least one frame (diagnostics; the test checks this is exercised).
    uint64_t rollbacks() const { return rollbacks_; }
    // True once a real input arrived for a frame too old for the window to repair.
    bool overdue() const { return overdue_; }

    // Forget everything and start over from frame 1 (the state is whatever the owner has set up).
    void reset() {
        current_ = 0;
        rollbacks_ = 0;
        overdue_ = false;
        initial_ = false;
        local_.clear();
        remote_.clear();
        used_.clear();
        snapshots_.clear();
    }

    // Our own input for `frame`. Set it before simulate_to reaches that frame; a frame with no local input is
    // simulated with a neutral one.
    void set_local_input(uint64_t frame, const FrameInput& in) { local_[frame] = in; }

    // A REAL remote input for `frame`, as it arrives from the network. A future frame is simply stored (it will be
    // used when reached). A frame already simulated with a different prediction rolls back and re-simulates; returns
    // true when a rollback happened. An input too old for the window sets overdue() and changes nothing.
    bool set_remote_input(uint64_t frame, const FrameInput& in) {
        remote_[frame] = in;
        if (frame > current_) return false;  // future: stored, used when reached
        auto used = used_.find(frame);
        if (used != used_.end() && used->second == in) return false;  // the prediction was right
        return reconcile(frame);
    }

    // Simulate every frame up to and including `frame`, predicting the remote input where it is not known yet, and
    // snapshot the state after each one. Returns the frame reached.
    uint64_t simulate_to(uint64_t frame) {
        if (!initial_) {
            snapshots_[1] = capture();  // the state before frame 1 (the owner's setup)
            initial_ = true;
        }
        while (current_ < frame) {
            ++current_;
            FrameInput local = pick(local_, current_);
            FrameInput remote = remote_for(current_);
            used_[current_] = remote;
            step_(current_, local, remote);
            snapshots_[current_ + 1] = capture();  // the state after current_ is the state before current_+1
        }
        prune();
        return current_;
    }

private:
    static FrameInput pick(const std::map<uint64_t, FrameInput>& m, uint64_t frame) {
        auto it = m.find(frame);
        return it == m.end() ? FrameInput{} : it->second;
    }

    // The remote input to simulate `frame` with: the real one if it has arrived, else hold-last from the real
    // inputs of earlier frames, else neutral. Never a future input.
    FrameInput remote_for(uint64_t frame) const {
        auto exact = remote_.find(frame);
        if (exact != remote_.end()) return exact->second;
        auto before = remote_.upper_bound(frame);  // first key > frame; frame itself is absent (checked above)
        if (before == remote_.begin()) return FrameInput{};
        --before;
        return before->second;
    }

    // The real input for `frame` contradicted the prediction: restore the state from before `frame` and re-simulate
    // up to the present with the corrected input.
    bool reconcile(uint64_t frame) {
        auto snap = snapshots_.find(frame);
        if (snap == snapshots_.end()) {
            overdue_ = true;  // pruned: too old to repair
            return false;
        }
        load_(snap->second.data(), snap->second.size());
        uint64_t target = current_;
        current_ = frame - 1;
        // Re-run simulate_to's body up to target with the corrected remote input now in remote_[frame].
        while (current_ < target) {
            ++current_;
            FrameInput local = pick(local_, current_);
            FrameInput remote = remote_for(current_);
            used_[current_] = remote;
            step_(current_, local, remote);
            snapshots_[current_ + 1] = capture();
        }
        prune();
        rollbacks_++;
        return true;
    }

    std::vector<uint8_t> capture() {
        size_t size = 0;
        save_(nullptr, size);
        std::vector<uint8_t> blob(size);
        if (size) save_(blob.data(), size);
        return blob;
    }

    // Keep only the snapshots a rollback could still need (the last `window_` frames plus the present's successor),
    // so memory stays bounded in a long session. The input maps are one small struct per frame and are left alone.
    void prune() {
        if (window_ == 0) return;
        uint64_t keep_from = current_ > window_ ? current_ - window_ + 1 : 1;
        for (auto it = snapshots_.begin(); it != snapshots_.end() && it->first < keep_from;)
            it = snapshots_.erase(it);
    }

    SaveFn save_;
    LoadFn load_;
    StepFn step_;
    uint32_t window_ = 60;
    uint64_t current_ = 0;
    uint64_t rollbacks_ = 0;
    bool overdue_ = false;
    bool initial_ = false;
    std::map<uint64_t, FrameInput> local_;
    std::map<uint64_t, FrameInput> remote_;
    std::map<uint64_t, FrameInput> used_;
    std::map<uint64_t, std::vector<uint8_t>> snapshots_;
};

}  // namespace nx::netplay::rollback