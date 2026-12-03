#include "mcp/StdioBridge.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QMetaObject>
#include <QObject>
#include <QSocketNotifier>
#include <QString>
#include <QStringList>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>

#if defined(Q_OS_UNIX)
#include <unistd.h>
#elif defined(Q_OS_WIN)
// This translation unit includes <windows.h> before Qt can define these; the
// build system may also provide them globally, so only fill in the gaps.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <fcntl.h>
#include <io.h>
#include <process.h>

#include <atomic>
#include <functional>
#endif

#ifndef PVFORGE_VERSION
#define PVFORGE_VERSION "0.4.0"
#endif

namespace {

struct CliOptions
{
    QString endpointPath;
    QString url;
    bool help = false;
    bool version = false;
    QString error;
};

QString helpText()
{
    return QStringLiteral(
        "pvforge-mcp - PVForge MCP stdio to Streamable HTTP bridge\n"
        "\n"
        "Usage: pvforge-mcp [options]\n"
        "\n"
        "Options:\n"
        "  --endpoint-file <path>  endpoint JSON written by PVForge (alias: --endpoint)\n"
        "  --url <url>             MCP URL; loopback only (http://127.0.0.1:<port>/mcp)\n"
        "  -h, --help              show this help\n"
        "  --version               show the bridge version\n"
        "\n"
        "Environment:\n"
        "  PVFORGE_MCP_ENDPOINT    endpoint JSON path\n"
        "  PVFORGE_MCP_URL         MCP URL\n"
        "  PVFORGE_MCP_TOKEN       bearer token\n"
        "\n"
        "Precedence: command line > environment > endpoint file.\n"
        "stdin/stdout use newline-delimited JSON-RPC; logs go to stderr.\n");
}

CliOptions parseArguments(const QStringList& arguments)
{
    CliOptions options;
    for (int index = 1; index < arguments.size(); ++index)
    {
        const QString argument = arguments.at(index);

        const auto valueFor = [&](const QString& option) -> QString {
            if (index + 1 >= arguments.size())
            {
                options.error = QStringLiteral("%1 requires a value").arg(option);
                return QString();
            }
            return arguments.at(++index);
        };

        if (argument == QLatin1String("-h") || argument == QLatin1String("--help"))
        {
            options.help = true;
        }
        else if (argument == QLatin1String("--version"))
        {
            options.version = true;
        }
        else if (argument == QLatin1String("--endpoint-file")
                 || argument == QLatin1String("--endpoint"))
        {
            options.endpointPath = valueFor(argument);
        }
        else if (argument.startsWith(QLatin1String("--endpoint-file=")))
        {
            options.endpointPath = argument.mid(int(std::strlen("--endpoint-file=")));
        }
        else if (argument.startsWith(QLatin1String("--endpoint=")))
        {
            options.endpointPath = argument.mid(int(std::strlen("--endpoint=")));
        }
        else if (argument == QLatin1String("--url"))
        {
            options.url = valueFor(argument);
        }
        else if (argument.startsWith(QLatin1String("--url=")))
        {
            options.url = argument.mid(int(std::strlen("--url=")));
        }
        else if (argument == QLatin1String("--token")
                 || argument.startsWith(QLatin1String("--token=")))
        {
            // A token on the command line is visible in /proc and shell
            // history. Tokens come from the endpoint file or the environment.
            options.error = QStringLiteral(
                "--token is not supported; use the endpoint file or "
                "PVFORGE_MCP_TOKEN");
        }
        else
        {
            options.error = QStringLiteral("unknown argument: %1").arg(argument);
        }

        if (!options.error.isEmpty())
            return options;
    }
    return options;
}

#if defined(Q_OS_UNIX)
int gSignalWriteFd = -1;

void handleTerminationSignal(int)
{
    const char byte = 1;
    if (gSignalWriteFd >= 0)
    {
        const ssize_t ignored = ::write(gSignalWriteFd, &byte, 1);
        (void)ignored;
    }
}
#elif defined(Q_OS_WIN)
// State shared with the console control handler, which Windows runs on its own
// thread. It is heap-allocated and deliberately never freed: both the handler
// and the detached stdin reader may still reference it while the process is
// shutting down.
struct WindowsConsoleState
{
    std::atomic<bool> interrupted{false};
    std::function<void()> quitOnMainThread;
    QObject* dispatch = nullptr;
};

WindowsConsoleState* gWindowsConsole = nullptr;

BOOL WINAPI consoleControlHandler(DWORD controlType)
{
    if (controlType != CTRL_C_EVENT && controlType != CTRL_BREAK_EVENT)
        return FALSE;

    WindowsConsoleState* state = gWindowsConsole;
    if (!state)
        return FALSE;

    // A console control handler runs on a separate OS thread, so it must not
    // touch the bridge, the event loop or any other Qt object. Record the
    // request and queue a wake-up; all teardown happens on the main thread.
    state->interrupted.store(true, std::memory_order_release);
    QMetaObject::invokeMethod(
        state->dispatch,
        [] {
            WindowsConsoleState* current = gWindowsConsole;
            if (current && current->interrupted.load(std::memory_order_acquire))
                current->quitOnMainThread();
        },
        Qt::QueuedConnection);
    return TRUE;
}

// Blocking stdin reader. The program starts it with _beginthreadex (CreateThread
// would leave the CRT's per-thread state uninitialised, which _read/errno rely
// on) and never waits for it: the process exits with a blocked read on stdin.
struct WindowsStdinReader
{
    QObject* dispatch = nullptr;
    pvf::McpStdioBridge* bridge = nullptr;
    bool* eof = nullptr;
    std::function<void()> quitWhenIdle;
};

unsigned __stdcall windowsStdinReader(void* parameter)
{
    auto* reader = static_cast<WindowsStdinReader*>(parameter);
    QByteArray pending;
    char buffer[64 * 1024];
    for (;;)
    {
        const int count = ::_read(0, buffer, int(sizeof buffer));
        if (count > 0)
        {
            pending.append(buffer, count);
            int newline = -1;
            while ((newline = pending.indexOf('\n')) >= 0)
            {
                QByteArray line = pending.left(newline);
                pending.remove(0, newline + 1);
                // Accept CRLF as well as LF-delimited JSON-RPC frames.
                if (line.endsWith('\r'))
                    line.chop(1);
                if (line.trimmed().isEmpty())
                    continue;
                QMetaObject::invokeMethod(
                    reader->dispatch,
                    [reader, line] { reader->bridge->submitLine(line); },
                    Qt::QueuedConnection);
            }
            continue;
        }
        if (count < 0 && errno == EINTR)
            continue;

        const int readError = count < 0 ? errno : 0;
        const QByteArray residual = pending;
        pending.clear();
        if (count == 0)
        {
            QMetaObject::invokeMethod(
                reader->dispatch,
                [reader, residual] {
                    if (!residual.trimmed().isEmpty())
                        reader->bridge->submitLine(residual);
                    *reader->eof = true;
                    reader->quitWhenIdle();
                },
                Qt::QueuedConnection);
        }
        else
        {
            QMetaObject::invokeMethod(
                reader->dispatch,
                [reader, readError] {
                    std::fprintf(stderr, "pvforge-mcp: cannot read stdin: %s\n",
                                 std::strerror(readError));
                    *reader->eof = true;
                    reader->quitWhenIdle();
                },
                Qt::QueuedConnection);
        }
        break;
    }
    return 0;
}
#endif

} // namespace

