#include "htmlcommon/HtmlBrowser.h"

#include "htmlcommon/CdpClient.h"
#include "htmlcommon/CdpTransport.h"
#include "htmlcommon/PipeCdpTransport.h"

#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileInfo>
#include <QJsonObject>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>

#include "common/ConsoleProcess.h"

#ifdef Q_OS_WIN
#include <QSettings>
#endif

#include <cerrno>
#include <cstring>

#ifdef Q_OS_UNIX
#include <csignal>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace pvf {
namespace html {

namespace {

const QStringList& probeNames()
{
#ifdef Q_OS_WIN
    // Windows installs never put the browser on PATH, but Edge ships with the
    // OS, so it is the fallback that always exists next to Chrome/Chromium.
    static const QStringList names{
        QStringLiteral("chrome.exe"),
        QStringLiteral("msedge.exe"),
        QStringLiteral("chromium.exe"),
        QStringLiteral("brave.exe")};
#else
    static const QStringList names{
        QStringLiteral("google-chrome"),
        QStringLiteral("google-chrome-stable"),
        QStringLiteral("microsoft-edge"),
        QStringLiteral("microsoft-edge-stable"),
        QStringLiteral("chromium"),
        QStringLiteral("chromium-browser")};
#endif
    return names;
}

QStringList knownPaths()
{
#ifdef Q_OS_WIN
    QStringList paths;
    const QString programFiles = qEnvironmentVariable("ProgramFiles");
    const QString programFilesX86 = qEnvironmentVariable("ProgramFiles(x86)");
    const QString localAppData = qEnvironmentVariable("LOCALAPPDATA");
    auto add = [&paths](const QString& base, const QString& relative) {
        if (!base.isEmpty())
            paths.append(base + QLatin1Char('/') + relative);
    };
    for (const QString& base : {programFiles, programFilesX86, localAppData})
    {
        add(base, QStringLiteral("Google/Chrome/Application/chrome.exe"));
        add(base, QStringLiteral("Microsoft/Edge/Application/msedge.exe"));
        add(base, QStringLiteral("Chromium/Application/chrome.exe"));
        add(base, QStringLiteral("BraveSoftware/Brave-Browser/Application/brave.exe"));
    }
    return paths;
#else
    return {
        QStringLiteral("/opt/google/chrome/google-chrome"),
        QStringLiteral("/opt/google/chrome/chrome"),
        QStringLiteral("/opt/microsoft/msedge/msedge"),
        QStringLiteral("/snap/bin/chromium"),
    };
#endif
}

#ifdef Q_OS_WIN
// Chrome and Edge register their real executable under the registry's App
// Paths key, which survives a non-default install drive and a PATH that does
// not contain the browser. The key's default value (the registry "(Default)"
// entry) is addressed with the special "." key name QSettings reserves for it.
QString registryExecutable(const QString& executableName)
{
    const QString suffix =
        QStringLiteral("\\Microsoft\\Windows\\CurrentVersion\\App Paths\\") + executableName;
    const QStringList keys{
        QStringLiteral("HKEY_CURRENT_USER\\SOFTWARE") + suffix,
        QStringLiteral("HKEY_LOCAL_MACHINE\\SOFTWARE") + suffix,
        QStringLiteral("HKEY_LOCAL_MACHINE\\SOFTWARE\\WOW6432Node") + suffix,
    };

    for (const QString& key : keys)
    {
        QSettings settings(key, QSettings::NativeFormat);
        if (settings.status() != QSettings::NoError)
            continue;
        QString value = settings.value(QStringLiteral(".")).toString().trimmed();
        // App Paths values are usually quoted when the path has spaces.
        if (value.size() >= 2 && value.startsWith(QLatin1Char('"'))
            && value.endsWith(QLatin1Char('"')))
            value = value.mid(1, value.size() - 2).trimmed();
        if (value.isEmpty())
            continue;
        const QFileInfo info(value);
        if (info.exists() && info.isFile() && info.isExecutable())
            return info.absoluteFilePath();
    }
    return QString();
}
#endif

bool hasArguments(const QStringList& arguments, const QString& flag)
{
    for (const QString& argument : arguments)
        if (argument == flag || argument.startsWith(flag + QLatin1Char('=')))
            return true;
    return false;
}

bool usePipeTransport()
{
    if (!cdpPipeTransportSupported())
        return false;
    // Security: a --remote-debugging-port listener has no authentication.
    // Any local process can scan loopback ports, attach to DevTools and drive
    // (or read) the HTML layer. The inherited fd 3/4 pipe is the only
    // transport with a kernel-enforced process boundary, so it is forced
    // wherever the platform supports it. The old debugging escape hatch is
    // logged and ignored instead of silently opening a port.
    const QString mode =
        qEnvironmentVariable("PVFORGE_CDP_TRANSPORT").trimmed().toLower();
    if (!mode.isEmpty() && mode != QStringLiteral("pipe"))
        qWarning("pvforge: ignoring PVFORGE_CDP_TRANSPORT=%s; the DevTools pipe "
                 "is required for local isolation",
                 qPrintable(mode));
    return true;
}

#ifdef Q_OS_UNIX
bool makePipe(int descriptors[2], QString* error)
{
    if (::pipe(descriptors) != 0)
    {
        if (error)
            *error = QStringLiteral("cannot create a CDP pipe: %1")
                         .arg(QString::fromLocal8Bit(std::strerror(errno)));
        return false;
    }
    for (int index = 0; index < 2; ++index)
        ::fcntl(descriptors[index], F_SETFD,
                ::fcntl(descriptors[index], F_GETFD) | FD_CLOEXEC);
    return true;
}
#endif

} // namespace

HtmlBrowser::HtmlBrowser(QObject* parent)
    : QObject(parent)
{
}

HtmlBrowser::~HtmlBrowser()
{
    stop();
}

QStringList HtmlBrowser::candidateExecutables()
{
    return probeNames();
}

QString HtmlBrowser::detectExecutable(const QString& explicitPath)
{
    if (!explicitPath.isEmpty())
    {
        const QFileInfo info(explicitPath);
        if (info.exists() && info.isFile() && info.isExecutable())
            return info.absoluteFilePath();
        return QString();
    }

    for (const QString& name : probeNames())
    {
        const QString path = QStandardPaths::findExecutable(name);
        if (!path.isEmpty())
            return path;
    }
#ifdef Q_OS_WIN
    // PATH rarely contains the browser on Windows; the App Paths registration
    // is the authoritative install location, so it is consulted before the
    // hard-coded Program Files guesses.
    for (const QString& name : probeNames())
    {
        const QString path = registryExecutable(name);
        if (!path.isEmpty())
            return path;
    }
#endif
    for (const QString& path : knownPaths())
    {
        const QFileInfo info(path);
        if (info.exists() && info.isFile() && info.isExecutable())
            return info.absoluteFilePath();
    }
    return QString();
}

#ifdef Q_OS_WIN
// Never let CreateProcess resolve a bare "taskkill" (the current directory is
// searched first, and the editor's cwd is attacker-influenced when the project
// or the unpacked release lives in e.g. the Downloads folder).
QString taskkillExecutable()
{
    const QString systemRoot = qEnvironmentVariable("SystemRoot").trimmed();
    if (!systemRoot.isEmpty())
    {
        const QString path =
            QDir::fromNativeSeparators(systemRoot)
            + QStringLiteral("/System32/taskkill.exe");
        const QFileInfo info(path);
        if (info.exists() && info.isFile() && info.isExecutable())
            return path;
    }
    return QStandardPaths::findExecutable(QStringLiteral("taskkill.exe"));
}
#endif

QString HtmlBrowser::installHint()
{
#ifdef Q_OS_WIN
    return QStringLiteral(
        "No Chromium-based browser found. Microsoft Edge ships with Windows "
        "and is used as a fallback; otherwise install Google Chrome or "
        "Chromium, or set an explicit executable path in Settings > HTML.");
#else
    return QStringLiteral(
        "No Chromium-based browser found. Install Google Chrome, Microsoft Edge or "
        "Chromium, or set an explicit executable path in Settings > HTML.");
#endif
}

bool HtmlBrowser::start(const QString& executable, QString* error)
{
    BrowserStartOptions options;
    options.executable = executable;
    return start(options, error);
}

bool HtmlBrowser::start(const BrowserStartOptions& options, QString* error)
{
    auto fail = [&](const QString& message) {
        m_lastError = message;
        if (error)
            *error = message;
        return false;
    };

    if (isRunning())
    {
        if (error)
            error->clear();
        return true;
    }
    stop();

    if (!options.executable.isEmpty())
        m_requestedExecutable = options.executable;
    const QString requested =
        options.executable.isEmpty() ? m_requestedExecutable : options.executable;
    const QString executable = detectExecutable(requested);
    if (executable.isEmpty())
        return fail(requested.isEmpty()
                        ? installHint()
                        : QStringLiteral("browser is not executable: %1").arg(requested));

    m_executable = executable;
    m_version.clear();
    m_lastError.clear();
    m_wsUrl.clear();
    m_usingPipe = usePipeTransport();
    if (!m_usingPipe)
    {
        // No fd 3/4 inherited channel on this platform: Chrome exposes an
        // unauthenticated DevTools listener on a loopback port instead. Keep
        // the trade-off visible in the log rather than silently downgrading.
        qWarning("pvforge: the browser DevTools transport is an unauthenticated "
                 "loopback WebSocket (no fd 3/4 pipe on this platform)");
    }

    m_userDataDir = std::make_unique<QTemporaryDir>(
        QDir::tempPath() + QStringLiteral("/pvforge-html-XXXXXX"));
    if (!m_userDataDir->isValid())
    {
        m_userDataDir.reset();
        return fail(QStringLiteral("cannot create a temporary Chrome profile directory"));
    }

    if (m_usingPipe)
    {
        QString pipeError;
        if (!openPipeDescriptors(&pipeError))
        {
            cleanupProcess();
            return fail(pipeError);
        }
    }

    QStringList arguments{
        QStringLiteral("--headless=new"),
        // P0: the production transport is the inherited fd 3/4 pipe. A
        // loopback port is opened only on platforms where the pipe is
        // unavailable; on Linux/macOS forcing pipe prevents other local
        // processes from attaching to the unauthenticated DevTools listener.
        QStringLiteral("--user-data-dir=") + m_userDataDir->path(),
        QStringLiteral("--no-first-run"),
        QStringLiteral("--no-default-browser-check"),
        QStringLiteral("--disable-gpu"),
        QStringLiteral("--hide-scrollbars"),
        QStringLiteral("--force-device-scale-factor=1"),
        QStringLiteral("--force-color-profile=srgb"),
        QStringLiteral("--disable-background-networking"),
        QStringLiteral("--disable-component-update"),
        QStringLiteral("--disable-extensions"),
        QStringLiteral("--disable-sync"),
        QStringLiteral("--disable-dev-shm-usage"),
        QStringLiteral("--disable-backgrounding-occluded-windows"),
        QStringLiteral("--disable-renderer-backgrounding"),
        QStringLiteral("--disable-background-timer-throttling"),
        QStringLiteral("--disable-client-side-phishing-detection"),
        QStringLiteral("--disable-domain-reliability"),
        QStringLiteral("--disable-default-apps"),
        QStringLiteral("--mute-audio"),
        // Network layers: dead proxy for everything, no DNS, no 3D APIs, no
        // crash dumps. Page CSP and CDP URL blocking are applied per page.
        QStringLiteral("--proxy-server=http://127.0.0.1:9"),
        QStringLiteral("--proxy-bypass-list=<-loopback>"),
        QStringLiteral("--dns-prefetch-disable"),
        QStringLiteral("--force-webrtc-ip-handling-policy=disable_non_proxied_udp"),
        QStringLiteral("--disable-3d-apis"),
        QStringLiteral("--disable-webgl"),
        QStringLiteral("--disable-breakpad"),
        QStringLiteral("--disable-crash-reporter"),
    };
    arguments.insert(1, m_usingPipe ? QStringLiteral("--remote-debugging-pipe")
                                    : QStringLiteral("--remote-debugging-port=0"));

    // Some CI kernels disallow the Chrome sandbox; opt in explicitly rather
    // than weakening the default local sandbox.
    if (qEnvironmentVariableIsSet("PVFORGE_CHROME_NO_SANDBOX"))
    {
        arguments << QStringLiteral("--no-sandbox")
                  << QStringLiteral("--disable-setuid-sandbox");
    }

    if (options.offline && !hasArguments(arguments, QStringLiteral("--host-resolver-rules")))
    {
        arguments << QStringLiteral("--host-resolver-rules=MAP * ~NOTFOUND")
                  << QStringLiteral("--no-pings");
    }
    for (const QString& extra : options.extraArguments)
        if (!arguments.contains(extra))
            arguments.append(extra);
    if (!hasArguments(arguments, QStringLiteral("--window-size")))
        arguments << QStringLiteral("--window-size=1920,1080");
    arguments << QStringLiteral("about:blank");

    m_process = new QProcess(this);
    m_process->setProcessChannelMode(QProcess::SeparateChannels);
    m_process->setWorkingDirectory(QDir::tempPath());
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    for (const QString& key :
         {QStringLiteral("HTTP_PROXY"), QStringLiteral("HTTPS_PROXY"),
          QStringLiteral("ALL_PROXY"), QStringLiteral("NO_PROXY"),
          QStringLiteral("http_proxy"), QStringLiteral("https_proxy"),
          QStringLiteral("all_proxy"), QStringLiteral("no_proxy"),
          // We never want the browser to register with the session IME; it
          // would steal fcitx focus from the user (issue #111).
          QStringLiteral("QT_IM_MODULE"), QStringLiteral("GTK_IM_MODULE"),
          QStringLiteral("XMODIFIERS")})
        environment.remove(key);
    m_process->setProcessEnvironment(environment);
#ifdef Q_OS_UNIX
    // Chrome forks renderer and GPU children. Put them in a dedicated process
    // group so stop() can guarantee no leftover browser processes.
    if (m_usingPipe)
    {
        // Chrome reads commands from fd 3 and writes replies to fd 4. The
        // descriptors must be inherited (dup2 clears FD_CLOEXEC); only the
        // parent ends and the originals above 4 are closed here. Never close
        // fd 3/4: an original descriptor number may alias them.
        const int toChromeRead = m_pipeToBrowser[0];
        const int toChromeWrite = m_pipeToBrowser[1];
        const int fromChromeRead = m_pipeFromBrowser[0];
        const int fromChromeWrite = m_pipeFromBrowser[1];
        m_process->setChildProcessModifier(
            [toChromeRead, toChromeWrite, fromChromeRead, fromChromeWrite]() {
                if (::dup2(toChromeRead, 3) < 0 || ::dup2(fromChromeWrite, 4) < 0)
                    ::_exit(127);
                for (const int fd : {toChromeRead, toChromeWrite, fromChromeRead,
                                     fromChromeWrite})
                    if (fd > 4)
                        ::close(fd);
                ::setpgid(0, 0);
            });
    }
    else
    {
        m_process->setChildProcessModifier([]() { ::setpgid(0, 0); });
    }
#endif
    connect(m_process, &QProcess::finished, this,
            [this](int exitCode, QProcess::ExitStatus status) {
                if (m_stopping || !m_process)
                    return;
                const QString reason =
                    status == QProcess::CrashExit
                        ? QStringLiteral("browser process crashed")
                        : QStringLiteral("browser process exited with code %1").arg(exitCode);
                m_lastError = reason;
                emit crashed(reason);
            });

    m_process->start(executable, arguments);
    if (!m_process->waitForStarted(5000))
    {
        const QString message = QStringLiteral("cannot start %1: %2")
                                    .arg(executable, m_process->errorString());
        cleanupProcess();
        return fail(message);
    }

    const int connectTimeout = qMax(1000, qMin(options.timeoutMs, 5000));
    if (m_usingPipe)
    {
        // The child inherited its ends; the parent keeps the two ends used by
        // the transport. Close the child ends before any hand-off so a dead
        // browser surfaces as EOF instead of a pipe held open by ourselves.
#ifdef Q_OS_UNIX
        ::close(m_pipeToBrowser[0]);
        m_pipeToBrowser[0] = -1;
        ::close(m_pipeFromBrowser[1]);
        m_pipeFromBrowser[1] = -1;
#endif

        QString handoffError;
        if (!setPendingCdpPipe(m_pipeFromBrowser[0], m_pipeToBrowser[1], &handoffError))
        {
            cleanupProcess();
            return fail(handoffError);
        }
        m_pipeToBrowser[1] = -1;
        m_pipeFromBrowser[0] = -1;

        m_cdp = new CdpClient(this);
        QString connectError;
        if (!m_cdp->connectTo(QUrl(), connectTimeout, &connectError))
        {
            delete m_cdp;
            m_cdp = nullptr;
            cleanupProcess();
            return fail(QStringLiteral("cannot open the browser DevTools pipe: %1")
                            .arg(connectError));
        }

        QString readinessError;
        if (!waitForBrowserVersion(qMax(1000, options.timeoutMs * 2),
                                   &readinessError))
        {
            delete m_cdp;
            m_cdp = nullptr;
            cleanupProcess();
            return fail(readinessError);
        }
    }
    else
    {
        QString endpointError;
        if (!waitForEndpoint(qMax(1000, options.timeoutMs), &endpointError))
        {
            cleanupProcess();
            return fail(endpointError);
        }

        m_cdp = new CdpClient(this);
        QString connectError;
        if (!m_cdp->connectTo(QUrl(m_wsUrl), connectTimeout, &connectError))
        {
            delete m_cdp;
            m_cdp = nullptr;
            cleanupProcess();
            return fail(
                QStringLiteral("cannot connect to the browser DevTools endpoint: %1")
                    .arg(connectError));
        }

        // The loopback transport has no stdio readiness signal beyond the
        // "DevTools listening" line, so prove the socket with one round trip.
        QString readinessError;
        if (!waitForBrowserVersion(qMax(1000, options.timeoutMs * 2),
                                   &readinessError))
        {
            delete m_cdp;
            m_cdp = nullptr;
            cleanupProcess();
            return fail(readinessError);
        }
    }

    connect(m_cdp, &CdpClient::disconnected, this, [this](const QString& reason) {
        if (!m_stopping && !reason.isEmpty())
            m_lastError = reason;
    });

    if (error)
        error->clear();
    return true;
}

void HtmlBrowser::acquireCapture(const void* owner, quint64 token, CaptureGrant grant)
{
    if (!owner || !grant)
        return;

    // A renderer has at most one capture request in flight. Replace an older
    // queued grant with the newest token so a superseded frame cannot activate
    // the page later.
    for (int i = m_captureQueue.size() - 1; i >= 0; --i)
        if (m_captureQueue.at(i).owner == owner)
            m_captureQueue.removeAt(i);

    if (m_captureOwner == nullptr)
    {
        m_captureOwner = owner;
        QTimer::singleShot(0, this, [this, owner, token, grant]() {
            if (m_captureOwner != owner)
                return;
            Q_UNUSED(token);
            grant();
        });
        return;
    }
    m_captureQueue.append(CaptureWaiter{owner, token, std::move(grant)});
}

void HtmlBrowser::releaseCapture(const void* owner)
{
    if (!owner || m_captureOwner != owner)
        return;
    m_captureOwner = nullptr;
    grantNextCapture();
}

void HtmlBrowser::cancelCapture(const void* owner)
{
    if (!owner)
        return;
    if (m_captureOwner == owner)
    {
        m_captureOwner = nullptr;
        grantNextCapture();
        return;
    }
    for (int i = m_captureQueue.size() - 1; i >= 0; --i)
        if (m_captureQueue.at(i).owner == owner)
            m_captureQueue.removeAt(i);
}

void HtmlBrowser::grantNextCapture()
{
    if (m_captureOwner != nullptr || m_captureQueue.isEmpty())
        return;
    const CaptureWaiter waiter = m_captureQueue.takeFirst();
    m_captureOwner = waiter.owner;
    qulonglong token = waiter.token;
    CaptureGrant grant = waiter.grant;
    QTimer::singleShot(0, this, [this, owner = waiter.owner, token, grant]() {
        if (m_captureOwner != owner)
            return;
        Q_UNUSED(token);
        grant();
    });
}

void HtmlBrowser::stop()
{
    m_stopping = true;
    m_captureOwner = nullptr;
    m_captureQueue.clear();
    if (m_cdp)
    {
        m_cdp->close();
        delete m_cdp;
        m_cdp = nullptr;
    }
    cleanupProcess();
    m_executable.clear();
    m_version.clear();
    m_wsUrl.clear();
    m_usingPipe = false;
    m_stopping = false;
}

bool HtmlBrowser::isRunning() const
{
    return m_process && m_process->state() != QProcess::NotRunning && m_cdp
           && m_cdp->isConnected();
}

bool HtmlBrowser::available() const
{
    return !detectExecutable(m_requestedExecutable).isEmpty();
}

bool HtmlBrowser::pipeTransportSupported()
{
    return cdpPipeTransportSupported();
}

qint64 HtmlBrowser::browserProcessId() const
{
    return m_process ? m_process->processId() : 0;
}

bool HtmlBrowser::waitForBrowserVersion(int timeoutMs, QString* error)
{
    struct ReadyState
    {
        bool done = false;
        bool ok = false;
        QString product;
        QString error;
    };
    auto state = std::make_shared<ReadyState>();

    QEventLoop loop;
    QPointer<QEventLoop> loopGuard(&loop);
    QTimer guard;
    guard.setSingleShot(true);
    QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);

