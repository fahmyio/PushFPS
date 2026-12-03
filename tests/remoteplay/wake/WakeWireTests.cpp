// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Uses chiaki-ng's AGPL-3.0-only + OpenSSL-exception APIs; retain both licenses.
//
// PushFPS: waking a PS5 and signing in with its PIN, against a console simulated on loopback.
//
// The real side: PushFPS's wake (src/remoteplay/PushConsoleWake.cpp), its rules (remoteplay/PushWake.h), its
// Chiaki adapter (src/remoteplay/ChiakiBackend.cpp) and the pinned Chiaki's own session, control connection
// and crypto. The simulated side: a console that answers a search with "ready" or "rest mode", starts when it
// is sent a wake with the pairing's key, opens its session port some time after that, and asks for a sign-in
// PIN on the control connection. It stops there: no stream, no picture. 127.0.0.1 and made-up keys only; no
// console is ever contacted. `connectAsTheSessionSource` below is the order RemotePlaySessionSource::run
// keeps (wake, session, PIN, retry); that file itself needs Windows and FFmpeg and is not built here.
//
// The console's ports are fixed by the protocol (UDP 9302, TCP 9295). Where one of them is taken on this
// machine the test says so and passes without running.
#include "veyra/remoteplay/ChiakiBackend.h"
#include "veyra/remoteplay/PushConsoleWake.h"
#include "veyra/remoteplay/PushWake.h"

#include <chiaki/base64.h>
#include <chiaki/rpcrypt.h>
#include <chiaki/session.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using Sock = SOCKET;
static const Sock kNoSock = INVALID_SOCKET;
using SockLen = int;
using IoSize = int;
static void closeSock(Sock s) { if (s != kNoSock) closesocket(s); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using Sock = int;
static const Sock kNoSock = -1;
using SockLen = socklen_t;
using IoSize = std::size_t;
static void closeSock(Sock s) { if (s != kNoSock) ::close(s); }
#endif

using namespace veyra::remoteplay;
using Clock = std::chrono::steady_clock;

namespace {

int failures = 0, checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)

std::int64_t nowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count(); }
void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

bool readable(Sock s, int ms) {
    if (s == kNoSock) return false;
    fd_set set;
    FD_ZERO(&set);
    FD_SET(s, &set);
    timeval wait{};
    wait.tv_sec = ms / 1000;
    wait.tv_usec = (ms % 1000) * 1000;
    return select(static_cast<int>(s) + 1, &set, nullptr, nullptr, &wait) > 0;
}

sockaddr_in loopback(std::uint16_t port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    return address;
}

bool sendAll(Sock s, const void* data, std::size_t size) {
    const char* p = static_cast<const char*>(data);
    while (size) {
        const auto sent = send(s, p, static_cast<IoSize>(size), 0);
        if (sent <= 0) return false;
        p += sent;
        size -= static_cast<std::size_t>(sent);
    }
    return true;
}

// Made-up pairing: the registration key is 8 hexadecimal characters as text (the wake's credential is their
// value), the session key 16 bytes.
const char kRegistKey[16] = {'4', 'f', '2', 'a', '9', 'c', '1', 'e', 0, 0, 0, 0, 0, 0, 0, 0};
const std::uint64_t kWakeCredential = 0x4f2a9c1eull;
const std::uint8_t kMorning[16] = {0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0xfe, 0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};

NativeConnectRequest pairing() {
    NativeConnectRequest request;
    request.host = "127.0.0.1";
    std::memcpy(request.credentials.registrationKey.data(), kRegistKey, sizeof(kRegistKey));
    std::memcpy(request.credentials.sessionKey.data(), kMorning, sizeof(kMorning));
    request.credentials.accountId = {1, 2, 3, 4, 5, 6, 7, 8};
    return request;
}

// ---------------------------------------------------------------------------------------------------------
// The simulated console. One thread; everything the test reads is atomic or under `lock`.
class Console {
public:
    struct Script {
        bool asleep = false;             // starts in rest mode
        bool answers = true;             // answers a search at all
        bool wakes = true;               // false: stays in rest mode whatever it is sent
        int ignoreWakes = 0;             // this many wakes are lost before one is heard
        int bootMs = 400;                // from the wake that is heard to "ready"
        int sessionPortAfterReadyMs = 0; // the session port opens this long after it says "ready"
        bool dropEarlySessions = false;  // before that: take the connection and close it (else: port closed)
        std::string pin;                 // empty: the user has no sign-in PIN
        std::uint32_t refuseWith = 0;    // answer every session request with this RP-Application-Reason
    };

