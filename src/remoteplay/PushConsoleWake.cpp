// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Uses chiaki-ng's AGPL-3.0-only + OpenSSL-exception APIs; retain both licenses.
//
// PushFPS: the console's discovery port for wake::Plan (remoteplay/PushWake.h). One socket, read on the calling
// thread: Chiaki's own discovery thread ends at the first failed read, and on Windows a read fails whenever an
// earlier datagram met a closed port, which is what a console that is still starting answers with.
#include "veyra/remoteplay/PushConsoleWake.h"

#include <chiaki/discovery.h>
#include <chiaki/http.h>
#include <chiaki/log.h>
#include <chiaki/stoppipe.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstring>
#include <optional>

#ifndef _WIN32
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace veyra::remoteplay {
namespace {

#ifdef _WIN32
using ReceiveSize = int;
#else
using ReceiveSize = std::size_t;
#endif

void quietLog(ChiakiLogLevel, const char*, void*) {}

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// What one datagram says: 200 the console runs, 620 it is in rest mode. Anything else, or an answer that is
// not a PS5's, says nothing.
std::optional<wake::Seen> readAnswer(char* text, std::size_t size) {
    ChiakiHttpResponse response{};
    if (chiaki_http_response_parse(&response, text, size) != CHIAKI_ERR_SUCCESS) return std::nullopt;
    bool ps5 = false;
    for (const ChiakiHttpHeader* header = response.headers; header; header = header->next)
        if (header->key && header->value && std::strcmp(header->key, "device-discovery-protocol-version") == 0)
            ps5 = std::strcmp(header->value, CHIAKI_DISCOVERY_PROTOCOL_VERSION_PS5) == 0;
    const int code = response.code;
    chiaki_http_response_fini(&response);
    if (!ps5) return std::nullopt;
    if (code == 200) return wake::Seen::Ready;
    if (code == 620) return wake::Seen::Standby;
    return std::nullopt;
}

// The registration key is the wake's credential, as hexadecimal text (chiaki_discovery_wakeup's own rule).
std::optional<std::uint64_t> wakeCredential(const PairingCredentials& credentials) {
    const auto& key = credentials.registrationKey;
    const auto end = std::find(key.begin(), key.end(), '\0');
    const char* first = key.data();
    const char* last = key.data() + (end - key.begin());
    if (first == last) return std::nullopt;
    std::uint64_t credential = 0;
    const auto parsed = std::from_chars(first, last, credential, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != last) return std::nullopt;
    return credential;
}

// The console's IPv4 address with the discovery port. Names resolve as the session's own lookup does.
std::optional<sockaddr_in> discoveryAddress(const std::string& host) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* list = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &list) != 0 || !list) return std::nullopt;
    std::optional<sockaddr_in> found;
    for (const addrinfo* entry = list; entry; entry = entry->ai_next) {
        if (entry->ai_family != AF_INET || !entry->ai_addr || entry->ai_addrlen < sizeof(sockaddr_in)) continue;
        sockaddr_in address{};
        std::memcpy(&address, entry->ai_addr, sizeof(address));
        address.sin_port = htons(CHIAKI_DISCOVERY_PORT_PS5);
        found = address;
        break;
    }
    freeaddrinfo(list);
    return found;
}

}  // namespace

