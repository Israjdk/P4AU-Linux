// Rollback framework test (Phase 1, docs/netplay-rollback.md). The engine is driven against a deterministic
// SIMULATED state — no game, no sockets — with network latency injected by delivering each remote input a few frames
// late. It checks the one property rollback must have: with predictions and rollbacks, the engine ends in the same
// state as a simulation that had every input from the start. Also pins the no-latency baseline (no rollbacks) and
// the "input too old for the window" (overdue) guard.
//
//   rollback_test
#include "netplay/rollback.h"

#include <cstdio>
#include <cstring>
#include <random>

using namespace nx::netplay;

static int g_failures = 0;
#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                         \
            g_failures++;                                                                       \
        }                                                                                       \
    } while (0)

// ---- the simulated state -----------------------------------------------------------------------------
// Opaque to the engine: it only ever sees it through save/load/step below. The hash mixes the frame and BOTH
// players' inputs, so a wrong remote prediction changes the state and a rollback has something real to fix.
struct SimState {
    uint32_t acc = 0;
    uint32_t last_frame = 0;
};
static SimState g_state;

static void step(uint64_t frame, const rollback::FrameInput& local, const rollback::FrameInput& remote) {
    uint64_t h = frame * 0x9E3779B97F4A7C15ull;
    h ^= local.buttons;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= remote.buttons;
    h *= 0x94D049BB133111EBull;
    h ^= (uint32_t)local.lx;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= (uint32_t)remote.lx;
    h *= 0x94D049BB133111EBull;
    h ^= (uint32_t)local.ly;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= (uint32_t)remote.ly;
    h *= 0x94D049BB133111EBull;
    g_state.acc = uint32_t(h ^ (h >> 32));
    g_state.last_frame = uint32_t(frame);
}

static void save(uint8_t* out, size_t& size) {
    if (!out) {
        size = sizeof(SimState);
        return;
    }
    std::memcpy(out, &g_state, sizeof(SimState));
}
static void load(const uint8_t* data, size_t size) {
    if (size == sizeof(SimState)) std::memcpy(&g_state, data, sizeof(SimState));
}

// ---- the input sequences ------------------------------------------------------------------------------
constexpr uint64_t kFrames = 200;
static rollback::FrameInput g_local[kFrames + 1];
static rollback::FrameInput g_remote[kFrames + 1];

static void make_inputs() {
    std::mt19937_64 rng(0xC0FFEEull);
    for (uint64_t f = 1; f <= kFrames; f++) {
        g_local[f].buttons = rng() & 0xFFFF;
        g_local[f].lx = int32_t(rng() % 200) - 100;
        g_local[f].ly = int32_t(rng() % 200) - 100;
        // The remote input varies every frame, so a hold-last prediction is usually wrong and rollbacks happen.
        g_remote[f].buttons = rng() & 0xFFFF;
        g_remote[f].lx = int32_t(rng() % 200) - 100;
        g_remote[f].ly = int32_t(rng() % 200) - 100;
    }
}

// The ground truth: simulate every frame with both inputs known from the start (no prediction, no rollback).
static SimState reference() {
    g_state = SimState{};
    for (uint64_t f = 1; f <= kFrames; f++) step(f, g_local[f], g_remote[f]);
    return g_state;
}

// Drive the engine, delivering each remote input `latency` frames after its frame (the network delay). Returns the
// engine's final state.
static SimState run_engine(uint64_t latency, uint32_t window) {
    rollback::Engine engine(save, load, step, window);
    g_state = SimState{};
    for (uint64_t f = 1; f <= kFrames; f++) engine.set_local_input(f, g_local[f]);

    uint64_t delivered = 0;
    for (uint64_t f = 1; f <= kFrames; f++) {
        uint64_t arrived = f > latency ? f - latency : 0;  // remote[g] lands at engine-frame g + latency
        for (uint64_t g = delivered + 1; g <= arrived; g++) engine.set_remote_input(g, g_remote[g]);
        delivered = arrived;
        engine.simulate_to(f);
    }
    // The inputs still in flight when the match ended: deliver them and let the engine settle.
    for (uint64_t g = delivered + 1; g <= kFrames; g++) engine.set_remote_input(g, g_remote[g]);
    engine.simulate_to(kFrames);

    CHECK(!engine.overdue());
    return g_state;
}

int main() {
    make_inputs();
    const SimState ref = reference();

    // No latency: every remote input is known before its frame is simulated, so nothing is ever predicted wrong and
    // there must be no rollback. (Baseline: the engine reduces to a plain deterministic simulation.)
    {
        rollback::Engine engine(save, load, step, 60);
        g_state = SimState{};
        for (uint64_t f = 1; f <= kFrames; f++) {
            engine.set_local_input(f, g_local[f]);
            engine.set_remote_input(f, g_remote[f]);  // arrives exactly when needed
            engine.simulate_to(f);
        }
        CHECK(engine.rollbacks() == 0);
        CHECK(g_state.acc == ref.acc);
        CHECK(g_state.last_frame == ref.last_frame);
    }

    // Latency 5: predictions are wrong often, the engine rolls back and re-simulates, and still converges to the
    // reference state.
    {
        SimState got = run_engine(5, 60);
        CHECK(got.acc == ref.acc);
        CHECK(got.last_frame == ref.last_frame);
        std::printf("rollback: latency 5 converged (acc=%u) after re-simulating\n", got.acc);
    }

    // Heavier latency (12) with a tighter window (30): still converges, still within the window.
    {
        SimState got = run_engine(12, 30);
        CHECK(got.acc == ref.acc);
        CHECK(got.last_frame == ref.last_frame);
    }

    // Overdue guard: with a tiny window, an input that arrives for a frame the window already dropped is reported,
    // not silently misapplied.
    {
        rollback::Engine engine(save, load, step, 2);
        g_state = SimState{};
        for (uint64_t f = 1; f <= 10; f++) {
            engine.set_local_input(f, g_local[f]);
            engine.simulate_to(f);  // no remote inputs yet: everything is predicted
        }
        engine.set_remote_input(1, g_remote[1]);  // frame 1's snapshot is long gone (window 2)
        CHECK(engine.overdue());
    }

    if (g_failures) {
        std::printf("rollback: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("rollback: all checks passed\n");
    return 0;
}