// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// How the owner of a PS5 session waits and when it sends the controller (remoteplay/PushSessionPace.h), with
// the real controller queue. Pure: builds with g++ too.
#include "veyra/remoteplay/ControllerQueue.h"
#include "veyra/remoteplay/PushSessionPace.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>
using namespace veyra::remoteplay;
using pace::Doorbell;
using pace::Pace;

static int failures = 0, checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)

constexpr HostTime kMs = 10000;   // 100 ns units

// The rule the owner had before this header: one state every 4 ms at most, whenever it had come.
struct Before {
    bool due(HostTime now, std::size_t) const { return now >= next; }
    void taken(HostTime now) { next = now + 4 * kMs; }
    HostTime next = 0;
};

static ControllerState pad(std::uint32_t buttons, std::int16_t stick = 0) {
    ControllerState s; s.inputActive = true; s.buttons = buttons; s.leftX = stick; return s;
}

// One press on its way to the console. The pad changes at `press`; the interface reads it every `pollMs`
// (its reads `uiPhase` after a multiple of that) and hands the state to the queue; the owner makes a pass
// every `passUs` (its passes `ownerPhase` after a multiple of that) and, with `rings`, at the moment a state
// is handed in. Returns how long after `press` the owner took a state that holds the press, in 100 ns.
template <class Rule>
static HostTime travel(Rule rule, int pollMs, HostTime passUs, bool rings, HostTime press, HostTime uiPhase, HostTime ownerPhase) {
    ControllerQueue queue;
    const HostTime poll = pollMs * kMs, pass = passUs * 10, end = press + 200 * kMs;
    HostTime nextPoll = uiPhase, nextPass = ownerPhase;
    // From time zero: before the press a released pad is read and sent as usual.
    for (;;) {
        const HostTime now = std::min(nextPoll, nextPass);
        if (now > end) return -1;
        bool rung = false;
        if (now == nextPoll) {
            queue.push(pad(now >= press ? std::uint32_t(ControllerState::Cross) : 0u), now);
            nextPoll += poll; rung = rings;
        }
        if (now == nextPass || rung) {
            if (rule.due(now, queue.pending())) {
                const auto sent = queue.take(now); rule.taken(now);
                if (sent.buttons & ControllerState::Cross) return now - press;
            }
            if (now == nextPass) nextPass += pass;
        }
    }
}

struct Spread { double mean = 0; HostTime worst = 0; int runs = 0; };
template <class Rule>
static Spread sweep(Rule rule, int pollMs, HostTime passUs, bool rings) {
    Spread out; double sum = 0;
    // Every combination of where the press falls between two reads and where the owner's passes fall.
    for (HostTime press = 100 * kMs; press < 108 * kMs; press += kMs / 4)
        for (HostTime uiPhase = 0; uiPhase < pollMs * kMs; uiPhase += kMs / 2)
            for (HostTime ownerPhase = 0; ownerPhase < passUs * 10; ownerPhase += kMs / 4) {
                const auto t = travel(rule, pollMs, passUs, rings, press, uiPhase, ownerPhase);
                CHECK(t >= 0);
                sum += double(t); out.worst = std::max(out.worst, t); ++out.runs;
            }
    out.mean = sum / out.runs;
    return out;
}

