// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// PushFPS: a PS5 stream with the capture card's learned frame generation wait (engine/PushStreamPhase.h;
// preference pushStreamPhase, off unless switched on). With frame generation, a real frame is held until
// the next one is there: for a PS5 stream that hold was always one whole game frame and the processing
// time; switched on, it is what the graphics card really needs, as for a capture card. The engine reads the
// switch when a PS5 stream starts, so it stands with the settings that count from the next connection.
import QtQuick

VRow {
    id: phaseRow
    readonly property bool on: (veyra.preferences || {}).pushStreamPhase === true
    objectName: "ps5-stream-phase-row"
    label: qsTr("更短的补帧等待")
    hintBelow: true
    hint: on ? qsTr("已开启：补帧的等待时间按显卡实际需要来定，下次连接生效。如果画面变得不流畅，请关闭")
             : qsTr("开启补帧时，每一帧真实画面都要等下一帧到达后才显示。PS5 串流一直固定等一整帧游戏画面再加处理时间；打开后只等显卡实际需要的时间，和采集卡一样。下次连接生效")
    VSwitch {
        objectName: "ps5-stream-phase"
        checked: phaseRow.on
        onToggled: checked => veyra.setPreference("pushStreamPhase", checked)
    }
}
