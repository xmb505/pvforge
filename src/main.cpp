#include "app/AppIcon.h"
#include "app/EditorSession.h"
#include "app/MainWindow.h"
#include "app/TestMode.h"
#include "app/WelcomeWindow.h"
#include "core/Lang.h"
#include "core/Settings.h"

#ifdef PVFORGE_SELF_TESTS
#include "tests/TestRegistry.h"
#endif

#include <QApplication>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QSettings>
#include <QTimer>

#if defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdio>
#endif

int main(int argc, char* argv[])
{
#if defined(Q_OS_WIN) && defined(PVFORGE_GUI)
    // The editor is a GUI-subsystem executable, so it starts without a console
    // and qInfo/qCritical would vanish when the user runs `pvforge.exe --shot`
    // or `--open` from a terminal. Attach to the parent console when there is
    // one; launched from Explorer this simply fails and nothing happens.
    if (::AttachConsole(ATTACH_PARENT_PROCESS))
    {
        // Only adopt the console when no valid std handle was inherited: with
        // `pvforge --shot 2>log.txt` the shell already set up a redirect and
        // freopen("CONOUT$") would silently undo it.
        const HANDLE out = ::GetStdHandle(STD_OUTPUT_HANDLE);
        const HANDLE err = ::GetStdHandle(STD_ERROR_HANDLE);
        if (out == nullptr || out == INVALID_HANDLE_VALUE)
            std::freopen("CONOUT$", "w", stdout);
        if (err == nullptr || err == INVALID_HANDLE_VALUE)
            std::freopen("CONOUT$", "w", stderr);
        // Ctrl+C in the parent console would otherwise hit the default handler
        // and TerminateProcess the editor, skipping Qt teardown and autosave.
        ::SetConsoleCtrlHandler(nullptr, TRUE);
    }
#endif

    // The current media pipeline decodes video first frames and audio with
    // FFmpeg software decoders. Keep Qt Multimedia's video backends from
    // probing VDPAU/VAAPI until real video playback is implemented; this also
    // avoids misleading driver warnings on machines without NVIDIA support.
    qputenv("QT_FFMPEG_DECODING_HW_DEVICE_TYPES", QByteArray(","));

#ifdef PVFORGE_SELF_TESTS
    // Offscreen test windows still make Qt load the session's input-method
    // plugin and send FocusIn to fcitx5, stealing the user's IME while tests
    // run. Decide from raw argv before QApplication exists, then opt out of
    // the platform input context entirely.
    if (pvf::tests::isTestRun(argc, argv))
    {
        qputenv("QT_IM_MODULE", "none");
        qunsetenv("GTK_IM_MODULE");
        qunsetenv("XMODIFIERS");
    }
#endif

    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("PVForge"));
    app.setApplicationDisplayName(QStringLiteral("PVForge"));
    app.setOrganizationName(QStringLiteral("PVForge"));
    app.setWindowIcon(pvf::makeCubeIcon());

    // Keep self-tests independent from the user's saved layout, monitor
    // geometry and last project list. A fresh config per test process makes
    // pixel/geometry checks reproducible.
#ifdef PVFORGE_SELF_TESTS
    // Test mode is decided from the exact switch names registered in
    // src/tests/TestRegistry.cpp -- no `-test` suffix guessing, so
    // `--open /tmp/project-test` still uses the user's real config. Release
    // builds compile no registry, so this whole block is absent there.
    if (pvf::tests::isTestRun(app.arguments()))
    {
        pvf::setTestMode(true);
        // Per-process config so parallel test runs in different worktrees do
        // not delete each other's settings mid-test.
        const QString configDir =
            QDir::tempPath() + QStringLiteral("/pvforge-test-config-")
            + QString::number(QCoreApplication::applicationPid());
        QDir(configDir).removeRecursively();
        QDir().mkpath(configDir);
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, configDir);
        QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, configDir);
        // MCP's endpoint/token file also lives under XDG_CONFIG_HOME; keep
        // tests away from the user's real credentials and port file.
        qputenv("XDG_CONFIG_HOME", configDir.toUtf8());
    }
#endif

    pvf::Lang::load(pvf::Settings::language());

#ifdef PVFORGE_SELF_TESTS
    // Test builds answer the `--*-test` switches through the registry in
    // src/tests/. Release builds do not compile that code at all, so the same
    // main() is the shipping entry point.
    if (const auto testResult = pvf::tests::dispatch(app))
        return *testResult;
#endif

    // P1: `--open <project-dir>` opens a `.pvproj` directory directly.  The
    // legacy single-file format is rejected by EditorSession with a hint.
    QString openPath;
    QString shotPath;
    const QStringList arguments = app.arguments();
    for (int i = 1; i < arguments.size(); ++i)
    {
        if (arguments.at(i) == QStringLiteral("--open")
            && i + 1 < arguments.size())
        {
            openPath = arguments.at(++i);
        }
        else if (arguments.at(i).startsWith(QStringLiteral("--open=")))
        {
            openPath = arguments.at(i).mid(QStringLiteral("--open=").size());
        }
        else if (arguments.at(i) == QStringLiteral("--shot")
                 && i + 1 < arguments.size())
        {
            shotPath = arguments.at(++i);
        }
        else if (arguments.at(i).startsWith(QStringLiteral("--shot=")))
        {
            shotPath = arguments.at(i).mid(QStringLiteral("--shot=").size());
        }
    }
    if (!openPath.isEmpty())
    {
        // Same Git setting and crash-recovery flow as the GUI: a project with
        // a repository must not silently open read-only, and uncommitted text
        // from a previous crash/commit failure must be reported.
        QString error;
        auto session = pvf::openSessionProjectFromCli(openPath, {}, &error);
        if (!session)
        {
            qCritical().noquote() << "open failed:" << error;
            return 1;
        }
        auto* window = new pvf::MainWindow(session.release());
        window->setAttribute(Qt::WA_DeleteOnClose);
        window->resize(1440, 900);
        window->show();
        if (!shotPath.isEmpty())
        {
            const QString target = shotPath;
            QTimer::singleShot(800, window, [window, target, &app] {
                QDir().mkpath(QFileInfo(target).absolutePath());
                if (!window->grab().save(target))
                    qCritical().noquote() << "screenshot failed:" << target;
                else
                    qInfo().noquote() << "screenshot:" << target;
                app.quit();
            });
        }
        return app.exec();
    }

    pvf::WelcomeWindow welcome;
    welcome.show();
    return app.exec();
}