    QTimer processWatch;
    processWatch.setInterval(50);
    QObject::connect(&processWatch, &QTimer::timeout, &loop, [this, &loop]() {
        if (!m_process || m_process->state() == QProcess::NotRunning)
            loop.quit();
    });

    // Browser.getVersion checks that the DevTools transport works in both
    // directions (the inherited pipe on Unix, the loopback WebSocket on
    // Windows) and yields the product string used by the frame-cache key.
    m_cdp->call(QStringLiteral("Browser.getVersion"), QJsonObject{}, QString(),
                qMax(1000, timeoutMs),
                [state, loopGuard](const QJsonObject& result, const QString& callError) {
                    state->done = true;
                    state->product =
                        result.value(QStringLiteral("product")).toString();
                    state->ok = callError.isEmpty() && !state->product.isEmpty();
                    state->error = callError;
                    if (loopGuard)
                        loopGuard->quit();
                });

    guard.start(qMax(1000, timeoutMs) + 1000);
    processWatch.start();
    if (!state->done)
        loop.exec(QEventLoop::ExcludeUserInputEvents);
    processWatch.stop();

    if (state->done && state->ok)
    {
        m_version = state->product;
        return true;
    }

    QByteArray output;
    readProcessOutput(&output);
    const QString detail = QString::fromUtf8(output.right(2000)).trimmed();
    if (error)
    {
        if (m_process && m_process->state() == QProcess::NotRunning)
        {
            *error = QStringLiteral("browser exited before DevTools was ready: %1")
                         .arg(detail);
        }
        else if (!state->error.isEmpty())
        {
            *error = QStringLiteral("the browser DevTools transport is not responding: %1")
                         .arg(state->error);
        }
        else
        {
            *error = QStringLiteral("timed out waiting for the browser DevTools transport");
        }
        if (!detail.isEmpty() && !error->contains(detail))
            *error += QStringLiteral(" (%1)").arg(detail);
    }
    return false;
}

