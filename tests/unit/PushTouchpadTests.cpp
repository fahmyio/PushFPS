// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// Which touchpad touches are sent to the PS5 (remoteplay/PushTouchpad.h). Pure: builds with g++ too.
#include "veyra/remoteplay/PushTouchpad.h"
#include <algorithm>
#include <cstdio>
#include <initializer_list>
using namespace veyra::remoteplay;
using touchpad::Filter;
using touchpad::Mode;
using touchpad::Touches;
using Touch = ControllerState::Touch;

static int failures = 0, checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)

static Touches one(Touch a) { return {a, Touch{}}; }
static Touches none() { return {}; }
static bool empty(const Touches& t) { return t[0].id < 0 && t[1].id < 0; }

// What the PS5 is told for one finger place, as Chiaki's history does it: a touch that ends, and a touch
// that begins or moves. The filter's output is judged by what the console would hear.
struct Heard { int downs = 0, ups = 0; Touch firstDown{}, lastDown{}, up{}; };
static void hear(Heard& h, const Touch& before, const Touch& now) {
    if (before.id != now.id && before.id >= 0) { ++h.ups; h.up = before; }
    else if (now.id >= 0 && !(before == now)) { if (h.downs++ == 0) h.firstDown = now; h.lastDown = now; }
}

// A deterministic generator: the tests must say the same thing on every machine.
static unsigned long long seed = 0x9E3779B97F4A7C15ull;
static unsigned rnd(unsigned n) { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return unsigned((seed >> 33) % n); }

