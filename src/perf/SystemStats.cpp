#include "perf/SystemStats.h"

#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QStringList>

#include <algorithm>
#include <cmath>

#ifdef Q_OS_LINUX
#include <unistd.h>
#endif

#if defined(Q_OS_WIN)
// The build system defines these globally; repeat them here because this
// translation unit pulls in <windows.h> before any Qt header can help.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <psapi.h>
#include <tlhelp32.h>

#include <QThread>
#endif

namespace pvf::perf {
namespace {

class UnsupportedSystemStatsProvider final : public SystemStatsProvider
{
public:
    bool supported() const override { return false; }

    SystemStats sample(const QString& cacheRoot) override
    {
        Q_UNUSED(cacheRoot);
        SystemStats stats;
        stats.supported = false;
        stats.note = QStringLiteral("当前平台暂不支持系统参数");
        return stats;
    }
};

// Walking a cache with thousands of files is much slower than a frame, so the
// window timer (500 ms) only refreshes the directory size every 5 s.  Both the
// Linux and the Windows provider share this throttled scan.
class CacheDiskScanner
{
public:
    void apply(const QString& cacheRoot, SystemStats* stats)
    {
        if (cacheRoot.isEmpty())
        {
            m_bytes = 0;
            m_files = 0;
            stats->cacheDiskBytes = 0;
            stats->cacheFileCount = 0;
            return;
        }
        if (cacheRoot != m_root)
        {
            m_root = cacheRoot;
            m_clock.invalidate();
        }
        constexpr qint64 kDiskRefreshMs = 5000;
        if (!m_clock.isValid() || m_clock.elapsed() >= kDiskRefreshMs)
        {
            qint64 bytes = 0;
            int files = 0;
            QDirIterator it(cacheRoot, QDir::Files | QDir::Hidden,
                            QDirIterator::Subdirectories);
            while (it.hasNext())
            {
                const QFileInfo info = it.nextFileInfo();
                bytes += info.size();
                if (info.suffix().compare(QStringLiteral("qoi"),
                                          Qt::CaseInsensitive)
                        == 0
                    || info.suffix().compare(QStringLiteral("webp"),
                                             Qt::CaseInsensitive)
                           == 0)
                    ++files;
            }
            m_bytes = bytes;
            m_files = files;
            m_clock.restart();
        }
        stats->cacheDiskBytes = m_bytes;
        stats->cacheFileCount = m_files;
    }

private:
    QElapsedTimer m_clock;
    QString m_root;
    qint64 m_bytes = 0;
    int m_files = 0;
};

#ifdef Q_OS_LINUX

QByteArray readProcFile(const char* path)
{
    QFile file(QString::fromLatin1(path));
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return file.readAll();
}

class LinuxSystemStatsProvider final : public SystemStatsProvider
{
public:
    LinuxSystemStatsProvider()
    {
        m_cpuClock.start();
    }

    bool supported() const override { return true; }