bool HtmlBrowser::openPipeDescriptors(QString* error)
{
#ifdef Q_OS_UNIX
    if (!makePipe(m_pipeToBrowser, error))
        return false;
    if (!makePipe(m_pipeFromBrowser, error))
    {
        closePipeDescriptors();
        return false;
    }
    return true;
#else
    Q_UNUSED(error);
    return false;
#endif
}

void HtmlBrowser::closePipeDescriptors()
{
#ifdef Q_OS_UNIX
    for (int index = 0; index < 2; ++index)
    {
        if (m_pipeToBrowser[index] >= 0)
            ::close(m_pipeToBrowser[index]);
        if (m_pipeFromBrowser[index] >= 0)
            ::close(m_pipeFromBrowser[index]);
        m_pipeToBrowser[index] = -1;
        m_pipeFromBrowser[index] = -1;
    }
#endif
}

bool HtmlBrowser::waitForEndpoint(int timeoutMs, QString* error)
{
    static const QRegularExpression endpointPattern(
        QStringLiteral("DevTools listening on (ws://[^\\s]+)"));

    QElapsedTimer timer;
    timer.start();
    QByteArray output;
    while (timer.elapsed() < timeoutMs)
    {
        if (!m_process || m_process->state() == QProcess::NotRunning)
        {
            readProcessOutput(&output);
            if (error)
                *error = QStringLiteral("browser exited before DevTools was ready: %1")
                             .arg(QString::fromUtf8(output.right(2000)).trimmed());
            return false;
        }
        m_process->waitForReadyRead(100);
        readProcessOutput(&output);
        if (output.size() > 256 * 1024)
            output = output.right(64 * 1024);

        const QRegularExpressionMatch match = endpointPattern.match(QString::fromUtf8(output));
        if (match.hasMatch())
        {
            m_wsUrl = match.captured(1).trimmed();
            return true;
        }
    }

    if (error)
        *error = QStringLiteral("timed out waiting for the browser DevTools endpoint");
    return false;
}

