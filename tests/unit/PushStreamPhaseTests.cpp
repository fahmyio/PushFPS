// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// A PS5 stream with the capture card's learned frame generation wait (engine/PushStreamPhase.h): the switch,
// its two rules, and what the engine's own phase class (LivePairLatency.h) then makes of a stream's pairs.
// Pure: builds with g++ too.
#include "veyra/engine/LivePairLatency.h"
#include "veyra/engine/PushStreamPhase.h"
#include <algorithm>
#include <cstdio>
using namespace veyra::engine;

static int failures = 0, checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)

constexpr int64_t kMs = 10000;   // 100 ns units

// A deterministic generator: the test says the same thing on every machine.
static unsigned long long seed = 0x9E3779B97F4A7C15ull;
static double unit() { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return double((seed >> 33) % 100000) / 100000.0; }

// What the engine does with a stream's pairs once the switch is on, as EngineController.cpp does it: before a
// pair it asks the class for the phase, after the pair it tells the class what the pair needed. A pair needs
// the time its first in-between frame took to be ready after the anchor (`readyMs`, with `jitterMs` of spread)
// plus that frame's distance from the real frame that ends the pair. Returns the phase after `seconds`.
struct Run { double settledMs = 0, worstNeedMs = 0, legacyMs = 0, afterOneSecondMs = 0; bool everBelowNeed = false, everAboveLimit = false; };
static Run play(double fps, unsigned multiplier, double baseMs, double readyMs, double jitterMs, double allowanceMs, double seconds = 6) {
    LivePairLatency phase;
    const int64_t interval = int64_t(10000000.0 / fps);
    const int64_t legacy = interval + int64_t(baseMs * kMs);            // one game frame and the processing time
    const int64_t allowance = int64_t(allowanceMs * kMs);
    Run out; out.legacyMs = double(legacy) / kMs;
    int64_t now = 50000000, selected = 0;
    for (int pair = 0; pair < int(seconds * fps); ++pair, now += interval) {
        selected = phase.select(now, legacy, interval, multiplier, allowance);
        const int64_t ready = int64_t((readyMs + (unit() - 0.5) * 2 * jitterMs) * kMs);
        const int64_t need = ready + interval * int64_t(multiplier - 1) / int64_t(multiplier);
        out.worstNeedMs = std::max(out.worstNeedMs, double(need) / kMs);
        if (selected > legacy + allowance) out.everAboveLimit = true;
        // Once it has settled, the phase must cover what the pairs need (the class aims at 95 of 100 and
        // adds half a millisecond; the engine's deadline margin and admission floor take the rest).
        if (pair > int(2 * fps) && selected + kMs / 2 < need && need <= legacy + allowance) out.everBelowNeed = true;
        phase.observe(now + ready, need);
        if (pair == int(fps)) out.afterOneSecondMs = double(selected) / kMs;
    }
    out.settledMs = double(selected) / kMs;
    return out;
}

int main() {
    // The switch: off until asked for.
    CHECK(!pushStreamPhase());
    setPushStreamPhase(true); CHECK(pushStreamPhase());
    setPushStreamPhase(false); CHECK(!pushStreamPhase());

    // Only a PS5 stream, and only when asked: a capture card, a file, a PC or Xbox stream are never touched by it.
    static_assert(pushStreamPhaseFor(true, true));
    static_assert(!pushStreamPhaseFor(true, false) && !pushStreamPhaseFor(false, true) && !pushStreamPhaseFor(false, false));

    // Readiness is counted from the moment the pair is anchored on. Off: the arrival, as it always was.
    static_assert(pushPhaseAnchor(false, 2000, 1000) == 1000);
    static_assert(pushPhaseAnchor(true, 2000, 1000) == 2000);
    static_assert(pushPhaseAnchor(true, 0, 1000) == 1000);    // a picture without a decode time falls back to its arrival
    static_assert(pushPhaseAnchor(false, 0, 1000) == 1000);

    // A 30 FPS game at 2X on a card that has the picture ready 6.5 ms after it was decoded (3 ms of it the
    // picture's own processing). The fixed wait was 33.3 + 3 ms; the learned one is half a game frame, the
    // 6.5 ms and the class's margin.
    {
        const auto r = play(30, 2, 3.0, 6.5, 0.3, 0);
        std::printf("30 FPS 2X: fixed %.1f ms, learned %.1f ms (needs up to %.1f)\n", r.legacyMs, r.settledMs, r.worstNeedMs);
        CHECK(r.legacyMs > 36.0 && r.legacyMs < 36.6);
        CHECK(r.settledMs < r.legacyMs - 11.0);              // about 12 ms sooner
        CHECK(r.settledMs >= r.worstNeedMs - 0.35);          // and not below what its pairs need (95 of 100)
        CHECK(r.settledMs <= r.worstNeedMs + 0.6);           // nor more than the margin above it
        CHECK(!r.everBelowNeed && !r.everAboveLimit);
        CHECK(r.afterOneSecondMs < r.legacyMs - 11.0);       // it is there within the first second
    }
    // The same card with a 60 FPS game at 2X: 16.7 + 3 fixed, 8.3 + 6.5 and the margin learned.
    {
        const auto r = play(60, 2, 3.0, 6.5, 0.3, 0);
        std::printf("60 FPS 2X: fixed %.1f ms, learned %.1f ms\n", r.legacyMs, r.settledMs);
        CHECK(r.settledMs < r.legacyMs - 3.5 && r.settledMs > r.legacyMs - 5.5);
        CHECK(!r.everBelowNeed && !r.everAboveLimit);
    }
    // 30 FPS at 4X: three quarters of a game frame have to pass anyway, so less is won.
    {
        const auto r = play(30, 4, 3.0, 6.5, 0.3, 0);
        std::printf("30 FPS 4X: fixed %.1f ms, learned %.1f ms\n", r.legacyMs, r.settledMs);
        CHECK(r.settledMs < r.legacyMs - 3.5 && r.settledMs > r.legacyMs - 5.5);
        CHECK(!r.everBelowNeed && !r.everAboveLimit);
    }
    // A card whose in-between frame takes longer than the part of the game frame the fixed wait left for it
    // (23 ms ready at 30 FPS 2X: 16.7 + 23 is more than 33.3 + 3). With the fixed wait those frames were late.
    // The learned wait may go past the fixed one by the allowance the engine's budget gives (the time one
    // in-between frame takes, here 20 ms), and does: the frames are on time, for a longer wait.
    {
        const auto r = play(30, 2, 3.0, 23.0, 0.3, 20.0);
        std::printf("30 FPS 2X, slow card: fixed %.1f ms, learned %.1f ms (needs up to %.1f)\n", r.legacyMs, r.settledMs, r.worstNeedMs);
        CHECK(r.settledMs > r.legacyMs && r.settledMs >= r.worstNeedMs - 0.35);
        CHECK(!r.everBelowNeed && !r.everAboveLimit);
    }
    // Without that allowance the learned wait never passes the fixed one: at worst the stream is where it was.
    {
        const auto r = play(30, 2, 3.0, 23.0, 0.3, 0);
        CHECK(r.settledMs <= r.legacyMs + 0.001 && r.settledMs >= r.legacyMs - 0.001);
        CHECK(!r.everAboveLimit);
    }
    // No frame generation (a multiplier of 1): the class hands back the fixed wait untouched.
    {
        LivePairLatency phase;
        CHECK(phase.select(50000000, 363333, 333333, 1) == 363333);
    }

    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
