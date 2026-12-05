// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// How the owner of a PS5 session waits, and when it sends the controller. Pure: no device, no clock of its own.
//
// What it is for. A press travels: the interface reads the pad, hands the state to the session's owner, the
// owner hands it to Chiaki, which sends it at once. Until this header the interface read the pad every 8 ms
// and the owner took one state every 4 ms at most, between sleeps of a millisecond: a press waited 6 ms on
// average and up to 12 before it left this PC (tests/unit/PushSessionPaceTests.cpp works it out with the
// real queue), where chiaki-ng's own window (a read every 4 ms, sent at once) makes it wait 2 and 4. The
// picture has the same sleep in its way: a frame that arrived while the owner slept waited for the sleep
// to end.
//
// The rules here:
//  - The pad is read every kPollMs.
//  - A state that waits is sent at the owner's next pass (Pace): nothing is held back to space states out.
//    The queue's own rules (ControllerQueue.h: levels as the newest, edges in order, neutral on silence) are
//    untouched, and with nothing waiting the owner still asks the queue every kIdle100ns, which is how the
//    queue notices that the interface stopped reporting.
//  - The owner does not sleep through an arrival (Doorbell): a picture that arrives and a state that is
//    handed in ring, and the owner's wait ends there. Rings are counted, never kept as a state of the world:
//    a wait ends early once for any number of rings since the wait before it, so the owner can never spin,
//    whatever state the session is in.
#pragma once
#include "veyra/remoteplay/Types.h"
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
namespace veyra::remoteplay::pace {

// How often the interface reads the pad for a PS5, in milliseconds (the Xbox and PC streams' own timers
// read the same pad every 4 ms).
inline constexpr int kPollMs = 4;
// With nothing waiting, how often the owner still asks the queue.
inline constexpr HostTime kIdle100ns = 40000;   // 4 ms

// When the owner takes the next state from the queue.
class Pace {
public:
    // True when the owner should take a state now: one waits, or the idle check is due.
    constexpr bool due(HostTime now, std::size_t waiting) const noexcept { return waiting > 0 || now >= next_; }
    // The owner took a state at `now`.
    constexpr void taken(HostTime now) noexcept { next_ = now + kIdle100ns; }
private:
    HostTime next_ = 0;
};

// The owner's wait between passes.
class Doorbell {
public:
    // Any thread.
    void ring() noexcept {
        try {
            { std::lock_guard lock(mutex_); ++rings_; }
            wake_.notify_one();
        } catch (...) {}   // a ring that could not be given costs one timeout, never the session
    }
    // The owner only. Until rung or `timeout` has passed; true when rung. Rings given since the wait before
    // this one end it at once, all of them together.
    bool wait(std::chrono::microseconds timeout) {
        std::unique_lock lock(mutex_);
        const bool rung = wake_.wait_for(lock, timeout, [&] { return rings_ != heard_; });
        heard_ = rings_;
        return rung;
    }
private:
    std::mutex mutex_;
    std::condition_variable wake_;
    std::uint64_t rings_ = 0, heard_ = 0;
};

} // namespace veyra::remoteplay::pace
