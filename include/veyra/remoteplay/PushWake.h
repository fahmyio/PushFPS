// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// PushFPS: connecting to a PS5 that is in rest mode, still starting, or asking for its sign-in PIN.
//
// Why (users' reports, 2 December 2026: "the handshake for waking up the PS5 from rest mode is so bad", errors
// 2002 and 2012, and a sign-in PIN that "does not work" while another Remote Play client on the same console
// does): until now Connect started a session at once, whatever the console was doing.
//   - A console in rest mode does not answer the session port: the one attempt ran into its five second
//     connection timeout and ended in error 2002, with no second try (a session that never showed a picture got
//     none). Wake was a separate button that sent a single packet and left the waiting to the user, and a
//     Connect pressed before the console had finished starting failed the same way.
//   - A console whose user has a sign-in PIN asks for it after it wakes. The PIN could only be typed after the
//     console had asked, in a field at the bottom of a dialog that Connect had just closed, and the session was
//     given up 30 seconds after it began however far it had come: a PIN accepted later than that connected and
//     was ended in the same instant (remoteplay/StreamRecovery.h, fixed there).
//
// The rules here, all pure (no socket, no clock, no Chiaki):
//   Plan      what to send to the console's discovery port before a session is started: search; a console that
//             says it is in rest mode is woken (the wake repeated while it still says so) and waited for until
//             it says it is ready; a console that says it is ready is connected to at once; one that says
//             nothing gets a single wake in the dark and the session is tried as before.
//   Startup   a connection the user started that ended before the console connected is tried again for a
//             bounded time when what ended it is what a console that is still starting (or just going to rest)
//             says. An answer waiting cannot change (a pairing the console no longer knows) is not retried.
//   PinDesk   a sign-in PIN typed before the console asks is kept and sent when it asks; it is sent once and
//             never again, so a wrong PIN is not repeated at the console; the console refusing it is told apart
//             from the console asking for the first time.
// Used by src/remoteplay/PushConsoleWake.cpp (the sockets) and src/source/RemotePlaySessionSource.cpp.
// Tested with g++ (tests/unit/PushWakeTests.cpp) and against a console simulated on loopback
// (tests/remoteplay/wake/WakeWireTests.cpp).
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace veyra::remoteplay::wake {

// Chiaki's quit reasons (chiaki/session.h) by number, so that this header needs nothing of Chiaki's.
// ChiakiBackend.cpp holds the static_asserts that keep the two in step.
inline constexpr int kQuitNone = 0;
inline constexpr int kQuitStopped = 1;
inline constexpr int kQuitSessionRequestUnknown = 2;   // no answer on the session port, or an answer nobody knows
inline constexpr int kQuitSessionRequestRefused = 3;   // the session port is closed
inline constexpr int kQuitInUse = 4;                   // the console still holds a session (PushRetryWait.h)
inline constexpr int kQuitCrash = 5;
inline constexpr int kQuitVersionMismatch = 6;
inline constexpr int kQuitCtrlUnknown = 7;
inline constexpr int kQuitCtrlConnectFailed = 8;
inline constexpr int kQuitCtrlRefused = 9;
inline constexpr int kQuitStreamUnknown = 10;
inline constexpr int kQuitRemoteDisconnected = 11;
inline constexpr int kQuitRemoteShutdown = 12;         // "Server shutting down": the console is going to rest
inline constexpr int kQuitPsnRegistFailed = 13;

// The console's own answers to a session request (RP-Application-Reason) that waiting does not change.
inline constexpr std::uint32_t kReasonRegistFailed = 0x80108b09u;
inline constexpr std::uint32_t kReasonInvalidPsnId = 0x80108b02u;
inline constexpr std::uint32_t kReasonVersion = 0x80108b11u;

// ---------------------------------------------------------------------------------------------------------
// Before the session: is the console awake?

// What an answer to a search says. No answer is not a call.
enum class Seen : std::uint8_t { Ready, Standby };

// Milliseconds.
struct Timing {
    std::int64_t searchEveryMs = 400;    // one search this often until the console is ready
    std::int64_t wakeEveryMs = 2000;     // the wake is repeated this often while the console still says rest mode
    std::int64_t silentMs = 1600;        // nothing answered for this long: go on without knowing
    std::int64_t wakeBudgetMs = 45000;   // from "rest mode" to "ready"; past it the console did not wake
};

class Plan {
public:
    enum class Step : std::uint8_t { Wait, Search, Wake, Connect, GiveUp };
    // Awake: it said ready. Woken: it said rest mode, then ready. Unanswered: it said nothing.
    // StillAsleep: it said rest mode and never came out of it.
    enum class Outcome : std::uint8_t { Pending, Awake, Woken, Unanswered, StillAsleep };

    constexpr Plan() noexcept = default;
    explicit constexpr Plan(Timing timing) noexcept : t_(timing) {}

    constexpr void begin(std::int64_t now) noexcept {
        const Timing kept = t_;
        *this = Plan(kept);
        begun_ = now;
    }
    // An answer from the console's own address.
    constexpr void seen(Seen what, std::int64_t now) noexcept {
        if (outcome_ != Outcome::Pending) return;
        if (what == Seen::Ready) { ready_ = true; return; }
        if (!asleep_) { asleep_ = true; asleepSince_ = now; }
    }
    // What to do now. Search and Wake mean "send one"; Wait means "nothing for the moment".
    constexpr Step next(std::int64_t now) noexcept {
        if (outcome_ != Outcome::Pending) return outcome_ == Outcome::StillAsleep ? Step::GiveUp : Step::Connect;
        if (ready_) { outcome_ = asleep_ ? Outcome::Woken : Outcome::Awake; return Step::Connect; }
        if (asleep_) {
            if (now - asleepSince_ >= t_.wakeBudgetMs) { outcome_ = Outcome::StillAsleep; return Step::GiveUp; }
            if (!wakeSent_ || now - lastWake_ >= t_.wakeEveryMs) return wakeNow(now);
        } else if (now - begun_ >= t_.silentMs) {
            // One wake in the dark: a console whose answers do not reach this PC may still hear it.
            if (!wakeSent_) return wakeNow(now);
            outcome_ = Outcome::Unanswered;
            return Step::Connect;
        }
        if (!searchSent_ || now - lastSearch_ >= t_.searchEveryMs) {
            searchSent_ = true; lastSearch_ = now; ++searches_;
            return Step::Search;
        }
        return Step::Wait;
    }
    constexpr Outcome outcome() const noexcept { return outcome_; }
    // It said it is in rest mode and has not said ready since: this is the wait the user is told about.
    constexpr bool waking() const noexcept { return asleep_ && outcome_ == Outcome::Pending; }
    constexpr unsigned wakes() const noexcept { return wakes_; }
    constexpr unsigned searches() const noexcept { return searches_; }

private:
    constexpr Step wakeNow(std::int64_t now) noexcept {
        wakeSent_ = true; lastWake_ = now; ++wakes_;
        return Step::Wake;
    }
    Timing t_{};
    std::int64_t begun_ = 0, asleepSince_ = 0, lastWake_ = 0, lastSearch_ = 0;
    unsigned wakes_ = 0, searches_ = 0;
    bool ready_ = false, asleep_ = false, wakeSent_ = false, searchSent_ = false;
    Outcome outcome_ = Outcome::Pending;
};

// ---------------------------------------------------------------------------------------------------------
// A session that ended before the console connected.

// What a console that is still starting, or on its way into rest mode, makes a session end with. The console's
// own "no" to the pairing or the protocol version is not among them: asking again gets the same answer.
constexpr bool notUpYet(int quitReason, std::uint32_t applicationReason = 0) noexcept {
    if (applicationReason == kReasonRegistFailed || applicationReason == kReasonInvalidPsnId || applicationReason == kReasonVersion)
        return false;
    switch (quitReason) {
    case kQuitSessionRequestUnknown:
    case kQuitSessionRequestRefused:
    case kQuitCrash:
    case kQuitCtrlUnknown:
    case kQuitCtrlConnectFailed:
    case kQuitCtrlRefused:
    case kQuitStreamUnknown:
    case kQuitRemoteDisconnected:
    case kQuitRemoteShutdown:
        return true;
    default:
        return false;
    }
}

class Startup {
public:
    struct Limits {
        std::int64_t windowMs = 30000;   // tried again until this long after the first attempt (or after the wake)
        std::int64_t waitMs = 2000;      // between two attempts
        unsigned maxTries = 8;           // attempts in all, the first included
    };
    constexpr Startup() noexcept = default;
    explicit constexpr Startup(Limits limits) noexcept : l_(limits) {}

    // The first attempt of a connection the user started begins now.
    constexpr void begin(std::int64_t now) noexcept { open_ = true; since_ = now; tries_ = 1; }
    // The console has just come out of rest mode: it gets the whole window from here.
    constexpr void woke(std::int64_t now) noexcept { if (open_) since_ = now; }
    // The console connected: what follows is the stream's own recovery (StreamRecovery.h), never this.
    constexpr void over() noexcept { open_ = false; }
    constexpr bool open() const noexcept { return open_; }
    constexpr unsigned tries() const noexcept { return tries_; }
    constexpr std::int64_t waitMs() const noexcept { return l_.waitMs; }

    // An attempt ended before the console connected. True: wait waitMs() and try again.
    constexpr bool again(std::int64_t now, int quitReason, std::uint32_t applicationReason = 0) noexcept {
        if (!open_ || !notUpYet(quitReason, applicationReason)) return false;
        if (tries_ >= l_.maxTries || now - since_ >= l_.windowMs) return false;
        ++tries_;
        return true;
    }

private:
    Limits l_{};
    std::int64_t since_ = 0;
    unsigned tries_ = 0;
    bool open_ = false;
};

// Why a connection ended, for the sentence the user reads. Other: the sentences there always were.
enum class Why : std::uint8_t { Other, NoAnswer, WentToRest, StillAsleep };

// connected: the console had connected in this run (a picture may or may not have followed).
constexpr Why why(int quitReason, std::uint32_t applicationReason, bool connected) noexcept {
    if (quitReason == kQuitRemoteShutdown) return Why::WentToRest;
    if (!connected && applicationReason == 0 &&
        (quitReason == kQuitSessionRequestUnknown || quitReason == kQuitSessionRequestRefused)) return Why::NoAnswer;
    return Why::Other;
}

// ---------------------------------------------------------------------------------------------------------
// The sign-in PIN.

// 1 to 8 digits: what the console's sign-in PIN can be (it is 4 on a PS5; Chiaki takes up to 8).
constexpr bool validPin(std::string_view pin) noexcept {
    if (pin.empty() || pin.size() > 8) return false;
    for (const char c : pin) if (c < '0' || c > '9') return false;
    return true;
}

inline void wipe(std::string& text) noexcept {
    volatile char* p = text.data();
    for (std::size_t i = 0; i < text.size(); ++i) p[i] = 0;
    text.clear();
}

class PinDesk {
public:
    PinDesk() = default;
    PinDesk(const PinDesk&) = delete;
    PinDesk& operator=(const PinDesk&) = delete;
    ~PinDesk() { wipe(held_); }

    // The user typed a PIN, whether or not the console has asked yet. A newer one replaces an unsent one.
    void typed(std::string pin) {
        wipe(held_);
        held_ = std::move(pin);
        wrong_ = false;
    }
    // A new session starts (a first attempt or a retry): its counts start at zero again. A PIN that was typed
    // and not sent yet stays for it.
    void sessionBegan() noexcept { answered_ = 0; rejectedSeen_ = 0; asking_ = false; }
    // Every pass, with the session's counts: how often the console has asked, and how many of those times it
    // said the PIN before was wrong. Returns the PIN to send now, or nothing. A PIN is handed out once.
    std::string step(std::uint64_t requests, std::uint64_t rejected) {
        if (rejected > rejectedSeen_) {
            rejectedSeen_ = rejected;
            // The refusal is about the PIN that was sent, not about one typed since.
            if (held_.empty()) wrong_ = true;
        }
        if (requests <= answered_) return {};
        if (held_.empty()) { asking_ = true; return {}; }
        answered_ = requests;
        asking_ = false;
        return std::exchange(held_, std::string{});
    }
    // The console waits for a PIN and none has been typed: ask the user.
    bool asking() const noexcept { return asking_; }
    // The console refused the PIN that was sent, and no other has been typed since.
    bool wrong() const noexcept { return wrong_; }
    // A PIN is kept for when the console asks.
    bool holding() const noexcept { return !held_.empty(); }
    void clear() noexcept { wipe(held_); asking_ = false; wrong_ = false; }

private:
    std::string held_;
    std::uint64_t answered_ = 0, rejectedSeen_ = 0;
    bool asking_ = false, wrong_ = false;
};

}  // namespace veyra::remoteplay::wake
