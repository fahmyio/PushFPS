// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// PushFPS: the rules for a PS5 that is in rest mode, still starting, or asking for its sign-in PIN
// (remoteplay/PushWake.h), and the PIN's deadline in remoteplay/StreamRecovery.h. Pure; builds with g++.
#include "veyra/remoteplay/PushWake.h"
#include "veyra/remoteplay/StreamRecovery.h"

#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <vector>

using namespace veyra::remoteplay;
using namespace veyra::remoteplay::wake;

static int failures = 0, checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)

using Step = Plan::Step;
using Outcome = Plan::Outcome;

// Runs a plan against a console described by what it answers at a given time (-1: nothing, 0: ready,
// 1: rest mode) and returns what was sent when. One pass a millisecond, as the socket's loop is at least.
struct Sent { std::vector<std::int64_t> searches, wakes; std::int64_t ended = -1; Step last = Step::Wait; };
template <class Console>
static Sent run(Plan& plan, Console answers, std::int64_t until, std::int64_t answerDelayMs = 5) {
    Sent sent;
    plan.begin(0);
    std::vector<std::int64_t> due;   // when the answers to the searches sent so far arrive
    for (std::int64_t now = 0; now <= until; ++now) {
        for (auto it = due.begin(); it != due.end();) {
            if (*it > now) { ++it; continue; }
            const int says = answers(now, sent);
            if (says == 0) plan.seen(Seen::Ready, now);
            if (says == 1) plan.seen(Seen::Standby, now);
            it = due.erase(it);
        }
        const auto step = plan.next(now);
        sent.last = step;
        if (step == Step::Search) { sent.searches.push_back(now); due.push_back(now + answerDelayMs); }
        if (step == Step::Wake) sent.wakes.push_back(now);
        if (step == Step::Connect || step == Step::GiveUp) { sent.ended = now; break; }
    }
    return sent;
}