int main() {
    // The values a preference can hold: anything unknown sends every touch, as before.
    CHECK(touchpad::modeOf(0) == Mode::All && touchpad::modeOf(1) == Mode::Swipes && touchpad::modeOf(2) == Mode::Clicks);
    CHECK(touchpad::modeOf(-1) == Mode::All && touchpad::modeOf(3) == Mode::All && touchpad::modeOf(1000) == Mode::All);
    static_assert(touchpad::modeOf(7) == Mode::All);
    // A twelfth of the touchpad's width (PushTouchpad.h says why): a change to it is a change to this test too.
    static_assert(touchpad::kSwipeUnits == 160 && touchpad::kSwipeUnits * 12 == 1920);
    CHECK(touchpad::mode() == Mode::All);   // nothing chosen: every touch
    touchpad::setMode(Mode::Clicks); CHECK(touchpad::mode() == Mode::Clicks);
    touchpad::setMode(Mode::Swipes); CHECK(touchpad::mode() == Mode::Swipes);
    touchpad::setMode(Mode::All); CHECK(touchpad::mode() == Mode::All);

    // All: whatever comes in goes out, bit for bit, whatever came before.
    {
        Filter f;
        for (int i = 0; i < 20000; ++i) {
            Touches in{};
            for (auto& t : in) if (rnd(3)) t = {std::int8_t(rnd(128)), std::uint16_t(rnd(1920)), std::uint16_t(rnd(1080))};
            CHECK(f.apply(in, Mode::All) == in);
        }
    }

    // Clicks: no touch is ever sent, whatever the fingers do.
    {
        Filter f;
        bool sent = false;
        for (int i = 0; i < 20000; ++i) {
            Touches in{};
            for (auto& t : in) if (rnd(3)) t = {std::int8_t(rnd(128)), std::uint16_t(rnd(1920)), std::uint16_t(rnd(1080))};
            if (!empty(f.apply(in, Mode::Clicks))) sent = true;
        }
        CHECK(!sent);
    }

    // The report: a thumb that rests on the touchpad. It lands, stays for a minute and trembles a little.
    // With All the console hears of it at once; with Swipes and with Clicks it hears nothing at all.
    for (Mode mode : {Mode::All, Mode::Swipes, Mode::Clicks}) {
        Filter f; Heard h; Touch before{};
        for (int poll = 0; poll < 15000; ++poll) {
            const Touch thumb{9, std::uint16_t(960 + int(rnd(41)) - 20), std::uint16_t(540 + int(rnd(41)) - 20)};
            const Touch now = f.apply(one(thumb), mode)[0];
            hear(h, before, now); before = now;
        }
        const Touch now = f.apply(none(), mode)[0]; hear(h, before, now);
        if (mode == Mode::All) CHECK(h.downs > 0 && h.ups == 1);
        else CHECK(h.downs == 0 && h.ups == 0);
    }

    // A tap: down and up at one place. Swipes does not send it.
    {
        Filter f;
        CHECK(empty(f.apply(one({3, 400, 300}), Mode::Swipes)));
        CHECK(empty(f.apply(one({3, 402, 301}), Mode::Swipes)));
        CHECK(empty(f.apply(none(), Mode::Swipes)));
    }

    // A swipe to the right. Nothing is sent until the finger is kSwipeUnits from where it landed; then
    // the console is shown where it landed, and after that exactly where the finger is, until it lifts.
    {
        Filter f; Heard h; Touch before{};
        const int d = touchpad::kSwipeUnits;
        for (int x = 300; x <= 1500; x += 20) {
            const Touch finger{4, std::uint16_t(x), 500};
            const Touch now = f.apply(one(finger), Mode::Swipes)[0];
            if (x - 300 < d) CHECK(now.id < 0);                                      // not yet a swipe
            else if (x - 300 == d) CHECK((now == Touch{4, 300, 500}));               // where it landed
            else CHECK(now == finger);                                               // where it is
            hear(h, before, now); before = now;
        }
        const Touch now = f.apply(none(), Mode::Swipes)[0]; hear(h, before, now);
        CHECK(now.id < 0);
        CHECK(h.ups == 1 && (h.firstDown == Touch{4, 300, 500}) && (h.lastDown == Touch{4, 1500, 500}) && (h.up == Touch{4, 1500, 500}));
    }

    // The distance is measured in every direction, and just under it is not a swipe.
    {
        const int d = touchpad::kSwipeUnits;
        struct Step { int dx, dy; bool swipe; };
        const Step steps[] = {{d, 0, true}, {-d, 0, true}, {0, d, true}, {0, -d, true}, {d - 1, 0, false}, {0, -(d - 1), false},
                              {114, 114, true}, {113, 112, false}, {-120, 110, true}, {100, -100, false}};
        for (const auto& s : steps) {
            Filter f;
            CHECK(empty(f.apply(one({1, 900, 500}), Mode::Swipes)));
            const Touches out = f.apply(one({1, std::uint16_t(900 + s.dx), std::uint16_t(500 + s.dy)}), Mode::Swipes);
            CHECK((out[0].id >= 0) == s.swipe);
            if (s.swipe) CHECK((out[0] == Touch{1, 900, 500}));
        }
    }

    // A flick that ends the moment it has become a swipe: the console has only been shown where the finger
    // landed, so it is shown where the flick got to before it hears the finger lift.
    {
        Filter f;
        CHECK(empty(f.apply(one({6, 1000, 900}), Mode::Swipes)));
        CHECK((f.apply(one({6, 1000, 500}), Mode::Swipes)[0] == Touch{6, 1000, 900}));
        CHECK((f.apply(none(), Mode::Swipes)[0] == Touch{6, 1000, 500}));
        CHECK(empty(f.apply(none(), Mode::Swipes)));
        // And when another finger takes the place at once, the flick is still finished first.
        CHECK(empty(f.apply(one({7, 200, 200}), Mode::Swipes)));
        CHECK((f.apply(one({7, 600, 200}), Mode::Swipes)[0] == Touch{7, 200, 200}));
        CHECK((f.apply(one({8, 50, 50}), Mode::Swipes)[0] == Touch{7, 600, 200}));
        CHECK(empty(f.apply(one({8, 52, 50}), Mode::Swipes)));       // the new finger has not moved
        CHECK((f.apply(one({8, 400, 50}), Mode::Swipes)[0] == Touch{8, 50, 50}));
        CHECK((f.apply(one({8, 420, 50}), Mode::Swipes)[0] == Touch{8, 420, 50}));
    }

    // Two fingers are judged each by itself: one rests, the other swipes.
    {
        Filter f;
        bool restingSent = false; int swipeSent = 0;
        for (int step = 0; step <= 40; ++step) {
            const Touches in{Touch{1, 300, 300}, Touch{2, std::uint16_t(1000 + step * 15), 700}};
            const Touches out = f.apply(in, Mode::Swipes);
            if (out[0].id >= 0) restingSent = true;
            if (out[1].id >= 0) { ++swipeSent; CHECK(out[1].id == 2); }
        }
        CHECK(!restingSent && swipeSent > 20);
    }

    // A finger that swiped and then rests is still the same touch: it stays sent until it lifts. The next
    // touch starts from nothing again.
    {
        Filter f;
        f.apply(one({5, 100, 100}), Mode::Swipes); f.apply(one({5, 500, 100}), Mode::Swipes);
        for (int i = 0; i < 100; ++i) CHECK((f.apply(one({5, 500, 100}), Mode::Swipes)[0] == Touch{5, 500, 100}));
        CHECK(empty(f.apply(none(), Mode::Swipes)));
        for (int i = 0; i < 100; ++i) CHECK(empty(f.apply(one({6, 500, 100}), Mode::Swipes)));
        // Touch numbers come round again (ControllerInput counts them to 127 and starts over). A finger
        // that lands with the number of one that swiped here before is a new finger all the same.
        CHECK(empty(f.apply(none(), Mode::Swipes)));
        f.apply(one({9, 100, 100}), Mode::Swipes); f.apply(one({9, 600, 100}), Mode::Swipes); f.apply(one({9, 610, 100}), Mode::Swipes);
        CHECK(empty(f.apply(none(), Mode::Swipes)));
        for (int i = 0; i < 100; ++i) CHECK(empty(f.apply(one({9, 1000, 700}), Mode::Swipes)));
    }

    // The choice is changed while a finger is down. To All: the touch is sent from then on. Back to Swipes:
    // it is a resting finger from where it is now. To Clicks: gone. Nothing from before is remembered.
    {
        Filter f;
        CHECK(empty(f.apply(one({2, 800, 400}), Mode::Swipes)));
        CHECK((f.apply(one({2, 800, 400}), Mode::All)[0] == Touch{2, 800, 400}));
        CHECK(empty(f.apply(one({2, 800, 400}), Mode::Swipes)));
        CHECK(empty(f.apply(one({2, 900, 400}), Mode::Swipes)));     // 100 from where Swipes first saw it
        CHECK((f.apply(one({2, 960, 400}), Mode::Swipes)[0] == Touch{2, 800, 400}));
        CHECK(empty(f.apply(one({2, 970, 400}), Mode::Clicks)));
        CHECK(empty(f.apply(one({2, 980, 400}), Mode::Swipes)));     // and Clicks left nothing owed
        f.reset();
        CHECK(empty(f.apply(one({2, 1700, 400}), Mode::Swipes)));    // after a reset the finger has just landed
    }

    // Any fingers at all, for a long time, in Swipes. What must always hold:
    //   a touch that is sent carries the number of the finger in that place (or of the one that just left it),
    //   a finger that never got kSwipeUnits from where it landed is never sent,
    //   and from the poll after a finger is first sent, what is sent is where it is, until it lifts.
    {
        Filter f;
        struct Source { Touch t{}; int x0 = 0, y0 = 0; bool swiped = false; int sentPolls = 0; };
        Source src[2]; Touch gone[2]{}; int nextId = 0, shown = 0, neverMovedSent = 0, wrongId = 0, notFollowed = 0;
        for (int poll = 0; poll < 200000; ++poll) {
            for (int i = 0; i < 2; ++i) {
                auto& s = src[i];
                if (s.t.id < 0) { if (rnd(40) == 0) { s = {}; s.t = {std::int8_t(nextId++ & 0x7f), std::uint16_t(rnd(1920)), std::uint16_t(rnd(1080))}; s.x0 = s.t.x; s.y0 = s.t.y; } }
                else if (rnd(60) == 0) { gone[i] = s.t; s = {}; }
                else {
                    const int reach = rnd(4) == 0 ? 60 : 6;   // mostly a resting finger, now and then a swipe
                    s.t.x = std::uint16_t(std::clamp(int(s.t.x) + int(rnd(2 * reach + 1)) - reach, 0, 1919));
                    s.t.y = std::uint16_t(std::clamp(int(s.t.y) + int(rnd(2 * reach + 1)) - reach, 0, 1079));
                }
                if (s.t.id >= 0) { const int dx = s.t.x - s.x0, dy = s.t.y - s.y0; if (dx * dx + dy * dy >= touchpad::kSwipeUnits * touchpad::kSwipeUnits) s.swiped = true; }
            }
            const Touches out = f.apply({src[0].t, src[1].t}, Mode::Swipes);
            for (int i = 0; i < 2; ++i) {
                auto& s = src[i];
                if (out[i].id < 0) { if (s.t.id >= 0 && s.sentPolls > 0) ++notFollowed; continue; }
                ++shown;
                if (out[i].id == s.t.id) {
                    if (!s.swiped) ++neverMovedSent;
                    if (s.sentPolls++ > 0 && !(out[i] == s.t)) ++notFollowed;
                } else if (out[i].id != gone[i].id) ++wrongId;
            }
        }
        CHECK(shown > 1000);
        CHECK(neverMovedSent == 0 && wrongId == 0 && notFollowed == 0);
    }

    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