int main(int argc, char* argv[])
{
    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("pvforge-mcp"));
    app.setApplicationVersion(QStringLiteral(PVFORGE_VERSION));
    app.setOrganizationName(QStringLiteral("PVForge"));

    const CliOptions options = parseArguments(app.arguments());
    if (!options.error.isEmpty())
    {
        std::fprintf(stderr, "pvforge-mcp: %s\n\n", qPrintable(options.error));
        std::fputs(qPrintable(helpText()), stderr);
        return 5;
    }
    if (options.help)
    {
        std::fputs(qPrintable(helpText()), stdout);
        return 0;
    }
    if (options.version)
    {
        std::fprintf(stdout, "pvforge-mcp %s\n", PVFORGE_VERSION);
        return 0;
    }

    QString endpointPath = options.endpointPath;
    if (endpointPath.isEmpty())
        endpointPath = qEnvironmentVariable("PVFORGE_MCP_ENDPOINT");
    if (endpointPath.isEmpty())
        endpointPath = pvf::defaultMcpEndpointPath();

    pvf::McpEndpoint endpoint;
    QString resolveError;
    if (!pvf::resolveMcpEndpoint(endpointPath, options.url, QByteArray(),
                                 qEnvironmentVariable("PVFORGE_MCP_URL"),
                                 qgetenv("PVFORGE_MCP_TOKEN"), &endpoint,
                                 &resolveError))
    {
        std::fprintf(stderr, "pvforge-mcp: %s\n", qPrintable(resolveError));
        return 2;
    }

    pvf::McpStdioBridge bridge(endpoint);

    QObject::connect(&bridge, &pvf::McpStdioBridge::messageReady,
                     [](const QByteArray& message) {
                         std::fwrite(message.constData(), 1, size_t(message.size()), stdout);
                         std::fputc('\n', stdout);
                         std::fflush(stdout);
                     });
    QObject::connect(&bridge, &pvf::McpStdioBridge::diagnostic, [](const QString& message) {
        std::fprintf(stderr, "pvforge-mcp: %s\n", qPrintable(message));
        std::fflush(stderr);
    });