static void planTests() {
    // A console that runs: one search, its answer, and the session is started. Nothing is woken.
    {
        Plan plan;
        const auto sent = run(plan, [](std::int64_t, const Sent&) { return 0; }, 10000);
        CHECK(sent.last == Step::Connect && plan.outcome() == Outcome::Awake);
        CHECK(sent.searches.size() == 1 && sent.searches.front() == 0);
        CHECK(sent.wakes.empty());
        CHECK(sent.ended == 5);   // the moment the answer came
        CHECK(!plan.waking());
    }
    // A console in rest mode that starts 18 s after the wake it hears: woken at once, the wake repeated while
    // it still says rest mode, the session started when it says ready, and never before.
    {
        Plan plan;
        std::int64_t firstWake = -1;
        const auto sent = run(plan, [&](std::int64_t now, const Sent& s) {
            if (s.wakes.empty()) return 1;
            if (firstWake < 0) firstWake = s.wakes.front();
            if (now < firstWake + 3000) return 1;      // still says rest mode for a moment
            if (now < firstWake + 18000) return -1;    // starting: says nothing
            return 0;
        }, 60000);
        CHECK(sent.last == Step::Connect && plan.outcome() == Outcome::Woken);
        CHECK(!sent.wakes.empty() && sent.wakes.front() == 5);            // with the first "rest mode"
        CHECK(sent.ended >= 18000 && sent.ended <= 18000 + 400 + 10);     // with the first "ready": one search interval at most
        CHECK(sent.wakes.size() >= 9 && sent.wakes.size() <= 10);         // every 2 s for 18 s
        for (std::size_t i = 1; i < sent.wakes.size(); ++i) CHECK(sent.wakes[i] - sent.wakes[i - 1] >= 2000);
        for (std::size_t i = 1; i < sent.searches.size(); ++i) CHECK(sent.searches[i] - sent.searches[i - 1] >= 400);
    }
    // The wait the user is told about begins with "rest mode" and ends with the outcome.
    {
        Plan plan;
        plan.begin(0);
        CHECK(!plan.waking());
        CHECK(plan.next(0) == Step::Search);
        plan.seen(Seen::Standby, 10);
        CHECK(plan.waking());
        CHECK(plan.next(10) == Step::Wake);
        CHECK(plan.next(11) == Step::Wait);
        plan.seen(Seen::Ready, 500);
        CHECK(plan.next(500) == Step::Connect);
        CHECK(!plan.waking() && plan.outcome() == Outcome::Woken);
        // Decided is decided: a late "rest mode" changes nothing, and Connect is all it says.
        plan.seen(Seen::Standby, 600);
        CHECK(plan.next(600) == Step::Connect && plan.outcome() == Outcome::Woken);
    }
    // A console that stays in rest mode whatever it is sent: given up after the budget, not before.
    {
        Plan plan;
        const auto sent = run(plan, [](std::int64_t, const Sent&) { return 1; }, 120000);
        CHECK(sent.last == Step::GiveUp && plan.outcome() == Outcome::StillAsleep);
        CHECK(sent.ended >= 45000 && sent.ended <= 45010);
        CHECK(sent.wakes.size() >= 22 && sent.wakes.size() <= 23);
        CHECK(plan.next(sent.ended + 1) == Step::GiveUp);
    }
    // An address that says nothing: four searches, one wake in the dark, and the session is tried as before
    // after 1.6 s (and a few milliseconds).
    {
        Plan plan;
        const auto sent = run(plan, [](std::int64_t, const Sent&) { return -1; }, 10000);
        CHECK(sent.last == Step::Connect && plan.outcome() == Outcome::Unanswered);
        CHECK(sent.searches.size() == 4);
        CHECK(sent.wakes.size() == 1 && sent.wakes.front() == 1600);
        CHECK(sent.ended >= 1600 && sent.ended <= 1602);
    }
    // An answer that comes late, while nothing had been heard: it is still acted on (here: the first three
    // searches are lost and the fourth is answered with "rest mode").
    {
        Plan plan;
        const auto sent = run(plan, [](std::int64_t now, const Sent& s) { return now < 1000 ? -1 : s.wakes.size() < 2 ? 1 : 0; }, 20000);
        CHECK(plan.outcome() == Outcome::Woken);
        CHECK(sent.wakes.size() == 2);
    }
    // begin() starts over with the same timing.
    {
        Timing quick;
        quick.searchEveryMs = 10; quick.wakeEveryMs = 20; quick.silentMs = 50; quick.wakeBudgetMs = 100;
        Plan plan(quick);
        auto sent = run(plan, [](std::int64_t, const Sent&) { return 1; }, 1000);
        CHECK(plan.outcome() == Outcome::StillAsleep && sent.ended >= 100 && sent.ended <= 106);
        sent = run(plan, [](std::int64_t, const Sent&) { return 0; }, 1000);
        CHECK(plan.outcome() == Outcome::Awake && sent.wakes.empty());
    }
    static_assert(Plan().outcome() == Outcome::Pending);
}