void HtmlBrowser::readProcessOutput(QByteArray* buffer)
{
    if (!m_process)
        return;
    buffer->append(m_process->readAllStandardError());
    buffer->append(m_process->readAllStandardOutput());
}

void HtmlBrowser::cleanupProcess()
{
    closePipeDescriptors();
    discardPendingCdpPipe();
    if (!m_process)
        return;

    if (m_process->state() != QProcess::NotRunning)
    {
#ifdef Q_OS_UNIX
        const qint64 pid = m_process->processId();
        if (pid > 0)
            ::kill(-pid, SIGKILL);
#endif
#ifdef Q_OS_WIN
        // QProcess::kill() only stops the browser process itself; Chrome's
        // renderer and GPU children would stay behind (Windows has no process
        // groups). taskkill /T walks the whole tree before the fallback kill.
        const qint64 pid = m_process->processId();
        if (pid > 0)
        {
            const QString taskkill = taskkillExecutable();
            if (!taskkill.isEmpty())
            {
                QProcess treeKill;
                pvf::hideConsoleWindow(treeKill);
                treeKill.start(taskkill, {QStringLiteral("/PID"),
                                          QString::number(pid),
                                          QStringLiteral("/T"),
                                          QStringLiteral("/F")});
                if (!treeKill.waitForFinished(1500))
                {
                    treeKill.kill();
                    treeKill.waitForFinished(300);
                }
            }
        }
#endif
        m_process->kill();
        if (!m_process->waitForFinished(3000))
        {
            m_process->terminate();
            m_process->waitForFinished(1000);
        }
    }
    delete m_process;
    m_process = nullptr;

    if (m_userDataDir)
    {
        m_userDataDir->remove();
        m_userDataDir.reset();
    }
}

} // namespace html
} // namespace pvf