ConsoleWakeReport wakeConsoleAndWait(const NativeConnectRequest& request, std::stop_token stop,
                                     const std::function<void()>& waking, wake::Timing timing) {
    ConsoleWakeReport report;
    if (stop.stop_requested()) { report.cancelled = true; return report; }
    if (!validHost(request.host)) { report.error = -1300; return report; }
    const auto init = initializeChiaki();
    if (!init.ok) { report.error = init.code ? init.code : -1; return report; }
    const auto credential = wakeCredential(request.credentials);
    if (!credential) { report.error = -1301; return report; }
    auto target = discoveryAddress(request.host);
    if (!target) { report.error = -1302; return report; }

    ChiakiLog log{};
    chiaki_log_init(&log, 0, quietLog, nullptr);
    ChiakiDiscovery discovery{};
    if (const auto err = chiaki_discovery_init(&discovery, &log, AF_INET); err != CHIAKI_ERR_SUCCESS) {
        report.error = static_cast<int>(err);
        return report;
    }
    ChiakiStopPipe pipe{};
    if (const auto err = chiaki_stop_pipe_init(&pipe); err != CHIAKI_ERR_SUCCESS) {
        chiaki_discovery_fini(&discovery);
        report.error = static_cast<int>(err);
        return report;
    }
    {
        // Stop ends the wait in the middle of a listen. The callback is gone before the pipe is.
        std::stop_callback cancel(stop, [&pipe] { chiaki_stop_pipe_stop(&pipe); });

        char version[] = CHIAKI_DISCOVERY_PROTOCOL_VERSION_PS5;   // the packet takes a pointer that is not const
        const auto send = [&](ChiakiDiscoveryCmd command) {
            ChiakiDiscoveryPacket packet{};
            packet.cmd = command;
            packet.protocol_version = version;
            packet.user_credential = *credential;
            // A send that fails (no route for the moment) is tried again by the plan's next step.
            (void)chiaki_discovery_send(&discovery, &packet, reinterpret_cast<sockaddr*>(&*target), sizeof(sockaddr_in));
        };

        wake::Plan plan(timing);
        const auto began = nowMs();
        plan.begin(began);
        bool told = false;
        for (;;) {
            if (stop.stop_requested()) { report.cancelled = true; break; }
            const auto step = plan.next(nowMs());
            if (step == wake::Plan::Step::Connect || step == wake::Plan::Step::GiveUp) break;
            if (step == wake::Plan::Step::Search) send(CHIAKI_DISCOVERY_CMD_SRCH);
            if (step == wake::Plan::Step::Wake) send(CHIAKI_DISCOVERY_CMD_WAKEUP);
            if (plan.waking() && !told) {
                told = true;
                if (waking) waking();
            }
            // Listen for a moment, so that an answer is acted on when it comes and the plan's next step is not late.
            const auto ready = chiaki_stop_pipe_select_single(&pipe, discovery.socket, false, 40);
            if (ready == CHIAKI_ERR_CANCELED) { report.cancelled = true; break; }
            if (ready == CHIAKI_ERR_TIMEOUT) continue;
            if (ready != CHIAKI_ERR_SUCCESS) {
                if (chiaki_stop_pipe_sleep(&pipe, 40) == CHIAKI_ERR_CANCELED) { report.cancelled = true; break; }
                continue;
            }
            char text[512];
            sockaddr_storage from{};
            socklen_t fromSize = sizeof(from);
            const auto received = recvfrom(discovery.socket, text, static_cast<ReceiveSize>(sizeof(text) - 1), 0,
                                           reinterpret_cast<sockaddr*>(&from), &fromSize);
            // Nothing, or the error Windows gives a UDP socket after a datagram met a closed port.
            if (received <= 0) continue;
            if (from.ss_family != AF_INET ||
                reinterpret_cast<const sockaddr_in*>(&from)->sin_addr.s_addr != target->sin_addr.s_addr) continue;
            const auto size = static_cast<std::size_t>(received);
            text[size] = '\0';
            if (const auto seen = readAnswer(text, size)) plan.seen(*seen, nowMs());
        }
        // A cancelled wait has no outcome of its own: Pending is reported as "not answered".
        const auto outcome = plan.outcome();
        report.outcome = outcome == wake::Plan::Outcome::Pending ? wake::Plan::Outcome::Unanswered : outcome;
        report.wakes = plan.wakes();
        report.searches = plan.searches();
        report.elapsedMs = nowMs() - began;
    }
    chiaki_stop_pipe_fini(&pipe);
    chiaki_discovery_fini(&discovery);
    return report;
}

}  // namespace veyra::remoteplay
