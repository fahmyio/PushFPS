// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// PushFPS: which touches on the controller's touchpad are sent to the PS5 (remoteplay/PushTouchpad.h;
// preference pushPadTouches: 0 every touch, as always; 1 swipes, not a resting finger or a tap; 2 none).
// The touchpad's click is a button and is sent in every one. Over Remote Play some games open their map
// when a finger only rests on the touchpad; this is the way round it. The same row stands in the PS5
// window and beside PS5 controller control in the capture card window (`prefix` names it in each). It
// acts at once, also while a stream plays.
import QtQuick

VRow {
    id: padRow
    property string prefix: "ps5"
    readonly property int chosen: {
        const n = Number((veyra.preferences || {}).pushPadTouches || 0)
        return n === 1 || n === 2 ? n : 0
    }
    objectName: prefix + "-touchpad-row"
    label: qsTr("触控板")
    hintBelow: true
    hint: chosen === 2 ? qsTr("只发送按下触控板。触摸和滑动都不会发给 PS5")
          : chosen === 1 ? qsTr("发送滑动和按下。手指放在触控板上不动，或者轻点一下，都不会发给 PS5")
          : qsTr("手柄触控板上的每次触摸都会发给 PS5。如果手指只是放在触控板上，游戏就打开地图或菜单，请选「滑动和按下」或「仅按下」")
    VSeg {
        objectName: padRow.prefix + "-touchpad"
        options: [{ id: "0", label: qsTr("全部触摸") }, { id: "1", label: qsTr("滑动和按下") }, { id: "2", label: qsTr("仅按下") }]
        current: String(padRow.chosen)
        onPicked: id => veyra.setPreference("pushPadTouches", Number(id))
    }
}
