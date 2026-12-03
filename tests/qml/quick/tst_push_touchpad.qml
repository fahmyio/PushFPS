// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Which touchpad touches the PS5 is sent (PushTouchpadRow) against the fixture bridge: every touch until
// something is chosen, the three choices write preference pushPadTouches, the hint says what the choice
// does, and a value that is none of the three is shown as every touch.
import QtQuick
import QtTest
import Veyra
Item {
    id: root
    width: 760; height: 400
    VGroup {
        width: 700
        PushTouchpadRow { id: inPs5 }
        PushTouchpadRow { id: inCapture; prefix: "capture-ps5" }
    }

    TestCase {
        name: "PushTouchpad"
        when: windowShown
        function init() { veyra.preferences = ({}) }
        function control(row, name) { const c = findChild(row, name); verify(c !== null, name); return c }

        function test_every_touch_until_something_is_chosen() {
            compare(inPs5.objectName, "ps5-touchpad-row")
            compare(inCapture.objectName, "capture-ps5-touchpad-row")
            const seg = control(inPs5, "ps5-touchpad")
            compare(seg.options.length, 3)
            compare(seg.current, "0", "nothing saved: every touch is sent, as always")
            compare(inPs5.label, qsTr("触控板"))
            compare(inPs5.hint, qsTr("手柄触控板上的每次触摸都会发给 PS5。如果手指只是放在触控板上，游戏就打开地图或菜单，请选「滑动和按下」或「仅按下」"))
        }
        function test_a_choice_is_the_preference_and_both_rows_show_it() {
            const seg = control(inPs5, "ps5-touchpad"), other = control(inCapture, "capture-ps5-touchpad")
            seg.picked("2")
            compare(veyra.preferences.pushPadTouches, 2, "a number, as the bridge stores it")
            tryCompare(seg, "current", "2")
            compare(other.current, "2", "the same choice in the capture card window")
            compare(inPs5.hint, qsTr("只发送按下触控板。触摸和滑动都不会发给 PS5"))
            other.picked("1")
            compare(veyra.preferences.pushPadTouches, 1)
            tryCompare(seg, "current", "1")
            compare(inCapture.hint, qsTr("发送滑动和按下。手指放在触控板上不动，或者轻点一下，都不会发给 PS5"))
            seg.picked("0")
            compare(veyra.preferences.pushPadTouches, 0)
            tryCompare(other, "current", "0")
        }
        function test_a_value_that_is_none_of_the_three_is_every_touch() {
            const seg = control(inPs5, "ps5-touchpad")
            for (const odd of [7, -1, "x", null, 1.5]) {
                veyra.preferences = ({pushPadTouches: odd})
                compare(seg.current, "0", "shown as every touch: " + odd)
            }
            veyra.preferences = ({pushPadTouches: "2"})
            compare(seg.current, "2", "a number written as text is still the choice")
        }
    }
}