    explicit Console(Script script) : script_(std::move(script)) {
        awake_ = !script_.asleep;
        if (awake_) readyAt_ = nowMs();
    }
    ~Console() { stop(); }

    // False: one of the console's ports is taken on this machine.
    bool start() {
        udp_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (udp_ == kNoSock) return false;
        auto address = loopback(9302);
        if (bind(udp_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) { closeSock(udp_); udp_ = kNoSock; return false; }
        // The session port must be free too, though it is only opened once the console runs.
        Sock probe = listener();
        if (probe == kNoSock) { closeSock(udp_); udp_ = kNoSock; return false; }
        closeSock(probe);
        running_ = true;
        thread_ = std::thread([this] { run(); });
        return true;
    }
    void stop() {
        if (!running_.exchange(false)) return;
        if (thread_.joinable()) thread_.join();
        closeSock(udp_); closeSock(listen_); closeSock(ctrl_);
        udp_ = listen_ = ctrl_ = kNoSock;
    }

    std::atomic<int> searches{0}, wakesHeard{0}, wakesWrongKey{0}, sessionRequests{0}, earlySessions{0};
    std::atomic<int> ctrlConnections{0}, ctrlAuthFailures{0}, pinRequestsSent{0};
    std::atomic<bool> pinAccepted{false};
    std::vector<std::string> pinsReceived() { std::lock_guard guard(lock_); return pins_; }
    bool ready() const { return awake_.load() && nowMs() >= readyAt_.load(); }

private:
    static Sock listener() {
        Sock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == kNoSock) return kNoSock;
        const int one = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
        auto address = loopback(9295);
        if (bind(s, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || listen(s, 4) != 0) { closeSock(s); return kNoSock; }
        return s;
    }

    void run() {
        while (running_) {
            discovery();
            const bool up = ready();
            const bool sessionPortOpen = up && nowMs() >= readyAt_.load() + script_.sessionPortAfterReadyMs;
            const bool listening = sessionPortOpen || (script_.dropEarlySessions && awake_.load());
            if (listening && listen_ == kNoSock) listen_ = listener();
            if (!listening && listen_ != kNoSock) { closeSock(listen_); listen_ = kNoSock; }
            if (readable(listen_, 0)) {
                Sock client = accept(listen_, nullptr, nullptr);
                if (client != kNoSock) {
                    if (sessionPortOpen) request(client);
                    else { ++earlySessions; closeSock(client); }
                }
            }
            control();
            sleepMs(2);
        }
    }

    void discovery() {
        while (readable(udp_, 0)) {
            char text[512];
            sockaddr_in from{};
            SockLen fromSize = sizeof(from);
            const auto n = recvfrom(udp_, text, static_cast<IoSize>(sizeof(text) - 1), 0, reinterpret_cast<sockaddr*>(&from), &fromSize);
            if (n <= 0) continue;   // Windows reports an earlier answer that met a closed port here
            text[n] = '\0';
            if (std::strncmp(text, "WAKEUP", 6) == 0) {
                const char* credential = std::strstr(text, "user-credential:");
                const bool right = credential && std::strtoull(credential + 16, nullptr, 10) == kWakeCredential;
                if (!right) { ++wakesWrongKey; continue; }
                ++wakesHeard;
                if (awake_ || !script_.wakes) continue;
                if (script_.ignoreWakes > 0) { --script_.ignoreWakes; continue; }
                readyAt_ = nowMs() + script_.bootMs;
                awake_ = true;
                continue;
            }
            if (std::strncmp(text, "SRCH", 4) != 0) continue;
            ++searches;
            if (!script_.answers) continue;
            // Asleep: "620". Starting: nothing, as a console that is between the two. Running: "200".
            if (awake_ && !ready()) continue;
            char answer[256];
            const int size = std::snprintf(answer, sizeof(answer),
                "HTTP/1.1 %s\nhost-id:0011223344FF\nhost-type:PS5\nhost-name:PS5-000\nhost-request-port:997\n"
                "device-discovery-protocol-version:00030010\nsystem-version:10000000\n",
                awake_ ? "200 Ok" : "620 Server Standby");
            sendto(udp_, answer, static_cast<IoSize>(size), 0, reinterpret_cast<sockaddr*>(&from), sizeof(from));
        }
    }

    // One HTTP request on the session port: the session request, or the start of the control connection.
    void request(Sock client) {
        std::string head;
        const auto deadline = nowMs() + 2000;
        while (head.find("\r\n\r\n") == std::string::npos && nowMs() < deadline && running_) {
            if (!readable(client, 20)) continue;
            char buffer[1024];
            const auto n = recv(client, buffer, static_cast<IoSize>(sizeof(buffer)), 0);
            if (n <= 0) break;
            head.append(buffer, static_cast<std::size_t>(n));
        }
        if (head.find("/sie/ps5/rp/sess/init") != std::string::npos) {
            ++sessionRequests;
            char answer[256];
            int size = 0;
            if (script_.refuseWith) {
                size = std::snprintf(answer, sizeof(answer), "HTTP/1.1 403 Forbidden\r\nRP-Application-Reason: %08x\r\nConnection: close\r\n\r\n",
                                     static_cast<unsigned>(script_.refuseWith));
            } else {
                for (std::size_t i = 0; i < sizeof(nonce_); ++i) nonce_[i] = static_cast<std::uint8_t>(0x21 + 7 * i + sessionRequests.load());
                char nonce64[64]{};
                chiaki_base64_encode(nonce_, sizeof(nonce_), nonce64, sizeof(nonce64));
                size = std::snprintf(answer, sizeof(answer), "HTTP/1.1 200 OK\r\nRP-Nonce: %s\r\nConnection: close\r\n\r\n", nonce64);
            }
            sendAll(client, answer, static_cast<std::size_t>(size));
            closeSock(client);
            return;
        }
        if (head.find("/sie/ps5/rp/sess/ctrl") == std::string::npos) { closeSock(client); return; }
        ++ctrlConnections;
        chiaki_rpcrypt_init_auth(&crypt_, CHIAKI_TARGET_PS5_1, nonce_, kMorning);
        // RP-Auth is the registration key under the session's key: the simulated side's crypto is in step
        // with the real side's only if it comes out right.
        bool authentic = false;
        const auto at = head.find("RP-Auth: ");
        if (at != std::string::npos) {
            const auto end = head.find("\r\n", at);
            const std::string value = head.substr(at + 9, end - at - 9);
            std::uint8_t encrypted[32]{}, plain[32]{};
            std::size_t size = sizeof(encrypted);
            if (chiaki_base64_decode(value.c_str(), value.size(), encrypted, &size) == CHIAKI_ERR_SUCCESS && size == 16 &&
                chiaki_rpcrypt_decrypt(&crypt_, 0, encrypted, plain, 16) == CHIAKI_ERR_SUCCESS)
                authentic = std::memcmp(plain, kRegistKey, 16) == 0;
        }
        if (!authentic) {
            ++ctrlAuthFailures;
            const char refuse[] = "HTTP/1.1 403 Forbidden\r\nConnection: close\r\n\r\n";
            sendAll(client, refuse, sizeof(refuse) - 1);
            closeSock(client);
            return;
        }
        const char accept[] = "HTTP/1.1 200 OK\r\nConnection: keep-alive\r\n\r\n";
        sendAll(client, accept, sizeof(accept) - 1);
        closeSock(ctrl_);
        ctrl_ = client;
        ctrlIn_.clear();
        // The client has used five counters for the request's own fields (key, device, system, bitrate,
        // stream type); its messages go on from there. Nothing of this side's has been encrypted yet.
        clientCounter_ = 5;
        serverCounter_ = 0;
        if (!script_.pin.empty() && !pinAccepted) { message(0x4, nullptr, 0); ++pinRequestsSent; }   // LOGIN_PIN_REQ
    }

    void message(std::uint16_t type, const std::uint8_t* payload, std::size_t size) {
        std::uint8_t packet[8 + 64]{};
        if (size > 64) return;
        packet[0] = static_cast<std::uint8_t>(size >> 24); packet[1] = static_cast<std::uint8_t>(size >> 16);
        packet[2] = static_cast<std::uint8_t>(size >> 8);  packet[3] = static_cast<std::uint8_t>(size);
        packet[4] = static_cast<std::uint8_t>(type >> 8);  packet[5] = static_cast<std::uint8_t>(type);
        if (size) chiaki_rpcrypt_encrypt(&crypt_, serverCounter_++, payload, packet + 8, size);
        sendAll(ctrl_, packet, 8 + size);
    }

    void control() {
        if (ctrl_ == kNoSock) return;
        while (readable(ctrl_, 0)) {
            std::uint8_t buffer[512];
            const auto n = recv(ctrl_, reinterpret_cast<char*>(buffer), static_cast<IoSize>(sizeof(buffer)), 0);
            if (n <= 0) { closeSock(ctrl_); ctrl_ = kNoSock; return; }
            ctrlIn_.insert(ctrlIn_.end(), buffer, buffer + n);
        }
        while (ctrlIn_.size() >= 8) {
            const std::size_t size = (std::size_t(ctrlIn_[0]) << 24) | (std::size_t(ctrlIn_[1]) << 16) | (std::size_t(ctrlIn_[2]) << 8) | ctrlIn_[3];
            const std::uint16_t type = static_cast<std::uint16_t>((ctrlIn_[4] << 8) | ctrlIn_[5]);
            if (size > 256) { closeSock(ctrl_); ctrl_ = kNoSock; return; }
            if (ctrlIn_.size() < 8 + size) return;
            std::uint8_t plain[256]{};
            if (size) chiaki_rpcrypt_decrypt(&crypt_, clientCounter_++, ctrlIn_.data() + 8, plain, size);
            ctrlIn_.erase(ctrlIn_.begin(), ctrlIn_.begin() + static_cast<std::ptrdiff_t>(8 + size));
            if (type != 0x8004) continue;   // LOGIN_PIN_REP; anything else is not this test's
            const std::string pin(reinterpret_cast<const char*>(plain), size);
            { std::lock_guard guard(lock_); pins_.push_back(pin); }
            if (pin == script_.pin) {
                pinAccepted = true;
                const std::uint8_t success = 0;
                message(0x5, &success, 1);      // LOGIN: signed in. The session id that would follow is the stream's.
            } else {
                const std::uint8_t incorrect = 1;
                message(0x5, &incorrect, 1);    // LOGIN: the PIN is wrong; the client asks its user again
            }
        }
    }

    Script script_;
    std::atomic<bool> running_{false}, awake_{false};
    std::atomic<std::int64_t> readyAt_{0};
    std::thread thread_;
    Sock udp_ = kNoSock, listen_ = kNoSock, ctrl_ = kNoSock;
    std::uint8_t nonce_[16]{};
    ChiakiRPCrypt crypt_{};
    std::uint64_t clientCounter_ = 5, serverCounter_ = 0;
    std::vector<std::uint8_t> ctrlIn_;
    std::mutex lock_;
    std::vector<std::string> pins_;
};

// Short waits, so the whole file runs in seconds. The rules are the same.
wake::Timing quick() {
    wake::Timing t;
    t.searchEveryMs = 60; t.wakeEveryMs = 150; t.silentMs = 400; t.wakeBudgetMs = 4000;
    return t;
}

// ---------------------------------------------------------------------------------------------------------
// The order RemotePlaySessionSource::run keeps for a connection the user started.
struct Connection {
    wake::Plan::Outcome firstWake = wake::Plan::Outcome::Pending;
    unsigned tries = 0;
    int lastQuit = 0;
    std::uint32_t lastApplicationReason = 0;
    bool gaveUpAsleep = false;
    bool asked = false;        // the user was asked for the PIN (none was there when the console asked)
    bool wrong = false;        // the user was told the PIN was refused
    bool signedIn = false;     // the console took a PIN
};

// `typedBefore`: the PIN in the dialog's field when Connect was pressed. `typedWhenAsked` / `typedWhenWrong`:
// what the user types when asked. Ends when the console has signed the user in, when the session ended for
// good, or after `patienceMs`.
Connection connectAsTheSessionSource(Console& console, const std::string& typedBefore, const std::string& typedWhenAsked = {},
                                     const std::string& typedWhenWrong = {}, int patienceMs = 20000) {
    Connection out;
    const auto request = pairing();
    wake::PinDesk desk;
    if (!typedBefore.empty()) desk.typed(typedBefore);
    wake::Startup::Limits limits;
    // Room for a try that ends late: on Windows, Chiaki notices a connection the console took and dropped
    // only when its own five second wait for the answer ends (its stop pipe waits there for data to read,
    // not for the connection closing), where Linux says so at once.
    limits.windowMs = 12000; limits.waitMs = 150; limits.maxTries = 8;
    wake::Startup startup(limits);
    const auto deadline = nowMs() + patienceMs;
    bool answeredAsk = false, answeredWrong = false;
    for (;;) {
        const auto woke = wakeConsoleAndWait(request, {}, {}, quick());
        if (out.firstWake == wake::Plan::Outcome::Pending) out.firstWake = woke.outcome;
        if (woke.outcome == wake::Plan::Outcome::StillAsleep) { out.gaveUpAsleep = true; return out; }
        if (!startup.open()) startup.begin(nowMs());
        if (woke.outcome == wake::Plan::Outcome::Woken) startup.woke(nowMs());

        SessionInbox inbox;
        ChiakiBackend backend;
        const auto started = backend.start(request, inbox.begin(monotonic100ns()));
        CHECK(started.ok);
        ++out.tries;
        desk.sessionBegan();
        bool failed = false;
        NativeSnapshot native;
        while (nowMs() < deadline) {
            native = backend.snapshot();
            const auto state = inbox.snapshot().state;
            std::string pin = desk.step(native.loginPinRequests, native.loginPinRejected);
            if (!pin.empty()) { CHECK(backend.submitLoginPin(pin).ok); wake::wipe(pin); }
            if (desk.wrong()) {
                out.wrong = true;
                if (!typedWhenWrong.empty() && !answeredWrong) { answeredWrong = true; desk.typed(typedWhenWrong); }
            } else if (desk.asking()) {
                out.asked = true;
                if (!typedWhenAsked.empty() && !answeredAsk) { answeredAsk = true; desk.typed(typedWhenAsked); }
            }
            if (console.pinAccepted) { out.signedIn = true; break; }
            if (state == SessionState::Failed) { failed = true; break; }
            sleepMs(2);
        }
        native = backend.snapshot();
        out.lastQuit = native.lastQuitReason;
        out.lastApplicationReason = native.applicationReason;
        inbox.invalidate();
        CHECK(backend.stop().ok);
        inbox.finishStop();
        if (!failed || !startup.again(nowMs(), native.lastQuitReason, native.applicationReason)) return out;
        sleepMs(static_cast<int>(startup.waitMs()));
    }
}

// ---------------------------------------------------------------------------------------------------------

bool portsFree() {
    Console probe({});
    if (!probe.start()) return false;
    probe.stop();
    return true;
}

void awakeConsoleIsConnectedToAtOnce() {
    Console console({});
    CHECK(console.start());
    const auto report = wakeConsoleAndWait(pairing(), {}, {}, quick());
    CHECK(report.outcome == wake::Plan::Outcome::Awake);
    CHECK(report.error == 0 && !report.cancelled);
    CHECK(report.wakes == 0);                       // a console that runs is sent no wake
    CHECK(report.elapsedMs < quick().silentMs);     // its answer ended the wait, not the clock
    CHECK(console.wakesHeard == 0 && console.searches >= 1);
}

void consoleInRestModeIsWokenAndWaitedFor() {
    Console::Script script;
    script.asleep = true; script.bootMs = 500;
    Console console(script);
    CHECK(console.start());
    bool told = false;
    const auto began = nowMs();
    const auto report = wakeConsoleAndWait(pairing(), {}, [&] { told = true; }, quick());
    const auto took = nowMs() - began;
    CHECK(report.outcome == wake::Plan::Outcome::Woken);
    CHECK(told);                                    // the user is told it is being woken
    CHECK(console.wakesHeard >= 1 && console.wakesWrongKey == 0);   // with the pairing's key
    CHECK(took >= 450 && took < 3500);              // it waited for "ready", and not for the whole budget
    CHECK(console.ready());
    CHECK(console.sessionRequests == 0 && console.earlySessions == 0);   // nothing was asked of the session port meanwhile
}

void aWakeThatIsLostIsSentAgain() {
    Console::Script script;
    script.asleep = true; script.ignoreWakes = 3; script.bootMs = 200;
    Console console(script);
    CHECK(console.start());
    const auto report = wakeConsoleAndWait(pairing(), {}, {}, quick());
    CHECK(report.outcome == wake::Plan::Outcome::Woken);
    CHECK(console.wakesHeard >= 4);                 // a single packet would have left it asleep
}

void aConsoleThatDoesNotWakeIsGivenUp() {
    Console::Script script;
    script.asleep = true; script.wakes = false;
    Console console(script);
    CHECK(console.start());
    auto timing = quick();
    timing.wakeBudgetMs = 700;
    const auto began = nowMs();
    const auto report = wakeConsoleAndWait(pairing(), {}, {}, timing);
    CHECK(report.outcome == wake::Plan::Outcome::StillAsleep);
    CHECK(nowMs() - began >= 650 && nowMs() - began < 3000);
    CHECK(console.wakesHeard >= 3);
}

void aSilentAddressGetsOneWakeAndTheSessionIsTried() {
    Console::Script script;
    script.answers = false;
    Console console(script);
    CHECK(console.start());
    const auto began = nowMs();
    const auto report = wakeConsoleAndWait(pairing(), {}, {}, quick());
    CHECK(report.outcome == wake::Plan::Outcome::Unanswered);
    CHECK(nowMs() - began >= 380 && nowMs() - began < 2500);
    sleepMs(30);
    CHECK(console.wakesHeard == 1);                 // one wake in the dark, never a stream of them
    CHECK(console.searches >= 3);
}

void aPairingWithoutAKeyStartsTheSessionAsBefore() {
    auto request = pairing();
    request.credentials.registrationKey = {};
    const auto report = wakeConsoleAndWait(request, {}, {}, quick());
    CHECK(report.error != 0 && report.outcome == wake::Plan::Outcome::Unanswered);
}

void stopEndsTheWaitAtOnce() {
    Console::Script script;
    script.asleep = true; script.wakes = false;
    Console console(script);
    CHECK(console.start());
    std::stop_source source;
    std::thread stopper([&] { sleepMs(250); source.request_stop(); });
    const auto began = nowMs();
    const auto report = wakeConsoleAndWait(pairing(), source.get_token(), {}, quick());
    stopper.join();
    CHECK(report.cancelled);
    CHECK(nowMs() - began < 1500);                  // not the four seconds the console was given
}

// The report this is for: a console in rest mode whose user has a sign-in PIN.
void aSleepingConsoleWithAPinTypedBeforeConnecting() {
    Console::Script script;
    script.asleep = true; script.bootMs = 400; script.pin = "4821";
    script.sessionPortAfterReadyMs = 500;           // it says "ready" before Remote Play takes sessions
    Console console(script);
    CHECK(console.start());
    const auto c = connectAsTheSessionSource(console, "4821");
    CHECK(c.firstWake == wake::Plan::Outcome::Woken);
    CHECK(c.signedIn);
#ifdef _WIN32
    // Windows keeps knocking on a closed port for about two seconds before it reports it, so the first try
    // is still at the door when the port opens half a second later, and gets in. That a start which ends is
    // tried again is the next scenario's: there the console takes the connection and drops it, and that
    // ends a try on every system.
    CHECK(c.tries >= 1);
#else
    CHECK(c.tries >= 2);                            // the first try met a closed port and was not the last
#endif
    CHECK(!c.asked && !c.wrong);                    // the user was asked nothing
    CHECK(console.pinRequestsSent >= 1 && console.ctrlAuthFailures == 0);
    const auto pins = console.pinsReceived();
    CHECK(pins.size() == 1 && pins.front() == "4821");   // sent once, when the console asked
}

void aSessionPortThatAnswersTooEarlyIsTriedAgain() {
    Console::Script script;
    script.asleep = true; script.bootMs = 300; script.pin = "0090";
    script.sessionPortAfterReadyMs = 600; script.dropEarlySessions = true;   // takes the connection and drops it: error 2002
    Console console(script);
    CHECK(console.start());
    const auto c = connectAsTheSessionSource(console, "0090");
    CHECK(c.signedIn && c.tries >= 2);
    CHECK(console.earlySessions >= 1);
    CHECK(console.pinsReceived().size() == 1);
}

void thePinIsAskedForWhenNoneWasTyped() {
    Console::Script script;
    script.pin = "1357";
    Console console(script);
    CHECK(console.start());
    const auto c = connectAsTheSessionSource(console, {}, "1357");
    CHECK(c.firstWake == wake::Plan::Outcome::Awake && c.tries == 1);
    CHECK(c.asked && !c.wrong && c.signedIn);
    CHECK(console.pinsReceived().size() == 1);
}

void aWrongPinIsNotRepeatedAndTheRightOneIsTaken() {
    Console::Script script;
    script.pin = "2468";
    Console console(script);
    CHECK(console.start());
    const auto c = connectAsTheSessionSource(console, "1111", {}, "2468");
    CHECK(c.wrong);                                 // the user is told, and asked again
    CHECK(c.signedIn && c.tries == 1);
    const auto pins = console.pinsReceived();
    CHECK(pins.size() == 2 && pins[0] == "1111" && pins[1] == "2468");   // the wrong one went out once
}

void aWrongPinWithNoAnswerStaysAskedAndIsNeverSentAgain() {
    Console::Script script;
    script.pin = "2468";
    Console console(script);
    CHECK(console.start());
    const auto c = connectAsTheSessionSource(console, "1111", {}, {}, 1500);
    CHECK(c.wrong && !c.signedIn);
    CHECK(console.pinsReceived().size() == 1);
}

void aPairingTheConsoleRefusesIsNotTriedAgain() {
    Console::Script script;
    script.refuseWith = wake::kReasonRegistFailed;
    Console console(script);
    CHECK(console.start());
    const auto c = connectAsTheSessionSource(console, {});
    CHECK(c.tries == 1 && !c.signedIn);
    CHECK(c.lastQuit == wake::kQuitSessionRequestUnknown);
    CHECK(c.lastApplicationReason == wake::kReasonRegistFailed);   // read from Chiaki's own line, as a number
    CHECK(console.sessionRequests == 1);
}

void anAnswerNobodyKnowsIsTriedAgainForABoundedTime() {
    Console::Script script;
    script.refuseWith = 0x80108b1fu;                // not one of the reasons that waiting cannot change
    Console console(script);
    CHECK(console.start());
    const auto c = connectAsTheSessionSource(console, {});
    CHECK(!c.signedIn);
    CHECK(c.tries >= 2 && c.tries <= 8);
    CHECK(c.lastApplicationReason == 0x80108b1fu);
}

}  // namespace