static void startupTests() {
    // What a console that is still starting, or going to rest, ends a session with.
    for (int quit : {kQuitSessionRequestUnknown, kQuitSessionRequestRefused, kQuitCrash, kQuitCtrlUnknown, kQuitCtrlConnectFailed,
                     kQuitCtrlRefused, kQuitStreamUnknown, kQuitRemoteDisconnected, kQuitRemoteShutdown})
        CHECK(notUpYet(quit));
    // Not these: nothing happened, the user stopped it, the console is busy (its own, longer waits:
    // PushRetryWait.h), the versions do not match, the PSN registration failed.
    for (int quit : {kQuitNone, kQuitStopped, kQuitInUse, kQuitVersionMismatch, kQuitPsnRegistFailed, 14, -1})
        CHECK(!notUpYet(quit));
    // The console's own "no" to the pairing or the version is final whatever the quit reason says.
    CHECK(!notUpYet(kQuitSessionRequestUnknown, kReasonRegistFailed));
    CHECK(!notUpYet(kQuitSessionRequestUnknown, kReasonInvalidPsnId));
    CHECK(!notUpYet(kQuitSessionRequestUnknown, kReasonVersion));
    CHECK(notUpYet(kQuitSessionRequestUnknown, 0x80108bffu));   // "unknown" from the console is not a no
    CHECK(notUpYet(kQuitCrash, 0x80108b15u));

    // A console woken at 0 that takes sessions 12 s later: every 2 s is tried, and the try that works is reached.
    {
        Startup startup;
        startup.begin(0);
        unsigned tries = 1;
        std::int64_t now = 0;
        while (now < 12000) {   // each attempt ends at once (the port is closed), then the wait
            CHECK(startup.again(now, kQuitSessionRequestRefused));
            now += startup.waitMs();
            ++tries;
        }
        CHECK(tries == 7 && startup.tries() == 7);
    }
    // Never without end: by time...
    {
        Startup startup;
        startup.begin(1000);
        CHECK(startup.again(30999, kQuitSessionRequestUnknown));
        CHECK(!startup.again(31000, kQuitSessionRequestUnknown));
    }
    // ...and by count (attempts that each run into the five second connection timeout would fit six in the
    // window; ones that end at once are stopped by the count).
    {
        Startup startup;
        startup.begin(0);
        unsigned granted = 0;
        for (std::int64_t now = 0; now < 30000; now += 100) if (startup.again(now, kQuitSessionRequestRefused)) ++granted;
        CHECK(granted == 7 && startup.tries() == 8);
    }
    // A console that has just come out of rest mode gets the whole window from there: the time the wake took
    // is not taken from it.
    {
        Startup startup;
        startup.begin(0);
        startup.woke(40000);
        CHECK(startup.again(69999, kQuitCtrlConnectFailed));
        CHECK(!startup.again(70000, kQuitCtrlConnectFailed));
    }
    // Once the console connected this is over for good: a stream that breaks is the stream's own recovery, and
    // a console put into rest mode while it streams is never woken again by this.
    {
        Startup startup;
        startup.begin(0);
        startup.over();
        CHECK(!startup.open());
        CHECK(!startup.again(100, kQuitRemoteShutdown));
        startup.woke(200);
        CHECK(!startup.again(300, kQuitSessionRequestUnknown));
    }
    // Never begun (PS5 controller control beside a capture card, a reconnect): nothing is retried here.
    {
        Startup startup;
        CHECK(!startup.again(0, kQuitSessionRequestUnknown));
    }
    // A refused pairing ends the tries at once.
    {
        Startup startup;
        startup.begin(0);
        CHECK(!startup.again(10, kQuitSessionRequestUnknown, kReasonRegistFailed));
        CHECK(startup.tries() == 1);
    }

    // The sentence the user reads.
    CHECK(why(kQuitSessionRequestUnknown, 0, false) == Why::NoAnswer);
    CHECK(why(kQuitSessionRequestRefused, 0, false) == Why::NoAnswer);
    CHECK(why(kQuitSessionRequestUnknown, kReasonRegistFailed, false) == Why::Other);   // it did answer
    CHECK(why(kQuitSessionRequestUnknown, 0, true) == Why::Other);
    CHECK(why(kQuitRemoteShutdown, 0, true) == Why::WentToRest);
    CHECK(why(kQuitRemoteShutdown, 0, false) == Why::WentToRest);
    CHECK(why(kQuitInUse, 0, false) == Why::Other && why(kQuitCtrlUnknown, 0, false) == Why::Other);
}

