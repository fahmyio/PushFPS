#pragma once
#include "RemotePlaySource.h"
#include "veyra/sink/CaptureAudioSession.h"
#include "veyra/remoteplay/ControllerQueue.h"
#include "veyra/remoteplay/PresentedArrivals.h"
#include "veyra/remoteplay/PushSessionPace.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace veyra::source {
// Network/decoder owner keeps consuming reference pictures while the GPU is
// busy. Only already-decoded presentation opportunities use the latest slot.
class RemotePlaySessionSource final : public IFrameSource {
public:
    RemotePlaySessionSource();
    ~RemotePlaySessionSource() override;
    RemotePlaySessionSource(const RemotePlaySessionSource&) = delete;
    RemotePlaySessionSource& operator=(const RemotePlaySessionSource&) = delete;
    // PushFPS: a Windows event (a HANDLE, auto reset; null if it could not be made) that is set whenever a
    // decoded picture is handed over for read(). With the PS5 stream's learned wait switched on
    // (engine/PushStreamPhase.h) the engine waits on it beside its own timer, as it waits on a capture card's,
    // so a picture is not left lying until the engine's next look.
    void* frameEvent() const noexcept { return frameEvent_; }
    bool connect(RemotePlayConnectDesc desc);
    // True while the owner loop, including its reconnect retries, still runs.
    bool alive() const { return alive_.load(); }
    bool failed() const { std::lock_guard lock(mutex_); return failed_; }
    bool open(const SourceOpenDesc&) override { return false; }
    const SourceInfo& info() const override { return info_; }
    SourceReadStatus read(pipeline::FramePacket&, const AVFrame**) override;
    bool seek(const pipeline::Rational&) override { return false; }
    void close() noexcept override;
    void controller(remoteplay::ControllerState state);
    // PushFPS: true when a running session took the PIN (it goes to the console now if it is asking, or when
    // it asks); false when no session is there to take it.
    bool loginPin(std::string pin);
    // PushFPS (remoteplay/PushWake.h): what the user is told while a connection starts. message: the console
    // is being woken, or is not taking sessions yet (empty: the plain "connecting"). pinAsking: the console
    // waits for a sign-in PIN nobody has typed. pinWrong: it refused the one that was sent.
    struct StartupStatus {std::wstring message;bool pinAsking=false,pinWrong=false;};
    StartupStatus startupStatus()const {std::lock_guard lock(mutex_);return startup_;}
    // PushFPS voice chat: any thread; the owner mutes or unmutes on its next pass. microphoneLive() says
    // whether the console hears this PC's microphone now.
    void microphoneMuted(bool muted) noexcept { microphoneMuted_.store(muted); }
    bool microphoneLive() const noexcept { return microphoneLive_.load(); }
    remoteplay::ControllerFeedback takeFeedback();
    remoteplay::SessionInbox::Snapshot sessionSnapshot() const;
    uint64_t skipped() const;
    struct Rates {uint64_t received=0,decoded=0,ingressDropped=0;double receivedFps=0,decodedFps=0;bool ready=false;};
    Rates rates() const;
    struct RecoveryStatus {bool active=false;unsigned attempts=0;std::wstring message;};
    RecoveryStatus recoveryStatus()const {std::lock_guard lock(mutex_);return recovery_;}
    sink::CaptureAudioState audioState() const { return audio_.snapshot(); }
    void setAudioGain(float value) { audio_.setGain(value); }
    void setAudioSync(unsigned mode, int offset) { audio_.setSync(mode, offset); }
    // PushFPS 4.1: sourceFrame = a frame the console sent (not a generated one). The sound sync is told
    // when that frame arrived, so a time line that runs late is not taken for picture delay
    // (remoteplay/PresentedArrivals.h); a generated frame says nothing about either and is left out.
    void videoPresented(double pts, int64_t host, bool sourceFrame = true);
    void videoReset(bool resetAudio=true) { audio_.videoReset(resetAudio); }
private:
    friend struct RemotePlaySessionSourceTestAccess;
    void publishDecoded(const AVFrame*,pipeline::FramePacket,const SourceInfo&);
    void run(std::stop_token, RemotePlayConnectDesc);
    remoteplay::ControllerState takeControllerLocked(remoteplay::HostTime now);
public:
    // PushFPS: counts only (how many states merged, expired, overflowed; the longest wait). Never a button or a stick.
    remoteplay::ControllerQueue::Stats controllerStats()const;
private:
    struct Frame { std::shared_ptr<AVFrame> frame; pipeline::FramePacket packet; SourceInfo info; };
    mutable std::mutex mutex_;
    std::condition_variable ready_;
    std::jthread owner_;
    std::atomic<bool> alive_{false};
    std::atomic<bool> microphoneMuted_{false}, microphoneLive_{false};
    bool initialized_=false, started_=false, failed_=false;
    std::optional<Frame> latest_;
    remoteplay::PresentedArrivals presented_;   // under mutex_
    std::shared_ptr<AVFrame> view_;
    SourceInfo info_, publishedInfo_;
    remoteplay::SessionInbox::Snapshot snapshot_;
    std::shared_ptr<const remoteplay::SessionInbox> telemetryInbox_;
    // PushFPS: what waits to be sent to the console, and the rules for it (remoteplay/ControllerQueue.h).
    remoteplay::ControllerQueue controllers_;
    // PushFPS (remoteplay/PushSessionPace.h): what ends the owner's wait between passes. Shared with the
    // callbacks that ring it, so none of them can ring something that is gone.
    std::shared_ptr<remoteplay::pace::Doorbell> bell_ = std::make_shared<remoteplay::pace::Doorbell>();
    void* frameEvent_ = nullptr;
    std::string pin_;
    uint64_t skipped_=0;
    Rates rates_;
    RecoveryStatus recovery_;
    StartupStatus startup_;   // under mutex_
    uint64_t publishedSequence_=0;
    remoteplay::ControllerFeedback feedback_;
    sink::CaptureAudioSession audio_;
};
}