    SystemStats sample(const QString& cacheRoot) override
    {
        SystemStats stats;
        stats.supported = true;

        // /proc/self/stat: fields after the parenthesised command.  utime and
        // stime are indices 11 and 12, num_threads is index 17.
        const QByteArray stat = readProcFile("/proc/self/stat");
        const int close = stat.lastIndexOf(')');
        if (close >= 0)
        {
            const QList<QByteArray> fields =
                stat.mid(close + 2).simplified().split(' ');
            if (fields.size() >= 18)
            {
                bool ok = false;
                const quint64 utime = fields[11].toULongLong(&ok);
                const quint64 stime = fields[12].toULongLong(&ok);
                const int threads = fields[17].toInt(&ok);
                if (ok)
                    stats.threadCount = threads;
                const quint64 ticks = utime + stime;
                const double elapsed =
                    m_cpuClock.isValid() ? m_cpuClock.nsecsElapsed() / 1e9 : 0.0;
                if (m_hasCpuSample && elapsed > 0.0)
                {
                    const double clockTicks =
                        double(sysconf(_SC_CLK_TCK) > 0 ? sysconf(_SC_CLK_TCK)
                                                       : 100);
                    stats.processCpuPercent =
                        double(ticks - m_lastCpuTicks) / clockTicks / elapsed
                        * 100.0;
                }
                m_lastCpuTicks = ticks;
                m_hasCpuSample = true;
                m_cpuClock.restart();
            }
        }

        // Resident set size in pages.
        const QByteArray statm = readProcFile("/proc/self/statm");
        const QList<QByteArray> statmFields = statm.simplified().split(' ');
        if (statmFields.size() >= 2)
        {
            bool ok = false;
            const quint64 pages = statmFields[1].toULongLong(&ok);
            if (ok)
                stats.rssBytes = qint64(pages) * qint64(sysconf(_SC_PAGESIZE));
        }

        // Process I/O counters (bytes actually reaching the block layer).
        const QByteArray io = readProcFile("/proc/self/io");
        for (const QByteArray& line : io.split('\n'))
        {
            if (line.startsWith("read_bytes:"))
                stats.ioReadBytes = line.mid(11).trimmed().toLongLong();
            else if (line.startsWith("write_bytes:"))
                stats.ioWriteBytes = line.mid(12).trimmed().toLongLong();
        }

        const QByteArray load = readProcFile("/proc/loadavg");
        const QList<QByteArray> loadFields = load.simplified().split(' ');
        if (loadFields.size() >= 3)
        {
            stats.load1 = loadFields[0].toDouble();
            stats.load5 = loadFields[1].toDouble();
            stats.load15 = loadFields[2].toDouble();
        }

        m_cacheDisk.apply(cacheRoot, &stats);
        return stats;
    }

private:
    QElapsedTimer m_cpuClock;
    quint64 m_lastCpuTicks = 0;
    bool m_hasCpuSample = false;
    CacheDiskScanner m_cacheDisk;
};

#endif // Q_OS_LINUX

#if defined(Q_OS_WIN)

quint64 fileTimeToU64(const FILETIME& time)
{
    return (quint64(time.dwHighDateTime) << 32) | quint64(time.dwLowDateTime);
}

class WindowsSystemStatsProvider final : public SystemStatsProvider
{
public:
    WindowsSystemStatsProvider()
    {
        m_cpuClock.start();
        m_loadClock.start();
        m_logicalCores = readLogicalCores();
        FILETIME idle{};
        FILETIME kernel{};
        FILETIME user{};
        if (GetSystemTimes(&idle, &kernel, &user))
        {
            m_lastIdle = fileTimeToU64(idle);
            m_lastKernel = fileTimeToU64(kernel);
            m_lastUser = fileTimeToU64(user);
            m_hasSystemSample = true;
        }
    }

    bool supported() const override { return true; }

    SystemStats sample(const QString& cacheRoot) override
    {
        SystemStats stats;
        stats.supported = true;

        // Kernel and user times are 100 ns ticks measured on one CPU clock, so
        // dividing the delta by the wall interval gives "percent of one core";
        // a multithreaded process therefore exceeds 100 %, same as on Linux.
        FILETIME creation{};
        FILETIME exitTime{};
        FILETIME kernel{};
        FILETIME user{};
        if (GetProcessTimes(GetCurrentProcess(), &creation, &exitTime, &kernel,
                            &user))
        {
            const quint64 ticks = fileTimeToU64(kernel) + fileTimeToU64(user);
            const double elapsed =
                m_cpuClock.isValid() ? m_cpuClock.nsecsElapsed() / 1e9 : 0.0;
            if (m_hasCpuSample && elapsed > 0.0)
            {
                stats.processCpuPercent =
                    double(ticks - m_lastCpuTicks) / 1e7 / elapsed * 100.0;
            }
            m_lastCpuTicks = ticks;
            m_hasCpuSample = true;
            m_cpuClock.restart();
        }

        // Working set is the Windows equivalent of RSS (private + shared pages
        // currently resident).
        PROCESS_MEMORY_COUNTERS memory{};
        if (GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory)))
            stats.rssBytes = qint64(memory.WorkingSetSize);

        // Process-wide I/O counters, including file and device traffic.
        IO_COUNTERS io{};
        if (GetProcessIoCounters(GetCurrentProcess(), &io))
        {
            stats.ioReadBytes = qint64(io.ReadTransferCount);
            stats.ioWriteBytes = qint64(io.WriteTransferCount);
        }

        // A Toolhelp snapshot walks every thread on the machine, so it is
        // refreshed once a second instead of on every 500 ms sample; the
        // previous value is reused in between.
        if (!m_threadClock.isValid() || m_threadClock.elapsed() >= 1000)
        {
            m_threadCount = countThreads();
            m_threadClock.restart();
        }
        stats.threadCount = m_threadCount;

