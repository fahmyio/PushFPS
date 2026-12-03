// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// Which touches on the controller's touchpad are sent to the PS5.
//
// Why (a user's report, December 2026, and the same report against chiaki-ng, its issue 894): over Remote
// Play, GTA VI opens its map as soon as a finger rests on the DualSense's touchpad. On the console, with
// the same controller, only a click of the touchpad does. What is sent was checked against the pinned
// Chiaki library: a finger is a touch event (d0 / c0 with its place), a click is the touchpad button's own
// event (80 b1 / 80 91), and nothing here ever sends the button for a touch. So the console or the game
// takes the touch itself for the click, and nobody has said why. What a client can do about it is not to
// send the touch.
//
// The rule, by mode (preference `pushPadTouches`):
//   All     every touch is sent, exactly as before: the touches go through untouched. The default.
//   Swipes  a touch is sent once the finger is kSwipeUnits from where it landed, and from then on until
//           it lifts. The PS5 is first shown where it landed and then where it has got to, so a game sees
//           the whole swipe. A finger that rests, and a tap, are never sent.
//   Clicks  no touch is sent.
// The touchpad's click is a button, not a touch. It is never changed here, in any mode, and no touch is
// ever added to it: a game that takes a touch for a click would then see two.
//
// kSwipeUnits is reasoned, not tuned on a controller: a twelfth of the touchpad's width, which a resting
// thumb does not cover by rolling and every swipe does.
#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include "veyra/remoteplay/Types.h"

namespace veyra::remoteplay::touchpad {

enum class Mode : int { All = 0, Swipes = 1, Clicks = 2 };

// A stored value that is none of the three is All: an unknown setting never takes touches away.
constexpr Mode modeOf(int value) noexcept {
    return value == 1 ? Mode::Swipes : value == 2 ? Mode::Clicks : Mode::All;
}

// Process wide, like the other PushFPS switches the bridge sets and another part reads: set where the
// preference is applied, read by ControllerInput at every poll, so a change acts at once.
namespace detail { inline std::atomic<int> chosen{0}; }
inline void setMode(Mode mode) noexcept { detail::chosen.store(int(mode), std::memory_order_relaxed); }
inline Mode mode() noexcept { return modeOf(detail::chosen.load(std::memory_order_relaxed)); }

// The touchpad is 1920 x 1080 units, as ControllerInput scales it.
inline constexpr int kSwipeUnits = 160;

using Touches = std::array<ControllerState::Touch, 2>;

// One per controller reader. `apply` is given the touches of every poll, in order, and returns the ones
// to send. Each finger place is judged by itself.
class Filter {
public:
    Touches apply(const Touches& touches, Mode mode) noexcept {
        if (mode == Mode::All) { reset(); return touches; }
        if (mode == Mode::Clicks) { reset(); return {}; }
        Touches out{};
        for (std::size_t i = 0; i < touches.size(); ++i) out[i] = fingers_[i].next(touches[i]);
        return out;
    }

    // Nothing is being followed any more: the controller is gone, or PushFPS is not in front.
    void reset() noexcept { fingers_ = {}; }

private:
    struct Finger {
        std::int8_t id = -1;            // the touch being followed; -1 none
        std::uint16_t x0 = 0, y0 = 0;   // where it landed
        bool sent = false;              // it has moved far enough and is sent from now on
        bool owed = false;              // the poll before showed where it landed: `reached` is still to show
        ControllerState::Touch reached{};

        ControllerState::Touch next(const ControllerState::Touch& touch) noexcept {
            ControllerState::Touch out{};
            if (owed) {
                // The finger may have lifted in the meantime. The PS5 has only seen where it landed, so
                // it is shown once more where the swipe had got to before it sees the finger lift.
                owed = false;
                if (touch.id != reached.id) out = reached;
            }
            if (touch.id < 0) { id = -1; sent = false; return out; }
            if (touch.id != id) { id = touch.id; x0 = touch.x; y0 = touch.y; sent = false; }
            if (out.id >= 0) return out;   // this poll still belongs to the touch before
            if (sent) return touch;
            const int dx = int(touch.x) - int(x0), dy = int(touch.y) - int(y0);
            if (dx * dx + dy * dy < kSwipeUnits * kSwipeUnits) return out;
            sent = true; owed = true; reached = touch;
            return {touch.id, x0, y0};
        }
    };
    std::array<Finger, 2> fingers_{};
};

} // namespace veyra::remoteplay::touchpad
