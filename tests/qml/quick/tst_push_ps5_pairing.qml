// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PS5 pairing form: an Account ID and host typed and then 配对并保存 clicked straight away (the button
// takes no focus, so no editingFinished) must reach ps5Pair and stay in the fields afterwards.
import QtQuick
import QtTest
import Veyra
import VeyraTest 1.0

Item {
    id: fixture
    width: 900; height: 1500
    QtObject {
        id: backend
        property var ps5: ({host:"",account:"",profile:"",busy:false,active:false,quality:3,codec:0,bitrate:2,decode:0,sampling:1,status:""})
        property var ps5Profiles: []
        property var ps5Control: ({available:false,enabled:false})
        property string pairedAccount: ""
        property string pairedHost: ""
        property string pairedPin: ""
        property int scans: 0
        property bool pairingStarts: false
        function ps5Load() {}
        function ps5Scan() { scans += 1 }
        // The sign-in PIN, as the bridge: Connect is handed what is in the field; a submitted PIN is taken
        // only by a running connection.
        property string connectedWith: "never"
        property var pinsSubmitted: []
        property bool connectionTakesPin: false
        function ps5Connect(pin) { connectedWith = pin === undefined ? "no argument" : pin; return true }
        function ps5SendLoginPin(pin) { pinsSubmitted = pinsSubmitted.concat([pin]); return connectionTakesPin }
        property int signIns: 0
        property string finished: ""
        // As the bridge: Sony's page opened, an address is expected.
        function ps5OpenAccountChecker() { signIns += 1; const next=Object.assign({},ps5); next.signInWaiting=true; ps5=next }
        function ps5FinishSignIn(pasted) { finished = pasted; const next=Object.assign({},ps5); next.signInAsking=true; ps5=next }
        // The preferences, as the bridge keeps them (the touchpad row writes one).
        property var preferences: ({})
        function setPreference(key, value) { const next = Object.assign({}, preferences); next[key] = value; preferences = next; return true }
        property var setCalls: []
        function ps5Set(key,value) { setCalls = setCalls.concat([[key,value]]); const next=Object.assign({},ps5);next[key]=String(value).trim();ps5=next;return true }
        // As the bridge: reads the form, then a status refresh re-emits the form.
        function ps5Pair(pin) {
            pairedAccount=ps5.account; pairedHost=ps5.host; pairedPin=pin
            // The bridge is busy from the moment a pairing really starts; a field to fix first leaves it idle.
            const next=Object.assign({},ps5); next.status="paired"; next.busy=pairingStarts; ps5=next
        }
    }
    Item {
        id: host
        anchors.fill: parent
        property string dialog: "ps5"
        property real motionScale: 1
        function close() {}
        function open(key) { dialog=key }
        signal startPs5()
        // Something behind the dialog (a shown dialog is this item's last child), as the tool tiles are.
        Item { id: behind; anchors.fill: parent; HoverHandler { id: behindHover } }
    }
    Ps5SourceDialog { id: panel; property var veyra: backend; dialogHost: host }
    TestCase {
        name: "PushPs5Pairing"
        when: windowShown
        function typeInto(field, value) {
            const input = field.children[0]
            mouseClick(field)
            for (const ch of value) keyClick(ch)
            verify(input.text === value, input.text)
        }
        // The sign-in PIN of a PS5 whose user has one (it is asked for right after such a PS5 wakes).
        // Typed before connecting, it goes with Connect and leaves the field.
        function test_a_sign_in_pin_in_its_field_goes_with_connect() {
            const pin = findChild(panel, "ps5-login-pin")
            verify(pin !== null)
            pin.text = " 0090 "
            backend.connectedWith = "never"
            panel.actionTriggered(qsTr("连接"))
            compare(backend.connectedWith, "0090")
            compare(pin.text, "")
            // Nothing typed: Connect is handed an empty PIN, as before.
            panel.actionTriggered(qsTr("连接"))
            compare(backend.connectedWith, "")
        }
        // Submit with no connection to take it leaves the PIN where it is (it was thrown away and the field
        // emptied); a connection that takes it empties the field.
        function test_a_submitted_pin_stays_until_a_connection_takes_it() {
            const pin = findChild(panel, "ps5-login-pin")
            const submit = findChild(panel, "ps5-login-pin-submit")
            verify(pin !== null && submit !== null)
            backend.pinsSubmitted = []
            backend.connectionTakesPin = false
            pin.text = "1234"
            submit.clicked()
            compare(backend.pinsSubmitted.length, 1)
            compare(backend.pinsSubmitted[0], "1234")
            compare(pin.text, "1234")
            backend.connectionTakesPin = true
            submit.clicked()
            compare(backend.pinsSubmitted.length, 2)
            compare(pin.text, "")
            backend.connectionTakesPin = false
        }
        // The PS5 asks: the field is brought into view with the caret in it, the row says so, and Enter sends.
        function test_the_pin_field_comes_up_when_the_ps5_asks() {
            const pin = findChild(panel, "ps5-login-pin")
            const row = findChild(panel, "ps5-login-pin-row")
            const submit = findChild(panel, "ps5-login-pin-submit")
            verify(pin !== null && row !== null && submit !== null)
            const input = pin.children[0]
            const view = panel.bodyViewport
            view.contentY = 0
            verify(!submit.primary)
            verify(row.hint.indexOf(qsTr("不是 8 位配对码")) === 0, row.hint)
            backend.pinsSubmitted = []
            backend.connectionTakesPin = true
            backend.ps5 = Object.assign({}, backend.ps5, {pinAsking: true, pinWrong: false})
            tryVerify(function() { return input.activeFocus }, 3000)
            tryVerify(function() { return view.contentHeight <= view.height || view.contentY > 0 }, 3000)
            verify(submit.primary)
            compare(row.hint, qsTr("PS5 正在等待登录 PIN：输入后按回车"))
            for (const ch of "4821") keyClick(ch)
            keyClick(Qt.Key_Return)
            compare(backend.pinsSubmitted.length, 1)
            compare(backend.pinsSubmitted[0], "4821")
            compare(pin.text, "")
            // The PS5 refused it: the row says that instead, and the field is ready again.
            backend.ps5 = Object.assign({}, backend.ps5, {pinAsking: true, pinWrong: true})
            compare(row.hint, qsTr("PS5 没有接受这个登录 PIN，请重新输入"))
            backend.ps5 = Object.assign({}, backend.ps5, {pinAsking: false, pinWrong: false})
            verify(!submit.primary)
            backend.connectionTakesPin = false
            view.contentY = 0
        }
        // PushFPS voice chat: the PC microphone switch is the form's "mic", off in a view-only stream, and
        // while a stream plays its hint says whether the PS5 hears the microphone.
        // Which touchpad touches the PS5 is sent stands in this window (PushTouchpadRow.qml): every touch
        // until chosen, and a choice is the preference the controller reader follows.
        function test_the_touchpad_choice_stands_in_the_ps5_window() {
            backend.preferences = ({})
            const row = findChild(panel, "ps5-touchpad-row"); verify(row !== null, "the row is in the PS5 window")
            const seg = findChild(row, "ps5-touchpad"); verify(seg !== null)
            compare(seg.current, "0", "nothing chosen: every touch, as always")
            seg.picked("2")
            compare(backend.preferences.pushPadTouches, 2)
            tryCompare(seg, "current", "2")
            compare(row.hint, qsTr("只发送按下触控板。触摸和滑动都不会发给 PS5"))
            seg.picked("0")
            compare(backend.preferences.pushPadTouches, 0)
            backend.preferences = ({})
        }
        // PushFPS (engine/PushStreamPhase.h): the learned frame generation wait for a PS5 stream. Off unless
        // switched on; the switch writes its preference and the row says which way it stands.
        function test_shorter_frame_generation_wait_is_off_unless_switched_on() {
            backend.preferences = ({})
            const row = findChild(panel, "ps5-stream-phase-row"); verify(row !== null, "the row is in the PS5 window")
            const sw = findChild(row, "ps5-stream-phase"); verify(sw !== null)
            verify(!sw.checked, "nothing saved: off, the wait every version had")
            verify(row.hint.indexOf(qsTr("开启补帧时，每一帧真实画面都要等下一帧到达后才显示。")) === 0, row.hint)
            sw.toggled(true)
            compare(backend.preferences.pushStreamPhase, true)
            tryCompare(sw, "checked", true)
            verify(row.hint.indexOf(qsTr("已开启：补帧的等待时间按显卡实际需要来定")) === 0, row.hint)
            sw.toggled(false)
            compare(backend.preferences.pushStreamPhase, false)
            tryCompare(sw, "checked", false)
            // Only a saved "on" switches it on: anything else a file could hold leaves it off.
            for (const odd of [1, "true", "on", null]) {
                backend.preferences = ({ pushStreamPhase: odd })
                verify(!sw.checked, "not on for " + JSON.stringify(odd))
            }
            backend.preferences = ({})
        }
        function test_pc_microphone_switch_follows_the_form_and_view_only() {
            const row = findChild(panel, "ps5-mic-row")
            const sw = findChild(panel, "ps5-mic")
            verify(row !== null && sw !== null)
            backend.ps5 = Object.assign({}, backend.ps5, {mic: false, viewOnly: false, active: false})
            verify(!sw.checked)
            verify(sw.enabled)
            backend.setCalls = []
            sw.toggled(true)
            compare(backend.setCalls.length, 1)
            compare(backend.setCalls[0][0], "mic")
            compare(backend.setCalls[0][1], true)
            backend.ps5 = Object.assign({}, backend.ps5, {mic: true, viewOnly: false})
            verify(sw.checked)
            backend.ps5 = Object.assign({}, backend.ps5, {viewOnly: true})
            verify(!sw.enabled, "a view-only stream sends nothing to the PS5")
            backend.ps5 = Object.assign({}, backend.ps5, {viewOnly: false, mic: true, active: true, micLive: true})
            verify(row.hint.indexOf(qsTr("PS5 正在收到这台电脑的麦克风。")) === 0, row.hint)
            backend.ps5 = Object.assign({}, backend.ps5, {micLive: false})
            verify(row.hint.indexOf(qsTr("已静音，或等待 PS5 接受麦克风。")) === 0, row.hint)
            backend.ps5 = Object.assign({}, backend.ps5, {mic: false, active: false, micLive: false})
        }
        function test_typed_values_reach_pairing_and_stay() {
            const account = findChild(panel, "ps5-account-id")
            const hostField = findChild(panel, "ps5-host")
            verify(account && hostField)
            typeInto(hostField, "192.168.1.20")
            typeInto(account, "1234567890")
            compare(backend.ps5.host, "192.168.1.20")
            compare(backend.ps5.account, "1234567890")
            // 配对并保存 takes no focus; the status refresh after it must not wipe the fields.
            typeInto(findChild(panel, "ps5-pair").parent.children[0], "12345678")
            mouseClick(findChild(panel, "ps5-pair"))
            compare(backend.pairedPin, "12345678")
            compare(backend.pairedAccount, "1234567890")
            compare(backend.pairedHost, "192.168.1.20")
            compare(account.text, "1234567890")
            compare(hostField.text, "192.168.1.20")
        }
        // The number is good for five minutes: when pairing did not start (an address or an account ID to fix
        // first) it stays in its field, and it is cleared once a pairing really runs.
        function test_the_number_stays_when_pairing_did_not_start() {
            const code = findChild(panel, "ps5-pair-code")
            verify(code)
            backend.pairingStarts = false
            backend.ps5 = Object.assign({}, backend.ps5, {busy: false})
            code.text = ""
            typeInto(code, "1234 5678")
            mouseClick(findChild(panel, "ps5-pair"))
            compare(backend.pairedPin, "1234 5678")
            compare(code.text, "1234 5678")
            backend.pairingStarts = true
            mouseClick(findChild(panel, "ps5-pair"))
            compare(code.text, "")
            backend.pairingStarts = false
            backend.ps5 = Object.assign({}, backend.ps5, {busy: false})
        }
        // A first visit (nothing paired, no address) looks for the PS5 by itself, as Search does; a saved
        // pairing, an address already there or a version without Remote Play does not.
        function test_a_first_visit_looks_for_the_ps5() {
            function reopen() { host.dialog = ""; host.dialog = "ps5" }
            backend.scans = 0
            backend.ps5 = Object.assign({}, backend.ps5, {host: "", busy: false, available: true})
            backend.ps5Profiles = []
            reopen()
            compare(backend.scans, 1)
            backend.ps5 = Object.assign({}, backend.ps5, {host: "192.168.1.20"})
            reopen()
            compare(backend.scans, 1)
            backend.ps5 = Object.assign({}, backend.ps5, {host: ""})
            backend.ps5Profiles = [{id: "a.dat", label: "192.168.1.20"}]
            reopen()
            compare(backend.scans, 1)
            backend.ps5Profiles = []
            backend.ps5 = Object.assign({}, backend.ps5, {busy: true})
            reopen()
            compare(backend.scans, 1)
            backend.ps5 = Object.assign({}, backend.ps5, {busy: false, available: false})
            reopen()
            compare(backend.scans, 1)
            backend.ps5 = Object.assign({}, backend.ps5, {available: true})
            reopen()
            compare(backend.scans, 2)
            wait(700)   // the dialog's own way in, before the next test clicks in it
        }
        // An answer that names a field to fix stands at the top with the fields, and is brought into view.
        function test_the_status_line_stands_first_and_is_shown() {
            const note = findChild(panel, "ps5-status")
            const hostField = findChild(panel, "ps5-host")
            verify(note && hostField)
            backend.ps5 = Object.assign({}, backend.ps5, {status: "fix this field", busy: false})
            tryVerify(function() { return note.visible }, 3000)
            verify(note.mapToItem(panel, 0, 0).y < hostField.mapToItem(panel, 0, 0).y)
            panel.bodyViewport.contentY = Math.max(0, panel.bodyViewport.contentHeight - panel.bodyViewport.height)
            panel.showStatus()
            compare(panel.bodyViewport.contentY, 0)
        }
        // Get Account ID opens Sony's own sign-in; the address the page lands on is pasted into a row that is
        // only there while it is expected, handed over once, and never left in its box.
        function test_sign_in_with_playstation_fills_the_account_id() {
            const row = findChild(panel, "ps5-signin-row")
            verify(row)
            backend.ps5 = Object.assign({}, backend.ps5, {signInWaiting: false, signInAsking: false})
            tryVerify(function() { return !row.visible }, 3000)
            mouseClick(findChild(panel, "ps5-account-lookup"))
            compare(backend.signIns, 1)
            tryVerify(function() { return row.visible }, 3000)
            const paste = findChild(panel, "ps5-signin-paste")
            paste.text = "https://remoteplay.dl.playstation.net/remoteplay/redirect?code=v3.abc"
            mouseClick(findChild(panel, "ps5-signin-finish"))
            compare(backend.finished, "https://remoteplay.dl.playstation.net/remoteplay/redirect?code=v3.abc")
            compare(paste.text, "")
            // While Sony is asked, neither button starts another exchange.
            verify(!findChild(panel, "ps5-signin-finish").enabled)
            verify(!findChild(panel, "ps5-account-lookup").enabled)
            backend.ps5 = Object.assign({}, backend.ps5, {signInWaiting: false, signInAsking: false, account: ""})
            tryVerify(function() { return !row.visible }, 3000)
        }

        // The way to the Account ID stands out until the box holds something shaped like one: a PSN name is not.
        function test_get_account_id_stands_out_until_an_id_is_there() {
            const lookup = findChild(panel, "ps5-account-lookup")
            verify(lookup)
            function account(text) { backend.ps5 = Object.assign({}, backend.ps5, {account: text}) }
            account("")
            verify(lookup.primary && !lookup.ghost)
            account("SomePlayers")
            verify(lookup.primary && !lookup.ghost)
            account("Player_One-99")
            verify(lookup.primary)
            account("1234567890123456789")
            verify(!lookup.primary && lookup.ghost)
            account(" 1234 5678 9012 3456 789 ")
            verify(!lookup.primary)
            account("AAAAAAAAAAA=")
            verify(!lookup.primary && lookup.ghost)
            account("AAAAAAAAAAA")
            verify(lookup.primary)
            account("")
        }
        // What lies behind a dialog is not under the pointer: a tool tile's tooltip came up over these fields.
        function test_the_page_behind_the_dialog_is_not_hovered() {
            tryVerify(function() { return panel.visible && panel.width > 100 }, 3000)
            mouseMove(fixture, 4, 4)
            tryVerify(function() { return behindHover.hovered }, 3000)
            mouseMove(panel, panel.width / 2, 30)
            tryVerify(function() { return !behindHover.hovered }, 3000)
            mouseMove(panel, panel.width / 2, panel.height - 20)
            wait(60)
            verify(!behindHover.hovered)
        }
    }
}
