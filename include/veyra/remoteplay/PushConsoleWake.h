// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// PushFPS: asks a PS5 whether it is awake before a session is started, wakes it when it is in rest mode and
// waits until it says it is ready. The rules are remoteplay/PushWake.h (wake::Plan); this is the socket.
//
// The console answers a search on its discovery port (UDP 9302) with "200" when it runs and "620" in rest
// mode, and a wake sent to the same port with the pairing's registration key starts it. Only the address the
// request names is talked to: nothing is broadcast, and an answer from any other address is not listened to.
#pragma once

#include "ChiakiBackend.h"
#include "PushWake.h"

#include <cstdint>
#include <functional>
#include <stop_token>

namespace veyra::remoteplay {

struct ConsoleWakeReport {
    wake::Plan::Outcome outcome = wake::Plan::Outcome::Unanswered;
    unsigned wakes = 0, searches = 0;
    std::int64_t elapsedMs = 0;
    // Not 0: the search could not be set up (no socket, an address that does not resolve, a pairing without a
    // usable key). The outcome is Unanswered then and the session is tried as it always was.
    int error = 0;
    bool cancelled = false;
};

// Blocks until the console is ready, has not answered, or did not wake within the plan's budget; `stop` ends it
// at once. `waking` is called once, on this thread, when the console has said that it is in rest mode.
// Session owner thread; never from a Chiaki callback.
ConsoleWakeReport wakeConsoleAndWait(const NativeConnectRequest& request, std::stop_token stop,
                                     const std::function<void()>& waking = {}, wake::Timing timing = {});

}  // namespace veyra::remoteplay
