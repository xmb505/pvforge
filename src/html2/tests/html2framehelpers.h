#pragma once

// Shared by the Pvhtml test executables: bundle fixtures, request helpers and
// the small event-loop utilities they keep re-implementing. Split out of
// Html2Tests.cpp (issue #126 review) so both that binary and the P0 regression
// in the concurrency binary use the same fixtures without tripping the
// code-size ratchet.

#include "html2/HtmlFrameService.h"
#include "html2/PvhtmlRenderer.h"

#include "htmlcommon/HtmlBrowser.h"

#include <QColor>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QImage>
#include <QScopeGuard>
#include <QSize>
#include <QString>
#include <QTemporaryDir>
#include <QTextStream>
#include <QTimer>

#include <cstdlib>

namespace pvf::html2::test {

// Exit 77 is registered as CTest SKIP_RETURN_CODE; returning 0 made tests that
// need a browser look green while they had exercised nothing.
inline void requireChrome()
{
    static const bool available = !pvf::html::HtmlBrowser::detectExecutable().isEmpty();
    if (available)
        return;
    QTextStream(stdout) << "SKIP: no Chromium-based browser found\n";
    std::exit(77);
}

inline bool writeFile(const QString& path, const QByteArray& content)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    return file.write(content) == content.size();
}

inline void waitBriefly(int milliseconds)
{
    QEventLoop loop;
    QTimer::singleShot(milliseconds, &loop, &QEventLoop::quit);
    loop.exec(QEventLoop::ExcludeUserInputEvents);
}

inline void drainEvents()
{
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
}

// Polls `predicate` on the calling thread until it turns true or the timeout
// expires; returns the final value. The frameReady/frameFailed signal of a
// requestLowRes() is posted after its future finished, so tests wait for the
// signal instead of assuming one processEvents() already delivered it.
inline bool waitFor(const std::function<bool()>& predicate, int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    while (!predicate() && timer.elapsed() < timeoutMs)
        waitBriefly(5);
    return predicate();
}

// A minimal page with a solid green background.
inline QString buildSimpleBundle(const QString& parentDir)
{
    const QString bundle = parentDir + QStringLiteral("/simple-bundle");
    if (!QDir().mkpath(bundle))
        return QString();
    const QByteArray html =
        "<!doctype html><html><body style=\"margin:0;background:#00ff00\"></body></html>";
    if (!writeFile(bundle + QStringLiteral("/index.html"), html))
        return QString();
    return bundle;
}

// A bundle whose frame handler never resolves, so a render runs until its
// timeout: the frame is genuinely "in flight" for requestLowRes().
inline QString buildNeverReadyBundle(const QString& parentDir)
{
    const QString bundle = parentDir + QStringLiteral("/never-ready");
    if (!QDir().mkpath(bundle))
        return QString();
    const QByteArray html = R"HTML(<!doctype html>
<html><body>
<script>
window.addEventListener("pvforgeframe", function () {
  window.__PVFORGE_READY__ = new Promise(function () {});
});
</script>
</body></html>
)HTML";
    if (!writeFile(bundle + QStringLiteral("/index.html"), html))
        return QString();
    return bundle;
}

// A bundle whose frame handler resolves after `delayMs`, so the service can be
// stopped while the render is already running.
inline QString buildDelayedBundle(const QString& parentDir, int delayMs)
{
    const QString bundle = parentDir + QStringLiteral("/delayed-bundle");
    if (!QDir().mkpath(bundle))
        return QString();
    const QString html = QStringLiteral(R"HTML(<!doctype html>
<html><body style="margin:0;background:#0000ff">
<script>
window.addEventListener("pvforgeframe", function () {
  window.__PVFORGE_READY__ = new Promise(function (resolve) {
    setTimeout(resolve, %1);
  });
});
</script>
</body></html>
)HTML").arg(delayMs);
    if (!writeFile(bundle + QStringLiteral("/index.html"), html.toUtf8()))
        return QString();
    return bundle;
}

inline FrameRequest lowResRequest(const QString& bundle, const QString& assetHash,
                                  int localFrame = 0)
{
    FrameRequest request;
    request.assetHash = assetHash;
    request.bundleDir = bundle;
    request.size = QSize(160, 90);
    request.timeoutMs = 5000;
    request.localFrame = localFrame;
    request.time = localFrame / 30.0;
    request.vars.insert(QStringLiteral("color"), QStringLiteral("#ff0000"));
    return request;
}

} // namespace pvf::html2::test