// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// A PS5 stream with the capture card's learned frame generation wait. Pure: the switch and two small rules.
//
// What it is for. To make the frames in between, frame generation has to hold a real frame until the next
// one is there. For a capture card the engine learns how long that hold has to be (LivePairLatency.h): the
// time the in-between frames really take to be ready, half a millisecond on top, and at most a millisecond
// of margin (LiveDeadlineMargin). For a PS5 stream it never learned anything: the hold was one whole game
// frame and the picture's processing time, whatever the graphics card needed. With frame generation at N
// times, the learned hold is shorter by about a game frame divided by N, less the time one in-between
// frame takes to make: at 30 FPS and 2X about 17 ms less that time, at 60 FPS and 2X about 8 ms less it.
// Where the card needs longer than that, the learned hold is the longer one and the frames are on time
// where they were late.
//
// With the switch on, a PS5 stream is given everything a capture card's pairs have: the learned phase, its
// margin, the admission floor (a pair that would miss its own deadline gets the phase it needs) and the
// rejection hold (after a second of rejected pairs the real frames go out when ready). The engine's thread
// is also woken the way a capture card wakes it: by a decoded picture that waits to be read and by a frame
// the graphics card has finished, where it looked once a timer slice (up to a millisecond each). What the
// stream is not given is the capture card's smoothed anchor: its pairs stay anchored on the moment each
// picture was decoded, as they always were, so the network's jitter reaches the screen exactly as before.
//
// OFF unless switched on (preference `pushStreamPhase`), and off for a run started with --safe-mode: with
// it off the engine takes the statements it always took. Read once, when a session starts.
#pragma once
#include <atomic>
#include <cstdint>
namespace veyra::engine {
namespace detail { inline std::atomic<bool> pushStreamPhaseWanted{false}; }
// Process wide; any thread.
inline void setPushStreamPhase(bool on) noexcept { detail::pushStreamPhaseWanted.store(on, std::memory_order_relaxed); }
inline bool pushStreamPhase() noexcept { return detail::pushStreamPhaseWanted.load(std::memory_order_relaxed); }

// Whether a session's pairs take the learned phase because of this switch: a PS5 stream, and only when asked.
constexpr bool pushStreamPhaseFor(bool ps5Stream, bool wanted) noexcept { return ps5Stream && wanted; }

// The moment a pair's readiness is measured from. The learned phase is added to the moment the pair is
// anchored on, so readiness has to be counted from that same moment: for a stream the picture's decoding
// (decodedReady), for everything else the arrival it always was. Counted from a stream's arrival, the time
// the decoder took would be learned as part of the hold and waited for a second time.
constexpr std::int64_t pushPhaseAnchor(bool streamPhase, std::int64_t decodedReady, std::int64_t arrival) noexcept {
    return streamPhase && decodedReady > 0 ? decodedReady : arrival;
}
} // namespace veyra::engine