int main() {
    if (!initializeChiaki().ok) { std::printf("FAIL chiaki_lib_init\n"); return 1; }
    if (!portsFree()) {
        std::printf("SKIPPED: UDP 9302 or TCP 9295 is in use on this machine (a console's ports); nothing was tested\n");
        return 0;
    }
    struct Case { const char* name; void (*run)(); };
    const Case cases[] = {
        {"an awake console is connected to at once", awakeConsoleIsConnectedToAtOnce},
        {"a console in rest mode is woken and waited for", consoleInRestModeIsWokenAndWaitedFor},
        {"a wake that is lost is sent again", aWakeThatIsLostIsSentAgain},
        {"a console that does not wake is given up", aConsoleThatDoesNotWakeIsGivenUp},
        {"a silent address gets one wake and the session is tried", aSilentAddressGetsOneWakeAndTheSessionIsTried},
        {"a pairing without a key starts the session as before", aPairingWithoutAKeyStartsTheSessionAsBefore},
        {"stop ends the wait at once", stopEndsTheWaitAtOnce},
        {"a sleeping console with a PIN typed before connecting", aSleepingConsoleWithAPinTypedBeforeConnecting},
        {"a session port that answers too early is tried again", aSessionPortThatAnswersTooEarlyIsTriedAgain},
        {"the PIN is asked for when none was typed", thePinIsAskedForWhenNoneWasTyped},
        {"a wrong PIN is not repeated and the right one is taken", aWrongPinIsNotRepeatedAndTheRightOneIsTaken},
        {"a wrong PIN with no answer stays asked and is never sent again", aWrongPinWithNoAnswerStaysAskedAndIsNeverSentAgain},
        {"a pairing the console refuses is not tried again", aPairingTheConsoleRefusesIsNotTriedAgain},
        {"an answer nobody knows is tried again for a bounded time", anAnswerNobodyKnowsIsTriedAgainForABoundedTime},
    };
    for (const auto& c : cases) {
        const int before = failures;
        const auto began = nowMs();
        c.run();
        std::printf("%s %s (%lld ms)\n", failures == before ? "ok  " : "FAIL", c.name, static_cast<long long>(nowMs() - began));
        std::fflush(stdout);
    }
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
