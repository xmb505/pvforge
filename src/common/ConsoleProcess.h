#pragma once

#include <QProcess>
#include <QStandardPaths>
#include <QString>

#if defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace pvf {

// PVForge is a GUI-subsystem program on Windows. When it spawns a console
// program (git, taskkill, powershell, ...) without CREATE_NO_WINDOW, Windows
// opens a console window for the child and the user sees a black box flash on
// every save. Call this right after constructing the QProcess; it is a no-op
// on other platforms.
inline void hideConsoleWindow(QProcess& process)
{
#if defined(Q_OS_WIN)
    process.setCreateProcessArgumentsModifier(
        [](QProcess::CreateProcessArguments* arguments) {
            arguments->flags |= CREATE_NO_WINDOW;
        });
#else
    (void)process;
#endif
}

// Resolve a tool name to an absolute path on Windows. CreateProcess searches
// the current directory before PATH there, so a bare name could run a binary
// dropped next to the project; QStandardPaths::findExecutable only searches
// PATH (and understands .cmd/.bat shims). On other platforms the bare name is
// correct. Returns an empty string when Windows cannot find the tool, letting
// the existing "cannot start" error path report it instead of falling back to
// the unsafe bare name.
inline QString resolveExecutable(const QString& name)
{
#if defined(Q_OS_WIN)
    return QStandardPaths::findExecutable(name);
#else
    return name;
#endif
}

} // namespace pvf