int main() {
    // The rule itself.
    {
        Pace p;
        CHECK(p.due(0, 0));                       // a new session asks at once
        p.taken(100 * kMs);
        CHECK(!p.due(100 * kMs, 0) && !p.due(103 * kMs, 0) && !p.due(104 * kMs - 1, 0));
        CHECK(p.due(104 * kMs, 0));               // the idle check, every 4 ms
        CHECK(p.due(100 * kMs, 1) && p.due(100 * kMs + 1, 3));   // a state that waits never waits for it
        static_assert(pace::kIdle100ns == 4 * kMs && pace::kPollMs == 4);
        // The idle check has to come well inside the queue's own patience, or a pad that is held still would
        // be answered with a released one.
        static_assert(pace::kIdle100ns * 10 <= ControllerQueue::kFresh100ns);
        static_assert(pace::kPollMs * kMs * 10 <= ControllerQueue::kFresh100ns);
    }

    // A press on its way to the console, before and now. The owner's pass every 1.5 ms is what a sleep of
    // one millisecond gives on Windows with the timer raised.
    {
        const auto before = sweep(Before{}, 8, 1500, false);
        const auto now = sweep(Pace{}, pace::kPollMs, 1500, true);
        std::printf("press to sent, before: mean %.2f ms, worst %.2f ms (%d runs)\n", before.mean / kMs, double(before.worst) / kMs, before.runs);
        std::printf("press to sent, now:    mean %.2f ms, worst %.2f ms (%d runs)\n", now.mean / kMs, double(now.worst) / kMs, now.runs);
        // Before: up to 8 ms until the pad is read, then up to 4 ms and a pass until the owner takes it.
        CHECK(before.worst > 11 * kMs && before.mean > 5.5 * kMs);
        // Now: the read is the whole wait. Nothing is added after it.
        CHECK(now.worst <= pace::kPollMs * kMs);
        CHECK(now.mean <= 2.2 * kMs);
        // Without the bell (a ring that could not be given), a state waits one pass at most on top.
        const auto unrung = sweep(Pace{}, pace::kPollMs, 1500, false);
        CHECK(unrung.worst <= pace::kPollMs * kMs + 1500 * 10);
        // The new rule with the old reads is still never slower than the old rule.
        const auto slowReads = sweep(Pace{}, 8, 1500, false);
        CHECK(slowReads.worst <= before.worst && slowReads.mean < before.mean);
    }

    // What the queue promises is untouched. Presses and releases reach the console in the order they
    // happened, one a pass, also when the owner was away while they came.
    {
        ControllerQueue queue; Pace p;
        HostTime now = 50 * kMs;
        queue.push(pad(0), now);
        CHECK(p.due(now, queue.pending())); CHECK(queue.take(now).buttons == 0); p.taken(now);
        // The owner stalls for 12 ms (a decode); the pad is read three times meanwhile.
        queue.push(pad(ControllerState::Cross), now + 4 * kMs);
        queue.push(pad(0), now + 8 * kMs);
        queue.push(pad(ControllerState::Square), now + 12 * kMs);
        CHECK(queue.pending() == 3);
        std::vector<std::uint32_t> sent;
        for (HostTime t = now + 12 * kMs; queue.pending(); t += kMs / 2) {   // passes half a millisecond apart
            CHECK(p.due(t, queue.pending()));
            sent.push_back(queue.take(t).buttons); p.taken(t);
        }
        CHECK(sent.size() == 3 && sent[0] == ControllerState::Cross && sent[1] == 0 && sent[2] == ControllerState::Square);
        // With the old rule the last of them left 8 ms after the first; now a millisecond.
        CHECK(!p.due(now + 13 * kMs + 1, 0));
    }

    // Levels still do not queue: a stick that moves while the owner is away arrives as its newest value.
    {
        ControllerQueue queue; Pace p;
        for (int i = 1; i <= 5; ++i) queue.push(pad(0, std::int16_t(i * 100)), i * 4 * kMs);
        CHECK(queue.pending() == 1);
        CHECK(p.due(20 * kMs, queue.pending()));
        CHECK(queue.take(20 * kMs).leftX == 500);
    }

    // The interface stops reporting (the timer ended, the window went away): the owner still asks at the idle
    // cadence, so the queue's silence rule lets go of a held button once its patience has passed.
    {
        ControllerQueue queue; Pace p;
        queue.push(pad(ControllerState::R1), 10 * kMs);
        CHECK(queue.take(10 * kMs).buttons == ControllerState::R1); p.taken(10 * kMs);
        HostTime released = -1; int asks = 0;
        for (HostTime t = 10 * kMs; t < 200 * kMs; t += kMs) {   // a pass a millisecond, nothing handed in
            if (!p.due(t, queue.pending())) continue;
            ++asks;
            const auto s = queue.take(t); p.taken(t);
            if (s.buttons == 0 && released < 0) released = t;
        }
        CHECK(released > 110 * kMs && released <= 110 * kMs + pace::kIdle100ns);
        CHECK(asks >= 45 && asks <= 49);   // every 4 ms, not every pass
    }

    // The bell. A wait with no ring lasts its time. (The lower bounds here are half the time asked for: an
    // operating system's timeout may end a clock tick early, and this is about waiting at all, not about ticks.)
    {
        Doorbell bell;
        const auto start = std::chrono::steady_clock::now();
        CHECK(!bell.wait(std::chrono::milliseconds(120)));
        CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(60));
    }
    // A ring given before the wait ends it at once, and only once, however many there were.
    {
        Doorbell bell;
        for (int i = 0; i < 1000; ++i) bell.ring();
        auto start = std::chrono::steady_clock::now();
        CHECK(bell.wait(std::chrono::seconds(5)));
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
        start = std::chrono::steady_clock::now();
        CHECK(!bell.wait(std::chrono::milliseconds(120)));
        CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(60));
    }
    // A ring from another thread ends a wait that is under way.
    {
        Doorbell bell;
        std::thread ringer([&] { std::this_thread::sleep_for(std::chrono::milliseconds(40)); bell.ring(); });
        const auto start = std::chrono::steady_clock::now();
        CHECK(bell.wait(std::chrono::seconds(10)));
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(5));
        ringer.join();
    }
    // The owner can never spin: with rings coming from two threads as fast as they can, a wait ends early no
    // more often than rings were given, and once they stop, one wait at most ends early.
    {
        Doorbell bell;
        std::atomic<bool> stop{false};
        std::atomic<std::uint64_t> rings{0};
        const auto ringer = [&] { while (!stop.load()) { bell.ring(); ++rings; std::this_thread::yield(); } };
        std::thread a(ringer), b(ringer);
        std::uint64_t early = 0, waits = 0;
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        while (std::chrono::steady_clock::now() < until) { early += bell.wait(std::chrono::milliseconds(1)); ++waits; }
        stop.store(true); a.join(); b.join();
        CHECK(early >= 1 && early <= rings.load());
        CHECK(waits >= early);
        int after = 0;
        for (int i = 0; i < 5; ++i) after += bell.wait(std::chrono::milliseconds(5));
        CHECK(after <= 1);
    }

    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
