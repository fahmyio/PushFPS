// Interface language runtime (UiLanguage.h) against the real catalog.
#include "veyra/ui/UiLanguage.h"

#include <QCoreApplication>
#include <QLocale>
#include <cstdio>

namespace {
int failures = 0;
void expect(const QString& got, const QString& want, const char* what) {
    if (got == want) return;
    ++failures;
    std::printf("FAIL %s\n  got:  %s\n  want: %s\n", what, got.toUtf8().constData(), want.toUtf8().constData());
}
bool hasHan(const QString& s) {
    for (const QChar c : s) if (c.unicode() >= 0x4E00 && c.unicode() <= 0x9FFF) return true;
    return false;
}
} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    using namespace veyra::ui;

    // PushFPS: what a PS5 connection that ended says (source/RemotePlaySessionSource.cpp): one of these
    // sentences with its codes behind it. The codes used to be added to the sentence after it was formatted;
    // no entry matched the whole, and the message stayed in Chinese in every language.
    const QString ps5Endings[] = {
        QStringLiteral("等待 PS5 登录 PIN 超时，请重新连接。"),
        QStringLiteral("PS5 仍被串流会话占用，请结束其他串流或稍后重试；无需重新配对。"),
        QStringLiteral("PS5 已进入待机模式或已关机，串流已结束。再点“连接”可以唤醒它。"),
        QStringLiteral("PS5 没有回应。请确认它已开机或处于待机模式，并和这台电脑在同一网络。要从待机模式唤醒，PS5 的“设定 → 系统 → 省电 → 待机模式中可使用的功能”里需要打开“与互联网保持连接”和“启动可通过网络打开PS5”。"),
        QStringLiteral("PS5 已结束或拒绝串流，请检查主机状态后重新连接。"),
        QStringLiteral("PS5 手柄控制没有恢复，请检查主机及网络后重新打开；无需重新配对。"),
        QStringLiteral("PS5 串流未恢复，请检查主机及网络后点击连接；无需重新配对。"),
    };

    // PushFPS: these languages are machine-translated here (scripts/i18n), and upstream's own wording for them
    // is not ours. So the test asks that the word is translated in each language PushFPS offers, not which
    // word was chosen.
    for (const char* codeText : {"es", "fr", "de", "pt-BR", "ru", "nl", "it", "tr", "pl", "ar", "ko"}) {
        const auto code = QString::fromLatin1(codeText);
        expect(i18n::resolve(code), code, "explicit language");
        if (!i18n::apply(code)) return 1;
        const auto play = QCoreApplication::translate("Player", "播放");
        if (play.isEmpty() || play == QStringLiteral("播放")) { ++failures; std::printf("FAIL playback action not translated in %s\n", codeText); }
        // A PS5 ending reads in this language whole: the sentence and its codes, nothing of the source left.
        const auto codesAlone = i18n::text(QStringLiteral("PS5（终止码 12 / 错误 2012）"));
        for (const auto& ending : ps5Endings) {
            const auto shown = i18n::text(ending + QStringLiteral("（终止码 12 / 错误 2012）"));
            if (hasHan(shown) || !shown.contains(QStringLiteral("2012")) || shown.size() < codesAlone.size() + 8) {
                ++failures;
                std::printf("FAIL a PS5 ending is not translated in %s: %s\n", codeText, shown.toUtf8().constData());
            }
        }
    }

    expect(i18n::resolve(QStringLiteral("ja")), QStringLiteral("ja"), "explicit choice kept");
    if (!i18n::apply(QStringLiteral("en"))) { std::printf("FAIL catalog did not load\n"); return 1; }

    // Exact entry, through Qt's own translate() as qsTr()/tr() use it.
    expect(QCoreApplication::translate("Any", "导出完成"), QStringLiteral("Export finished"), "exact via translator");
    // Disambiguated entry, and the plain one beside it.
    expect(QCoreApplication::translate("Any", "关闭", "off"), QStringLiteral("Off"), "disambiguation");
    expect(QCoreApplication::translate("Any", "关闭"), QStringLiteral("Close"), "plain entry next to a disambiguated one");
    // std::format message from the engine: slots carried across.
    expect(i18n::text(QStringLiteral("主机搜索发生错误（5），详情见日志；可手填 IP。")),
           QStringLiteral("Host search hit an error (5); details in the log. You can enter the IP by hand."), "format pattern");
    // PushFPS: a PS5 ending with its codes; the second one has a "；" of its own and is still one message.
    expect(i18n::text(QStringLiteral("PS5 已进入待机模式或已关机，串流已结束。再点“连接”可以唤醒它。（终止码 12 / 错误 2012）")),
           QStringLiteral("The PS5 went into rest mode or was switched off, so the stream ended. Click Connect to wake it again. (exit code 12 / error 2012)"),
           "PS5 ending with its codes");
    expect(i18n::text(QStringLiteral("PS5 串流未恢复，请检查主机及网络后点击连接；无需重新配对。（终止码 2 / 错误 2002）")),
           QStringLiteral("PS5 streaming did not recover; check the console and network, then click Connect. No need to pair again. (exit code 2 / error 2002)"),
           "PS5 ending with a semicolon in it");
    // A message built from pieces joined by "；".
    expect(i18n::text(QStringLiteral("HDR 视频自动使用 HEVC Main10 编码；视频导出完成")),
           QStringLiteral("HDR video automatically uses HEVC Main10; Video export finished"), "segments");
    // A capture format label with a technical tag at the end.
    expect(i18n::text(QStringLiteral("1920 x 1080 @ 120.00 fps · NV12 · 原生 · 低延迟 [format 16]")),
           QStringLiteral("1920 x 1080 @ 120.00 fps · NV12 · Native · low latency [format 16]"), "tagged segment");
    // The presentation status (VideoPresenter) joins its pieces with " · "; each is its own entry.
    expect(i18n::text(QStringLiteral("英伟达低延迟：关 · 显示同步：自动 · 不撕裂，也不等待垂直同步（延迟最低）")),
           QStringLiteral("NVIDIA Low Latency: Off · Display sync: auto · no tearing and no VSync wait (lowest latency)"), "presentation status pieces");
    expect(i18n::text(QStringLiteral("英伟达低延迟不可用，当前使用低排队（详见日志） · 输出上限：关闭 · 垂直同步：屏幕队列 1 帧，读帧前等待刷新 · 显示同步：垂直同步")),
           QStringLiteral("NVIDIA Low Latency unavailable; using low queue depth (see the log) · Output cap: off · VSync: 1-frame display queue, waits for refresh before reading a frame · Display sync: VSync"),
           "presentation fallback status pieces");
    // Unknown text and paths come back unchanged.
    expect(i18n::text(QStringLiteral("D:/视频/我的片子.mkv")), QStringLiteral("D:/视频/我的片子.mkv"), "path untouched");

    // Korean is a PushFPS language since 4.2 (every text has its Korean): a saved "ko" is kept, and an
    // entry reads in Korean through Qt's own translate().
    expect(i18n::resolve(QStringLiteral("ko")), QStringLiteral("ko"), "Korean is offered");
    if (!i18n::apply(QStringLiteral("ko"))) { std::printf("FAIL catalog did not load for Korean\n"); return 1; }
    expect(QCoreApplication::translate("Any", "导出完成"), QStringLiteral("내보내기 완료"), "Korean via translator");
    expect(i18n::text(QStringLiteral("帧生成")), QStringLiteral("프레임 생성"), "Korean text()");
    i18n::apply(QStringLiteral("en"));
    expect(QCoreApplication::translate("Any", "导出完成"), QStringLiteral("Export finished"), "English after the other languages");

    i18n::apply(QStringLiteral("zh-CN"));
    expect(QCoreApplication::translate("Any", "导出完成"), QStringLiteral("导出完成"), "source language");
    expect(i18n::text(QStringLiteral("导出完成")), QStringLiteral("导出完成"), "source language text()");

    std::printf("ui i18n tests: %d failures\n", failures);
    return failures ? 1 : 0;
}