static void pinTests() {
    CHECK(validPin("0090") && validPin("1") && validPin("12345678"));
    CHECK(!validPin("") && !validPin("123456789") && !validPin("12a4") && !validPin(" 123") && !validPin("12 4"));

    // Typed before the console asks: kept, sent when it asks, and gone from here once it is sent.
    {
        PinDesk desk;
        desk.typed("0090");
        desk.sessionBegan();
        CHECK(desk.holding() && !desk.asking());
        CHECK(desk.step(0, 0).empty());           // the console has not asked
        CHECK(desk.step(1, 0) == "0090");         // it asks: sent
        CHECK(!desk.holding() && !desk.asking() && !desk.wrong());
        CHECK(desk.step(1, 0).empty());           // sent once
        CHECK(desk.step(1, 0).empty());
    }
    // Nothing typed: the user is asked, and what they type goes out at the next pass.
    {
        PinDesk desk;
        desk.sessionBegan();
        CHECK(desk.step(1, 0).empty());
        CHECK(desk.asking() && !desk.wrong());
        desk.typed("1234");
        CHECK(desk.step(1, 0) == "1234");
        CHECK(!desk.asking());
    }
    // A wrong PIN: the console asks again and says so. The wrong one is never sent a second time; the user is
    // told and asked, and the next one typed is sent.
    {
        PinDesk desk;
        desk.typed("1111");
        desk.sessionBegan();
        CHECK(desk.step(1, 0) == "1111");
        CHECK(desk.step(2, 1).empty());
        CHECK(desk.wrong() && desk.asking());
        for (int i = 0; i < 100; ++i) CHECK(desk.step(2, 1).empty());
        desk.typed("2222");
        CHECK(!desk.wrong());
        CHECK(desk.step(2, 1) == "2222");
        CHECK(!desk.asking() && !desk.wrong());
        // And wrong again.
        CHECK(desk.step(3, 2).empty());
        CHECK(desk.wrong() && desk.asking());
    }
    // A refusal is about the PIN that was sent: one typed since is still sent, and is not called wrong.
    {
        PinDesk desk;
        desk.typed("1111");
        desk.sessionBegan();
        CHECK(desk.step(1, 0) == "1111");
        desk.typed("2222");                        // typed before the console's answer to 1111 arrived
        CHECK(desk.step(2, 1) == "2222");
        CHECK(!desk.wrong());
    }
    // A retry of the session before the console ever asked: the PIN is still there for it.
    {
        PinDesk desk;
        desk.typed("0090");
        desk.sessionBegan();
        CHECK(desk.step(0, 0).empty());            // the first try ended at the closed port
        desk.sessionBegan();
        CHECK(desk.step(0, 0).empty());
        CHECK(desk.step(1, 0) == "0090");
    }
    // A retry after the PIN went out: it is not sent again by itself (whether the console took it is not
    // known); if the new session asks, the user is asked.
    {
        PinDesk desk;
        desk.typed("0090");
        desk.sessionBegan();
        CHECK(desk.step(1, 0) == "0090");
        desk.sessionBegan();
        CHECK(!desk.asking());
        CHECK(desk.step(1, 0).empty());
        CHECK(desk.asking() && !desk.wrong());
    }
    // A newer PIN replaces one that was not sent; clear() forgets everything.
    {
        PinDesk desk;
        desk.typed("1111");
        desk.typed("2222");
        desk.sessionBegan();
        CHECK(desk.step(1, 0) == "2222");
        desk.typed("3333");
        desk.clear();
        CHECK(!desk.holding() && !desk.asking() && !desk.wrong());
        CHECK(desk.step(2, 0).empty() && desk.asking());
    }
    {
        std::string secret = "0090";
        wipe(secret);
        CHECK(secret.empty());
    }
}

// remoteplay/StreamRecovery.h: the wait for the sign-in PIN is the user's time. Until this fix a PIN given
// later than 30 s after the attempt began connected and was given up in the same pass.
static void pinDeadlineTests() {
    using A = StreamRecovery::Action;
    for (std::int64_t given : {10000, 29000, 31000, 60000, 110000}) {
        StreamRecovery r;
        r.beginAttempt(0);
        CHECK(r.poll(5000, true, false) == A::Wait);
        CHECK(r.poll(given, true, false) == A::Wait);
        // The console took the PIN and connected: the first picture has its 30 s from here.
        CHECK(r.poll(given + 1000, false, false) == A::Wait);
        CHECK(r.poll(given + 1000 + 29999, false, false) == A::Wait);
        CHECK(r.poll(given + 1000 + 30000, false, false) == A::Fail);
    }
    // A picture that comes ends the matter as it always did.
    {
        StreamRecovery r;
        r.beginAttempt(0);
        CHECK(r.poll(60000, true, false) == A::Wait);
        CHECK(r.poll(61000, false, false) == A::Wait);
        r.frame(61500);
        CHECK(r.poll(62000, false, false) == A::Wait);
        CHECK(r.poll(62500, false, false) == A::Keyframe);   // 1 s without a picture, as for any stream
    }
    // The wait for the PIN itself is still bounded, and a session that ended while waiting is an ended session.
    {
        StreamRecovery r;
        r.beginAttempt(0);
        CHECK(r.poll(119999, true, false) == A::Wait);
        CHECK(r.poll(120000, true, false) == A::Fail);
        StreamRecovery ended;
        ended.beginAttempt(0);
        CHECK(ended.poll(40000, true, false) == A::Wait);
        CHECK(ended.poll(40001, false, true, false) == A::Fail);
        CHECK(ended.reconnects() == 0);
    }
    // A new attempt starts clean.
    {
        StreamRecovery r;
        r.beginAttempt(0);
        CHECK(r.poll(50000, true, false) == A::Wait);
        r.beginAttempt(60000);
        CHECK(r.poll(89999, false, false) == A::Wait);
        CHECK(r.poll(90000, false, false) == A::Fail);
    }
}

int main() {
    planTests();
    startupTests();
    pinTests();
    pinDeadlineTests();
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