        sampleSystemLoad(&stats);
        m_cacheDisk.apply(cacheRoot, &stats);
        return stats;
    }

private:
    static int readLogicalCores()
    {
        const DWORD active = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        int logical = active != 0 ? int(active) : 0;
        const int ideal = QThread::idealThreadCount();
        if (ideal > logical)
            logical = ideal;
        return logical > 0 ? logical : 1;
    }

    // Toolhelp is the only cheap way to enumerate every thread of the process
    // (GetProcessTimes cannot do it and NtQuerySystemInformation is undocumented).
    static int countThreads()
    {
        const HANDLE snapshot =
            CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE)
            return 0;
        int threads = 0;
        const DWORD pid = GetCurrentProcessId();
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        if (Thread32First(snapshot, &entry))
        {
            do
            {
                if (entry.th32OwnerProcessID == pid)
                    ++threads;
            } while (Thread32Next(snapshot, &entry));
        }
        CloseHandle(snapshot);
        return threads;
    }

    // Windows has no load average.  GetSystemTimes gives the system-wide busy
    // fraction, which is multiplied by the logical core count to land on the
    // same scale as Linux load, then smoothed with the exponential moving
    // average the kernel uses for its 1/5/15 min figures:
    // alpha = 1 - exp(-dt / window).  This is a local approximation, not the
    // run-queue length Linux reports.
    void sampleSystemLoad(SystemStats* stats)
    {
        const double elapsed =
            m_loadClock.isValid() ? m_loadClock.nsecsElapsed() / 1e9 : 0.0;
        m_loadClock.restart();

        FILETIME idleTime{};
        FILETIME kernelTime{};
        FILETIME userTime{};
        if (GetSystemTimes(&idleTime, &kernelTime, &userTime))
        {
            const quint64 idle = fileTimeToU64(idleTime);
            // Kernel time already includes idle time; total = kernel + user.
            const quint64 kernel = fileTimeToU64(kernelTime);
            const quint64 user = fileTimeToU64(userTime);
            if (m_hasSystemSample)
            {
                const quint64 kernelDelta = kernel - m_lastKernel;
                const quint64 userDelta = user - m_lastUser;
                const quint64 idleDelta = idle - m_lastIdle;
                const quint64 totalDelta = kernelDelta + userDelta;
                if (totalDelta > 0 && idleDelta <= totalDelta)
                {
                    const double busy =
                        double(totalDelta - idleDelta) / double(totalDelta);
                    const double instant = busy * double(m_logicalCores);
                    if (!m_hasLoad)
                    {
                        m_load1 = m_load5 = m_load15 = instant;
                        m_hasLoad = true;
                    }
                    else
                    {
                        m_load1 = blend(m_load1, instant, elapsed, 60.0);
                        m_load5 = blend(m_load5, instant, elapsed, 300.0);
                        m_load15 = blend(m_load15, instant, elapsed, 900.0);
                    }
                }
            }
            m_lastIdle = idle;
            m_lastKernel = kernel;
            m_lastUser = user;
            m_hasSystemSample = true;
        }

        stats->load1 = m_load1;
        stats->load5 = m_load5;
        stats->load15 = m_load15;
    }

    static double blend(double previous, double instant, double dtSeconds,
                        double windowSeconds)
    {
        if (dtSeconds <= 0.0)
            return previous;
        const double alpha = 1.0 - std::exp(-dtSeconds / windowSeconds);
        return previous + alpha * (instant - previous);
    }

    QElapsedTimer m_cpuClock;
    quint64 m_lastCpuTicks = 0;
    bool m_hasCpuSample = false;

    QElapsedTimer m_threadClock;
    int m_threadCount = 0;

    QElapsedTimer m_loadClock;
    quint64 m_lastIdle = 0;
    quint64 m_lastKernel = 0;
    quint64 m_lastUser = 0;
    bool m_hasSystemSample = false;
    bool m_hasLoad = false;
    int m_logicalCores = 1;
    double m_load1 = 0.0;
    double m_load5 = 0.0;
    double m_load15 = 0.0;

    CacheDiskScanner m_cacheDisk;
};

#endif // Q_OS_WIN

} // namespace

std::unique_ptr<SystemStatsProvider> SystemStatsProvider::create()
{
#if defined(Q_OS_WIN)
    return std::make_unique<WindowsSystemStatsProvider>();
#elif defined(Q_OS_LINUX)
    return std::make_unique<LinuxSystemStatsProvider>();
#else
    return std::make_unique<UnsupportedSystemStatsProvider>();
#endif
}

} // namespace pvf::perf
