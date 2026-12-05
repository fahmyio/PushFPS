#include "veyra/source/RemotePlaySessionSource.h"
#include "veyra/Log.h"
#include "veyra/remoteplay/StreamRecovery.h"
#include "veyra/remoteplay/PushRetryWait.h"
#include "veyra/remoteplay/PushConsoleWake.h"
#include "veyra/engine/MicrophoneCapture.h"
#include <array>
#include <cmath>
#include <format>
#include <algorithm>
extern "C" {
#include <libavutil/frame.h>
}
namespace veyra::source {
namespace {
// PushFPS voice chat: the shared microphone (48 kHz float stereo, after the streaming mixer's filters) cut
// into the 10 ms 16-bit blocks Chiaki's Opus encoder takes. Runs on the microphone thread.
struct ConsoleMicrophone final : engine::MicrophoneSink {
    explicit ConsoleMicrophone(RemotePlaySource& s):source(s){}
    void microphonePcm(const float* stereo,size_t frames,int64_t) override {
        for(size_t i=0;i<frames*2;++i){
            block[fill++]=static_cast<std::int16_t>(std::lrint(std::clamp(stereo[i],-1.0f,1.0f)*32767.0f));
            if(fill==block.size()){source.submitMicrophone(block.data());fill=0;}
        }
    }
    RemotePlaySource& source;
    std::array<std::int16_t,960> block{};
    size_t fill=0;
};
}
RemotePlaySessionSource::RemotePlaySessionSource():frameEvent_(CreateEventW(nullptr,FALSE,FALSE,nullptr)){}
RemotePlaySessionSource::~RemotePlaySessionSource(){close();if(frameEvent_)CloseHandle(static_cast<HANDLE>(frameEvent_));}
bool RemotePlaySessionSource::connect(RemotePlayConnectDesc desc) {
    close();
    microphoneMuted_.store(false); microphoneLive_.store(false);   // a new session starts unmuted (PushFPS voice chat)
    { std::lock_guard lock(mutex_); initialized_=started_=failed_=false; skipped_=publishedSequence_=0; recovery_={}; startup_={}; rates_={}; feedback_={}; controllers_.clear(); controllers_.resetStats(); snapshot_={}; }
    owner_=std::jthread([this, request=std::move(desc)](std::stop_token stop) mutable { run(stop,std::move(request)); });
    std::unique_lock lock(mutex_);
    ready_.wait(lock,[&]{return initialized_;});
    info_=publishedInfo_;
    return started_;
}
void RemotePlaySessionSource::run(std::stop_token stop, RemotePlayConnectDesc desc) {
    alive_.store(true);
    RemotePlaySource source;
    // PushFPS (remoteplay/PushSessionPace.h): a picture that arrives ends the owner's wait.
    source.onVideoArrival([bell=bell_]{bell->ring();});
    remoteplay::StreamRecovery recovery;
    bool repeatedTestDisconnect=false;
    const auto milliseconds=[] {return remoteplay::monotonic100ns()/10000;};
    // PushFPS (remoteplay/PushWake.h): a connection the user started wakes a console that is in rest mode, gives
    // one that is still starting more than one try, and keeps a sign-in PIN for the moment the console asks.
    remoteplay::wake::PinDesk pinDesk;
    remoteplay::wake::Startup startup;
    bool everConnected=false,pinAsking=false,pinWrong=false;
    if(!desc.loginPin.empty()){pinDesk.typed(desc.loginPin);remoteplay::wake::wipe(desc.loginPin);}
    // Every pass of either loop. A PIN the user typed goes to the desk; the desk hands one out when the console
    // asks, once: a wrong PIN is never repeated at the console, and the user is told and asked instead.
    const auto signIn=[&](RemotePlaySource& session,remoteplay::SessionState state){
        std::string typed;
        {std::lock_guard lock(mutex_);typed.swap(pin_);}
        if(!typed.empty()){pinDesk.typed(typed);remoteplay::wake::wipe(typed);}
        const bool consoleAsks=state==remoteplay::SessionState::LoginPinRequired;
        if(consoleAsks){
            // Only while the console waits (no stream runs then): the backend's snapshot also reads the packet statistics.
            const auto counts=session.nativeSnapshot();
            std::string pin=pinDesk.step(counts.loginPinRequests,counts.loginPinRejected);
            if(!pin.empty()){
                const auto r=session.submitLoginPin(pin);remoteplay::wake::wipe(pin);
                log::info("remoteplay",std::format("sign-in PIN handed to the console ok={} code={} request={} refusedBefore={}",r.ok,r.code,counts.loginPinRequests,counts.loginPinRejected));
            }
        }
        const bool asking=consoleAsks&&pinDesk.asking(),wrong=consoleAsks&&pinDesk.wrong();
        if(asking!=pinAsking||wrong!=pinWrong){
            pinAsking=asking;pinWrong=wrong;
            log::info("remoteplay",std::format("sign-in PIN: asking the user={} refused by the console={}",asking,wrong));
            std::lock_guard lock(mutex_);startup_.pinAsking=asking;startup_.pinWrong=wrong;
        }
    };
    // The sentence for a connection that ended for good. One format string with the sentence as its first
    // slot: the interface's translator matches it whole (a sentence with the codes appended to it matched
    // nothing, and the error stayed in Chinese in every language).
    const auto failureText=[&](bool controlOnly,const remoteplay::NativeSnapshot& native,const remoteplay::SessionInbox::Snapshot& snapshot){
        const auto why=remoteplay::wake::why(native.lastQuitReason,native.applicationReason,everConnected);
        const wchar_t* text=snapshot.state==remoteplay::SessionState::LoginPinRequired?L"等待 PS5 登录 PIN 超时，请重新连接。"
            :native.startupRetryAllowed?L"PS5 仍被串流会话占用，请结束其他串流或稍后重试；无需重新配对。"
            :!controlOnly&&why==remoteplay::wake::Why::WentToRest?L"PS5 已进入待机模式或已关机，串流已结束。再点“连接”可以唤醒它。"
            :!controlOnly&&why==remoteplay::wake::Why::NoAnswer?L"PS5 没有回应。请确认它已开机或处于待机模式，并和这台电脑在同一网络。要从待机模式唤醒，PS5 的“设定 → 系统 → 省电 → 待机模式中可使用的功能”里需要打开“与互联网保持连接”和“启动可通过网络打开PS5”。"
            :!native.automaticRetryAllowed?L"PS5 已结束或拒绝串流，请检查主机状态后重新连接。"
            :controlOnly?L"PS5 手柄控制没有恢复，请检查主机及网络后重新打开；无需重新配对。":L"PS5 串流未恢复，请检查主机及网络后点击连接；无需重新配对。";
        return std::format(L"{}（终止码 {} / 错误 {}）",text,native.lastQuitReason,snapshot.errorCode);
    };
    // Keep the existing in-memory credentials only for this user-started run.
    // Their move-only destructor wipes them; never reread another saved profile.
    for(;;){
    if(desc.wakeConsole&&!everConnected){
        // PushFPS: is the console awake? connect() returns first and the engine waits on read(), so that Stop is
        // taken at once however long the console needs to start.
        {std::lock_guard lock(mutex_);if(!initialized_){started_=true;initialized_=true;}}
        ready_.notify_all();
        const auto woke=remoteplay::wakeConsoleAndWait(desc.request,stop,[this]{
            std::lock_guard lock(mutex_);startup_.message=L"PS5 处于待机模式，正在唤醒…";});
        log::info("remoteplay-wake",std::format("try={} outcome={} searches={} wakes={} waitedMs={} setupError={} cancelled={} (outcome: 1 awake, 2 woken from rest mode, 3 no answer, 4 still in rest mode)",
            startup.open()?startup.tries():1u,int(woke.outcome),woke.searches,woke.wakes,woke.elapsedMs,woke.error,woke.cancelled));
        if(stop.stop_requested())break;
        if(woke.outcome==remoteplay::wake::Plan::Outcome::StillAsleep){
            std::lock_guard lock(mutex_);failed_=true;startup_={};recovery_.active=false;
            recovery_.message=L"PS5 仍在待机模式，没有被唤醒。请确认 PS5 的“设定 → 系统 → 省电 → 待机模式中可使用的功能”里打开了“启动可通过网络打开PS5”，或先按一下 PS5 的电源键再连接。";
            break;
        }
        if(!startup.open())startup.begin(milliseconds());
        if(woke.outcome==remoteplay::wake::Plan::Outcome::Woken)startup.woke(milliseconds());
        std::lock_guard lock(mutex_);startup_.message.clear();
    }
    recovery.beginAttempt(milliseconds());
    bool retry=false;
    // PushFPS: this try ended before the console connected and is made again (remoteplay/PushWake.h, Startup).
    bool retryStartup=false;
    // RP_IN_USE needs its own, much longer backoff: the console keeps the old
    // session slot for roughly twenty seconds after it ends.
    bool retryWasRpInUse=false;
    // PushFPS: a stream that was playing and broke off (remoteplay/PushRetryWait.h): the console is still
    // letting that session go, and a retry within ~20 s is refused with error 2004.
    bool retryAfterLive=false;
    uint64_t receivedBase=0,droppedBase=0;
    {std::lock_guard lock(mutex_);receivedBase=rates_.received;droppedBase=rates_.ingressDropped;}
    std::jthread feeder;
    std::jthread monitor;
    // PushFPS voice chat: attached once the console is connected, detached before the source closes.
    std::shared_ptr<ConsoleMicrophone> microphone;
    bool microphoneTried=false,microphoneOn=false;
    try {
        const bool ok=source.connect(desc);
        pinDesk.sessionBegan();
        if(!ok){retryWasRpInUse=source.nativeSnapshot().startupRetryAllowed;retryAfterLive=false;retry=recovery.poll(milliseconds(),false,true)==remoteplay::StreamRecovery::Action::Reconnect;}
        {std::lock_guard lock(mutex_);publishedInfo_=source.info();if(!initialized_)started_=ok;failed_=!ok&&!retry;initialized_=true;telemetryInbox_=source.telemetryInbox();
            if(failed_)recovery_.message=desc.controlOnly?L"PS5 手柄控制连接失败，请检查主机及网络；已保存的配对无需重输。":L"PS5 串流连接失败，请检查主机及网络；已保存的配对无需重输。";}
        ready_.notify_all();
        if(ok&&desc.controlOnly) {
            // PS5 手柄控制: the capture card is the picture. No decoder, no WASAPI,
            // no mailbox: the backend counts and drops the console's keepalive
            // video, and that count is the progress StreamRecovery watches.
            log::info("remoteplay-control",std::format("controller-only session attempt={} keepalive={}x{}@{} {} kbps (dropped on receipt; the console still sends it)",recovery.reconnects(),desc.request.video.width,desc.request.video.height,desc.request.video.fps,desc.request.video.bitrateKbps));
            // PushFPS (remoteplay/PushSessionPace.h): a state that is handed in is sent at this loop's next pass,
            // and the pass begins when it is handed in: the wait below ends on the bell the interface rings. The
            // loop used to send one state every 4 ms off a timer of its own, whenever the state had come.
            remoteplay::pace::Pace padPace;
            auto nextLog=std::chrono::steady_clock::now(),rateStart=nextLog;
            uint64_t previousReceived=receivedBase,lastVideo=0;
            bool connectedLogged=false;
            while(!stop.stop_requested()) {
                auto now=std::chrono::steady_clock::now();
                {
                    const auto padNow=remoteplay::monotonic100ns();
                    remoteplay::ControllerState controller;bool send=false;
                    {std::lock_guard lock(mutex_);
                        if(padPace.due(padNow,controllers_.pending())){controller=takeControllerLocked(padNow);padPace.taken(padNow);send=true;}}
                    if(send){const auto r=source.submitController(controller);
                        if(!r.ok)log::warn("remoteplay",std::format("{} code={}",r.operation,r.code));}
                }
                const auto native=source.nativeSnapshot();
                const auto snapshot=source.sessionSnapshot();
                signIn(source,snapshot.state);
                if(native.connected)everConnected=true;
                if(now>=nextLog){nextLog=now+std::chrono::seconds(1);
                    log::info("remoteplay-transport",std::format("attempt={} connected={} videoCallbacks={} audioCallbacks={} packetWindowReceived={} packetWindowLost={} upstreamWarnings={} upstreamErrors={} transportErrors={} quitReason={} apiError={} (controller-only; media dropped on receipt)",recovery.reconnects(),native.connected,native.videoCallbacks,native.audioCallbacks,native.packetReceived,native.packetLost,native.warnings,native.errors,native.transportErrors,native.lastQuitReason,native.lastApiError));}
                if(native.connected&&!connectedLogged){connectedLogged=true;log::info("remoteplay-control","console connected; controller channel open");}
                {std::lock_guard lock(mutex_);snapshot_=snapshot;feedback_.merge(source.takeFeedback());
                    rates_.received=receivedBase+native.videoCallbacks;
                    const double elapsed=std::chrono::duration<double>(now-rateStart).count();
                    if(elapsed>=1){rates_.receivedFps=double(rates_.received-previousReceived)/elapsed;rates_.ready=true;previousReceived=rates_.received;rateStart=now;}
                }
                if(native.videoCallbacks>lastVideo) {
                    lastVideo=native.videoCallbacks;
                    if(recovery.frame(milliseconds()))log::info("remoteplay-recovery",std::format("retry allowance renewed after 30s continuous keepalive; lifetimeAttempts={}",recovery.reconnects()));
                    std::lock_guard lock(mutex_);recovery_.active=false;recovery_.message.clear();
                } else {
                    // Keyframe actions are ignored: there is no decoder to repair.
                    const auto action=recovery.poll(milliseconds(),snapshot.state==remoteplay::SessionState::LoginPinRequired,snapshot.state==remoteplay::SessionState::Failed,native.automaticRetryAllowed,native.startupRetryAllowed);
                    if(action==remoteplay::StreamRecovery::Action::Reconnect){retryWasRpInUse=native.startupRetryAllowed;retryAfterLive=native.connected;retry=true;break;}
                    if(action==remoteplay::StreamRecovery::Action::Fail){
                        log::error("remoteplay-recovery",std::format("controller-only recovery stopped attempts={} quitReason={} error={}",recovery.reconnects(),native.lastQuitReason,snapshot.errorCode));
                        std::lock_guard lock(mutex_);failed_=true;recovery_.active=false;
                        recovery_.message=failureText(true,native,snapshot);break;
                    }
                }
                // Until a state is handed in, or the queue's own check is due. A timeout here can be as coarse as
                // Windows' timer (15.6 ms when nothing has raised it); a state never waits for one, it rings.
                bell_->wait(std::chrono::microseconds(remoteplay::pace::kIdle100ns/10));
            }
        } else if(ok) {
            monitor=std::jthread([this,inbox=source.telemetryInbox()](std::stop_token cancel){
                while(!cancel.stop_requested()){
                    const auto s=inbox->snapshot();const auto now=remoteplay::monotonic100ns();
                    const auto age=[&](auto stamp){return stamp>0?double(now-stamp)/10000:-1.0;};
                    // PushFPS: why the queue was emptied (each recovery once, by what started it), and the
                    // controller queue as counts. The picture freezes from a recovery until the next keyframe.
                    std::string causes;
                    for(std::size_t i=0;i<s.video.causes.size();++i)if(s.video.causes[i]){
                        if(!causes.empty())causes+=',';
                        causes+=remoteplay::recoveryCauseName(remoteplay::RecoveryCause(i));causes+=':';causes+=std::to_string(s.video.causes[i]);
                    }
                    if(causes.empty())causes="none";
                    const auto input=controllerStats();
                    log::info("remoteplay-progress",std::format("state={} received={} decoded={} inputFps={:.1f} decodeFps={:.1f} videoMbps={:.3f} receiveAgeMs={:.1f} decodeAgeMs={:.1f} decodeBusyMs={:.1f} queue={} waitingIdr={} idrRequests={} errors={} recoveries={} causes={} droppedQueued={} queuePeak={} queuePeakAgeMs={:.1f} readerClockBehind={} controller: states={} merged={} expired={} overflows={} silences={} peakPending={} peakAgeMs={:.1f} (complete-video callback; not network latency)",int(s.state),s.video.accessUnits,s.decodedFrames,s.receivedFps,s.decodedFps,s.videoMbps,age(s.lastVideo100ns),age(s.lastDecoded100ns),age(s.decodeStarted100ns),s.video.depth,s.video.waitingForIdr,s.video.idrRequests,s.errorCode,
                        s.video.recoveries,causes,s.video.droppedQueued,s.video.highWaterDepth,double(s.video.highWaterAge100ns)/10000,s.video.readerClockBehind,
                        input.states,input.merged,input.expired,input.overflows,input.silences,input.highWaterPending,double(input.highWaterAge100ns)/10000));
                    for(int i=0;i<10&&!cancel.stop_requested();++i)std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            });
            WAVEFORMATEX format{}; format.wFormatTag=WAVE_FORMAT_IEEE_FLOAT;format.nChannels=2;
            format.nSamplesPerSec=48000;format.wBitsPerSample=32;format.nBlockAlign=8;format.nAvgBytesPerSec=384000;
            audio_.setMeasuredVideoDelay(true); // PushFPS 4.5.3: our PTS are estimates; sync on the measured delay
            if(audio_.configure(format)&&audio_.start()) {
                // Separate from both decoder and GPU owners. Source is closed
                // only after this reader and the WASAPI owner have joined.
                feeder=std::jthread([this,&source](std::stop_token cancel){
                    try {
                        float pcm[960]; double next=-1;
                        while(!cancel.stop_requested()) {
                            double pts=0;const auto count=source.pullAudio(pcm,480,&pts);
                            if(count) {
                                const bool gap=next>=0&&std::abs(pts-next)>0.5;
                                if(!audio_.push(pcm,count*2*sizeof(float),pts,gap))
                                    log::warn("remoteplay-audio","PCM queue rejected block");
                                next=pts+1000.0*double(count)/48000;
                            } else std::this_thread::sleep_for(std::chrono::milliseconds(2));
                        }
                    } catch(const std::exception& e) {log::error("remoteplay-audio",e.what());}
                });
            } else log::error("remoteplay-audio","output initialization failed; video remains available");
            auto lastFrame=std::chrono::steady_clock::now();
            // PushFPS (remoteplay/PushSessionPace.h): a state that waits goes out at the next pass, not at the
            // next 4 ms mark.
            remoteplay::pace::Pace padPace;
            auto rateStart=lastFrame;uint64_t previousReceived=receivedBase,previousDecoded=0;
            {std::lock_guard lock(mutex_);previousDecoded=rates_.decoded;}
            auto nextNativeLog=lastFrame;
            remoteplay::NativeSnapshot native;
            bool firstFrame=true;
            wchar_t disconnectAfter[24]{};uint64_t testDisconnectFrames=0;bool testDisconnected=false;
            if(!recovery.reconnects()&&GetEnvironmentVariableW(L"VEYRA_TEST_REMOTEPLAY_DISCONNECT_AFTER_FRAMES",disconnectAfter,24))testDisconnectFrames=std::clamp<uint64_t>(_wtoi64(disconnectAfter),60,3600);
            while(!stop.stop_requested()) {
                const auto now=std::chrono::steady_clock::now();
                if(!desc.request.viewOnly) {
                    const auto padNow=remoteplay::monotonic100ns();
                    remoteplay::ControllerState controller;bool send=false;
                    {std::lock_guard lock(mutex_);
                        if(padPace.due(padNow,controllers_.pending())){controller=takeControllerLocked(padNow);padPace.taken(padNow);send=true;}}
                    if(send){const auto r=source.submitController(controller);
                        if(!r.ok)log::warn("remoteplay",std::format("{} code={}",r.operation,r.code));}
                }
                pipeline::FramePacket packet; const AVFrame* frame=nullptr;
                const auto result=source.read(packet,&frame);
                auto feedback=source.takeFeedback();
                const auto snapshot=source.sessionSnapshot();
                signIn(source,snapshot.state);
                // PushFPS: the console connected. From here a broken stream is the stream's own recovery, and
                // a console that goes to rest is left to rest.
                if(!everConnected&&(snapshot.state==remoteplay::SessionState::WaitingFirstFrame||snapshot.state==remoteplay::SessionState::Streaming)){
                    everConnected=true;startup.over();
                    std::lock_guard lock(mutex_);startup_.message.clear();
                }
                if(now>=nextNativeLog||result==SourceReadStatus::Error){native=source.nativeSnapshot();nextNativeLog=now+std::chrono::seconds(1);
                    log::info("remoteplay-transport",std::format(
                        "attempt={} connected={} videoCallbacks={} audioCallbacks={} callbackRejected={} "
                        "packetWindowReceived={} packetWindowLost={} upstreamWarnings={} upstreamErrors={} "
                        "transportErrors={} assemblyErrors={} quitReason={} apiError={} "
                        "queueRecoveries={} queueHighWater={} queueDropped={} waitingIdr={} (upstream resetting packet window; not cumulative UDP)",
                        recovery.reconnects(),native.connected,native.videoCallbacks,native.audioCallbacks,native.callbackRejected,
                        native.packetReceived,native.packetLost,native.warnings,native.errors,native.transportErrors,
                        native.assemblyErrors,native.lastQuitReason,native.lastApiError,
                        snapshot.video.recoveries,snapshot.video.highWaterDepth,snapshot.video.dropped,snapshot.video.waitingForIdr));}
                // PushFPS voice chat. `native` is read once a second: soon enough to open the microphone.
                if(desc.microphone&&!desc.controlOnly&&desc.attachMicrophone&&desc.detachMicrophone&&!microphoneTried&&native.connected){
                    microphoneTried=true;
                    const bool muted=microphoneMuted_.load();
                    const auto r=source.setMicrophone(!muted);
                    if(r.ok){microphone=std::make_shared<ConsoleMicrophone>(source);desc.attachMicrophone(microphone);microphoneOn=!muted;}
                    microphoneLive_.store(r.ok&&microphoneOn);
                    log::info("remoteplay-microphone",std::format("{} ok={} code={} live={}",r.operation,r.ok,r.code,r.ok&&microphoneOn));
                }
                // Every pass, not once a second: a mute takes effect at once.
                if(microphone&&microphoneOn==microphoneMuted_.load()){
                    microphoneOn=!microphoneOn;
                    const auto r=source.setMicrophone(microphoneOn);
                    microphoneLive_.store(microphoneOn&&r.ok);
                    log::info("remoteplay-microphone",std::format("{} live={} ok={} code={}",r.operation,microphoneOn,r.ok,r.code));
                }
                {std::lock_guard lock(mutex_);snapshot_=snapshot;feedback_.merge(std::move(feedback));
                    rates_.received=receivedBase+snapshot.video.accessUnits;rates_.ingressDropped=droppedBase+snapshot.video.dropped;
                    const double elapsed=std::chrono::duration<double>(now-rateStart).count();
                    if(elapsed>=1){rates_.receivedFps=double(rates_.received-previousReceived)/elapsed;
                        rates_.decodedFps=double(rates_.decoded-previousDecoded)/elapsed;rates_.ready=true;
                        previousReceived=rates_.received;previousDecoded=rates_.decoded;rateStart=now;}
                }
                if(result==SourceReadStatus::Frame && frame) {
                    packet.sourceEpoch+=uint64_t(recovery.reconnects())<<32;
                    if(firstFrame&&recovery.reconnects())packet.flags|=static_cast<pipeline::FrameFlags>(pipeline::FrameFlagBits::Discontinuity);
                    if(firstFrame&&recovery.reconnects())log::info("remoteplay-recovery",std::format("reconnected attempt={} first decoded frame; reset video history and audio clock",recovery.reconnects()));
                    firstFrame=false;
                    publishDecoded(frame,packet,source.info());
                    lastFrame=now;
                    const bool renewed=recovery.frame(milliseconds());
                    if(renewed){
                        log::info("remoteplay-recovery",std::format("retry allowance renewed after 30s continuous decoded progress; lifetimeAttempts={}",recovery.reconnects()));
                        if(!repeatedTestDisconnect&&GetEnvironmentVariableW(L"VEYRA_TEST_REMOTEPLAY_REPEAT_OUTAGE",nullptr,0)){
                            repeatedTestDisconnect=true;const auto r=source.disconnectTransportForTest();
                            log::warn("remoteplay-recovery-test",std::format("second owned transport stop after renewal ok={} code={}",r.ok,r.code));
                        }
                    }
                    {std::lock_guard lock(mutex_);recovery_.active=false;recovery_.message.clear();}
                    if(testDisconnectFrames&&!testDisconnected&&snapshot.decodedFrames>=testDisconnectFrames){
                        testDisconnected=true;const auto r=source.disconnectTransportForTest();
                        log::warn("remoteplay-recovery-test",std::format("injected owned transport stop ok={} code={} (no console power command)",r.ok,r.code));
                    }
                } else {
                    const auto action=recovery.poll(milliseconds(),snapshot.state==remoteplay::SessionState::LoginPinRequired,result==SourceReadStatus::Error,native.automaticRetryAllowed,native.startupRetryAllowed);
                    if(action==remoteplay::StreamRecovery::Action::Keyframe){
                        source.recoverVideo();log::warn("remoteplay-recovery",std::format("request keyframe; received={} decoded={} videoCallbacks={} rejected={} packetReceived={} packetLost={}",snapshot.video.accessUnits,snapshot.decodedFrames,native.videoCallbacks,native.callbackRejected,native.packetReceived,native.packetLost));
                        std::lock_guard lock(mutex_);recovery_.active=true;recovery_.message=L"画面中断，正在请求关键帧恢复…";
                    }else if(action==remoteplay::StreamRecovery::Action::Reconnect){retryWasRpInUse=native.startupRetryAllowed;retryAfterLive=!firstFrame||native.connected;retry=true;break;}
                    else if(action==remoteplay::StreamRecovery::Action::Fail){
                        // PushFPS (remoteplay/PushWake.h): the session ended before the console connected, with what
                        // a console that is still starting (or just going to rest) says: asked again, for a bounded time.
                        if(!everConnected&&snapshot.state==remoteplay::SessionState::Failed&&
                            startup.again(milliseconds(),native.lastQuitReason,native.applicationReason)){retryStartup=true;retry=true;break;}
                        log::error("remoteplay-recovery",std::format("recovery stopped attempts={} startupTries={} quitReason={} applicationReason={:#x} error={}",recovery.reconnects(),startup.tries(),native.lastQuitReason,native.applicationReason,snapshot.errorCode));
                        std::lock_guard lock(mutex_);failed_=true;recovery_.active=false;
                        recovery_.message=failureText(false,native,snapshot);break;
                    }
                    // PushFPS (remoteplay/PushSessionPace.h): until a picture arrives or a controller state is
                    // handed in, a millisecond at most. It was a sleep of a millisecond whatever arrived.
                    bell_->wait(std::chrono::milliseconds(1));
                }
            }
        }
    } catch(const std::exception& e) {
        log::error("remoteplay",e.what());
        retry=false;
        {std::lock_guard lock(mutex_);failed_=true;initialized_=true;recovery_.message=L"PS5 串流处理异常，已停止自动恢复，请查看日志。";}
        ready_.notify_all();
    }
    if(retry&&retryStartup&&!stop.stop_requested()){
        // Not "recovering": nothing has played yet. The console is given a moment and asked again.
        std::lock_guard lock(mutex_);
        startup_.message=L"PS5 还没有准备好，正在重试连接…";startup_.pinAsking=startup_.pinWrong=false;
        latest_.reset();controllers_.clear();feedback_={};
    }else if(retry&&!stop.stop_requested()){
        std::lock_guard lock(mutex_);
        recovery_={true,recovery.episodeRetries(),retryWasRpInUse
            ?std::format(L"PS5 正在释放上一个串流会话，等待后自动重试（{}/3）…",recovery.episodeRetries())
            :retryAfterLive?std::format(L"串流中断。PS5 需要先释放上一个会话，{} 秒后重新连接（{}/3）…",
                remoteplay::retryWaitSeconds(remoteplay::RetryKind::AfterLive,recovery.episodeRetries()),recovery.episodeRetries())
            :desc.controlOnly?std::format(L"PS5 手柄控制中断，正在重新连接（{}/3）…",recovery.episodeRetries())
            :std::format(L"串流中断，正在重新连接（{}/3）…",recovery.episodeRetries())};
        latest_.reset();controllers_.clear();feedback_={};
    }
    log::info("remoteplay-recovery",std::format("teardown begin attempt={} retry={} cancelled={}",recovery.reconnects(),retry,stop.stop_requested()));
    if(monitor.joinable()){monitor.request_stop();monitor.join();}
    if(feeder.joinable()){feeder.request_stop();feeder.join();}
    // Synchronous: no microphone block reaches the backend after this returns (MicrophoneCapture.cpp).
    microphoneLive_.store(false);
    if(microphone){desc.detachMicrophone(microphone.get());microphone.reset();}
    audio_.stop();
    source.close();
    log::info("remoteplay-recovery",std::format("teardown complete attempt={}",recovery.reconnects()));
    if(!retry||stop.stop_requested())break;
    if(retryStartup){
        pinAsking=pinWrong=false;
        log::warn("remoteplay-wake",std::format("the console did not take the session yet; try {} follows in {} ms (it is asked whether it is awake again first)",startup.tries(),startup.waitMs()));
        for(std::int64_t waited=0;waited<startup.waitMs()&&!stop.stop_requested();waited+=50)std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if(stop.stop_requested())break;
        continue;
    }
    log::warn("remoteplay-recovery",std::format("old session joined; reconnect={} using existing in-memory pairing",recovery.reconnects()));
    // Interruptible backoff; manual Stop prevents the next start. The console
    // keeps the previous session slot for ~20 s after it ends, so an RP_IN_USE
    // refusal gets 10/20/40 s instead of the generic 1/2/4 s: the short budget
    // spent all three retries inside that window (field log 2026-09-17: three
    // refusals in 11 s, while a 25 s wait reconnected fine).
    const auto retryKindNow=remoteplay::retryKind(retryWasRpInUse,retryAfterLive);
    const unsigned backoffSeconds=remoteplay::retryWaitSeconds(retryKindNow,recovery.episodeRetries());
    if(retryKindNow==remoteplay::RetryKind::AfterLive)log::warn("remoteplay-recovery",std::format("live session ended; waiting {}s for the PS5 to release it before retry {}/3",backoffSeconds,recovery.episodeRetries()));
    if(retryWasRpInUse)log::warn("remoteplay-recovery",std::format("PS5 still holds the previous session; waiting {}s before retry {}/3",backoffSeconds,recovery.episodeRetries()));
    for(unsigned i=0;i<backoffSeconds*20&&!stop.stop_requested();++i)std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if(stop.stop_requested())break;
    }
    {std::lock_guard lock(mutex_);recovery_.active=false;}
    // run() has no early return: the owner loop and its retries are over.
    alive_.store(false);
}
void RemotePlaySessionSource::publishDecoded(const AVFrame* frame,pipeline::FramePacket packet,const SourceInfo& info){
    auto* cloned=av_frame_clone(frame);if(!cloned)throw std::bad_alloc();
    Frame item{std::shared_ptr<AVFrame>(cloned,[](AVFrame* p){av_frame_free(&p);}),packet,info};
    std::lock_guard lock(mutex_);
    item.packet.sequence=++publishedSequence_;
    ++rates_.decoded;
    // PushFPS 4.1: when this frame arrived, for the sound sync to ask about once it is shown.
    if(!packet.pts.isUnknown()&&packet.pts.den==10000000)presented_.note(packet.pts.num,packet.arrivalHost100ns);
    if(latest_){++skipped_;item.packet.flags|=latest_->packet.flags;
        item.packet.flags|=static_cast<pipeline::FrameFlags>(pipeline::FrameFlagBits::Drop);}
    latest_=std::move(item);
    // PushFPS: for an engine that waits on frameEvent() (engine/PushStreamPhase.h), the wait ends here.
    if(frameEvent_)SetEvent(static_cast<HANDLE>(frameEvent_));
}
void RemotePlaySessionSource::videoPresented(double pts,int64_t host,bool sourceFrame){
    if(!sourceFrame)return;
    std::optional<int64_t> arrival;
    {std::lock_guard lock(mutex_);arrival=presented_.find(static_cast<int64_t>(std::llround(pts*10000.0)));}
    audio_.videoPresented(pts,host,arrival);
}
SourceReadStatus RemotePlaySessionSource::read(pipeline::FramePacket& packet,const AVFrame** frame) {
    if(frame)*frame=nullptr;
    std::lock_guard lock(mutex_);
    if(failed_)return SourceReadStatus::Error;
    if(!latest_)return started_?SourceReadStatus::Waiting:SourceReadStatus::Error;
    packet=latest_->packet;info_=latest_->info;view_=std::move(latest_->frame);latest_.reset();
    if(frame)*frame=view_.get();return SourceReadStatus::Frame;
}
void RemotePlaySessionSource::close() noexcept {
    if(owner_.joinable()){owner_.request_stop();owner_.join();}
    std::lock_guard lock(mutex_);latest_.reset();view_.reset();info_={};started_=false;startup_={};
    SecureZeroMemory(pin_.data(),pin_.size());pin_.clear();
}
void RemotePlaySessionSource::controller(remoteplay::ControllerState state){
    bool fits=true;
    {std::lock_guard lock(mutex_);fits=controllers_.push(std::move(state),remoteplay::monotonic100ns());}
    bell_->ring();   // PushFPS (remoteplay/PushSessionPace.h): the owner sends it at once
    if(!fits)log::warn("remoteplay-input","Controller queue overflow; releasing before latest state");
}
remoteplay::ControllerState RemotePlaySessionSource::takeControllerLocked(remoteplay::HostTime now){return controllers_.take(now);}
remoteplay::ControllerQueue::Stats RemotePlaySessionSource::controllerStats()const{std::lock_guard lock(mutex_);return controllers_.stats();}
bool RemotePlaySessionSource::loginPin(std::string pin){
    std::lock_guard lock(mutex_);
    // PushFPS: only a running session takes it. It was stored whatever the session's state and never read.
    if(!alive_.load()||failed_){SecureZeroMemory(pin.data(),pin.size());return false;}
    SecureZeroMemory(pin_.data(),pin_.size());pin_=std::move(pin);return true;
}
remoteplay::SessionInbox::Snapshot RemotePlaySessionSource::sessionSnapshot()const{
    std::shared_ptr<const remoteplay::SessionInbox> inbox;{std::lock_guard lock(mutex_);inbox=telemetryInbox_;if(!inbox)return snapshot_;}
    return inbox->snapshot();
}
RemotePlaySessionSource::Rates RemotePlaySessionSource::rates()const{std::lock_guard lock(mutex_);return rates_;}
remoteplay::ControllerFeedback RemotePlaySessionSource::takeFeedback(){std::lock_guard lock(mutex_);auto result=std::move(feedback_);feedback_={};return result;}
uint64_t RemotePlaySessionSource::skipped()const{std::lock_guard lock(mutex_);return skipped_;}
}