#if defined(Q_OS_UNIX)
    std::signal(SIGPIPE, SIG_IGN);

    int signalPipe[2] = {-1, -1};
    if (::pipe(signalPipe) == 0)
    {
        gSignalWriteFd = signalPipe[1];
        auto* signalNotifier = new QSocketNotifier(signalPipe[0], QSocketNotifier::Read, &app);
        QObject::connect(signalNotifier, &QSocketNotifier::activated, &app, [&] {
            char buffer[16];
            const ssize_t ignored = ::read(signalPipe[0], buffer, sizeof buffer);
            (void)ignored;
            bridge.abortAll();
            QCoreApplication::quit();
        });
        std::signal(SIGINT, handleTerminationSignal);
        std::signal(SIGTERM, handleTerminationSignal);
    }

    bool eof = false;
    bool quitting = false;
    const auto quitWhenIdle = [&] {
        if (eof && bridge.inFlight() == 0 && !quitting)
        {
            quitting = true;
            QCoreApplication::quit();
        }
    };
    QObject::connect(&bridge, &pvf::McpStdioBridge::idle, &app, quitWhenIdle);

    QByteArray pending;
    const auto processLines = [&] {
        int newline = -1;
        while ((newline = pending.indexOf('\n')) >= 0)
        {
            QByteArray line = pending.left(newline);
            pending.remove(0, newline + 1);
            if (line.endsWith('\r'))
                line.chop(1);
            if (!line.trimmed().isEmpty())
                bridge.submitLine(line);
        }
    };

    auto* stdinNotifier =
        new QSocketNotifier(STDIN_FILENO, QSocketNotifier::Read, &app);
    QObject::connect(stdinNotifier, &QSocketNotifier::activated, &app, [&] {
        char buffer[64 * 1024];
        ssize_t count = -1;
        do
        {
            count = ::read(STDIN_FILENO, buffer, sizeof buffer);
        } while (count < 0 && errno == EINTR);

        if (count > 0)
        {
            pending.append(buffer, int(count));
            processLines();
            return;
        }
        if (count == 0)
        {
            processLines();
            if (!pending.trimmed().isEmpty())
                bridge.submitLine(pending);
            pending.clear();
            eof = true;
            stdinNotifier->setEnabled(false);
            quitWhenIdle();
            return;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return;

        std::fprintf(stderr, "pvforge-mcp: cannot read stdin: %s\n",
                     std::strerror(errno));
        eof = true;
        stdinNotifier->setEnabled(false);
        quitWhenIdle();
    });

    const int result = app.exec();
    bridge.abortAll();
    return result;
#elif defined(Q_OS_WIN)
    // Windows stdio is in text mode by default, which would turn every '\n' in
    // a JSON-RPC frame into CRLF. Switch both directions to binary; output is
    // still written through stdio and flushed after every message.
    ::_setmode(::_fileno(stdin), _O_BINARY);
    ::_setmode(::_fileno(stdout), _O_BINARY);

    // Heap-allocated and never deleted: the detached reader below may post a
    // queued metacall after main()'s local objects are gone, and deleting the
    // context object would leave that call dangling.
    auto* dispatch = new QObject;

    gWindowsConsole = new WindowsConsoleState;
    gWindowsConsole->dispatch = dispatch;
    gWindowsConsole->quitOnMainThread = [&bridge] {
        bridge.abortAll();
        QCoreApplication::quit();
    };
    ::SetConsoleCtrlHandler(consoleControlHandler, TRUE);

    bool eof = false;
    bool quitting = false;
    const auto quitWhenIdle = [&] {
        if (eof && bridge.inFlight() == 0 && !quitting)
        {
            quitting = true;
            QCoreApplication::quit();
        }
    };
    QObject::connect(&bridge, &pvf::McpStdioBridge::idle, &app, quitWhenIdle);

    // _read() blocks, so it cannot live in the Qt event loop. The reader thread
    // only splits lines and posts them; submitLine() and every other bridge call
    // stay on the main thread. The reader object is intentionally leaked: the
    // thread may still post a metacall while the process is shutting down.
    auto* reader = new WindowsStdinReader;
    reader->dispatch = dispatch;
    reader->bridge = &bridge;
    reader->eof = &eof;
    reader->quitWhenIdle = quitWhenIdle;
    const uintptr_t thread =
        ::_beginthreadex(nullptr, 0, windowsStdinReader, reader, 0, nullptr);
    if (thread == 0)
    {
        std::fprintf(stderr, "pvforge-mcp: cannot start the stdin reader\n");
        return 3;
    }
    // Closing the handle does not stop the thread; it exits with the process.
    ::CloseHandle(reinterpret_cast<HANDLE>(thread));

    const int result = app.exec();
    bridge.abortAll();
    return result;
#else
    std::fprintf(stderr, "pvforge-mcp: the stdio bridge currently requires a POSIX "
                         "or Windows platform\n");
    return 4;
#endif
}
