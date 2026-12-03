#include "assets/Pvhtml.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QStringList>
#include <QTemporaryDir>

#if defined(Q_OS_WIN)
#include "common/ConsoleProcess.h"
#endif

namespace pvf::assets {

namespace {

// Guard rails for untrusted .pvhtml archives. The cap matches asset.import's
// single-file limit; a bundle is a collection of small web assets.
constexpr int kMaxBundleFiles = 10000;
constexpr qint64 kMaxBundleBytes = 2LL * 1024LL * 1024LL * 1024LL;

void setError(QString* error, const QString& message)
{
    if (error)
        *error = message;
}

bool isSafeRelativePath(const QString& path)
{
    if (path.isEmpty() || path.contains(QLatin1Char('\0')))
        return false;
    const QString native = QDir::fromNativeSeparators(path);
    if (QDir::isAbsolutePath(native))
        return false;
    if (native.size() >= 2 && native[0].isLetter() && native[1] == QLatin1Char(':'))
        return false;
    const QString clean = QDir::cleanPath(native);
    return clean != QStringLiteral("..") && !clean.startsWith(QStringLiteral("../"))
           && !clean.startsWith(QLatin1Char('/'));
}

bool copyFile(const QString& source, const QString& target, QString* error)
{
    if (!QDir().mkpath(QFileInfo(target).absolutePath()))
    {
        setError(error, QStringLiteral("无法创建目录: %1")
                            .arg(QFileInfo(target).absolutePath()));
        return false;
    }
    if (!QFile::copy(source, target))
    {
        setError(error, QStringLiteral("无法复制文件: %1 -> %2").arg(source, target));
        return false;
    }
    return true;
}

bool copyTreeContents(const QString& sourceDir, const QString& destDir,
                      QString* error, qint64* totalBytes = nullptr,
                      int* fileCount = nullptr)
{
    if (!QDir().mkpath(destDir))
    {
        setError(error, QStringLiteral("无法创建目录: %1").arg(destDir));
        return false;
    }

    const QDir source(sourceDir);
    const QFileInfoList entries = source.entryInfoList(
        QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System,
        QDir::Name);
    for (const QFileInfo& entry : entries)
    {
        if (entry.isSymLink())
        {
            setError(error, QStringLiteral("pvhtml 包内不允许符号链接: %1")
                                .arg(entry.fileName()));
            return false;
        }
        const QString target = destDir + QLatin1Char('/') + entry.fileName();
        if (entry.isDir())
        {
            if (!copyTreeContents(entry.absoluteFilePath(), target, error,
                                  totalBytes, fileCount))
                return false;
        }
        else
        {
            if (fileCount && ++(*fileCount) > kMaxBundleFiles)
            {
                setError(error, QStringLiteral("pvhtml 包文件数超过上限 %1")
                                    .arg(kMaxBundleFiles));
                return false;
            }
            if (totalBytes)
            {
                *totalBytes += entry.size();
                if (*totalBytes > kMaxBundleBytes)
                {
                    setError(error,
                             QStringLiteral("pvhtml 包总大小超过上限 %1 字节")
                                 .arg(kMaxBundleBytes));
                    return false;
                }
            }
            if (!copyFile(entry.absoluteFilePath(), target, error))
                return false;
        }
    }
    return true;
}

// Everything the import path needs from a zip listing: the entry names, and
// the sum of the uncompressed sizes (used to reject zip bombs before any
// extraction happens).
struct ZipListing
{
    QStringList entries;
    qint64 totalUncompressedBytes = 0;
};

// Shared validation for both backends. The platform-specific half only has to
// produce a listing; path, count and size rules live here so Unix and Windows
// cannot drift apart.
bool validateZipListing(const ZipListing& listing, QString* error)
{
    int entryCount = 0;
    for (const QString& rawEntry : listing.entries)
    {
        QString entry = rawEntry.trimmed();
        if (entry.isEmpty())
            continue;
        entry.replace(QLatin1Char('\\'), QLatin1Char('/'));
        if (!isSafeRelativePath(entry))
        {
            setError(error, QStringLiteral("zip 包含不安全的路径: %1").arg(entry));
            return false;
        }
        if (++entryCount > kMaxBundleFiles)
        {
            setError(error, QStringLiteral("zip 文件数超过上限 %1")
                                .arg(kMaxBundleFiles));
            return false;
        }
    }
    if (listing.totalUncompressedBytes > kMaxBundleBytes)
    {
        setError(error, QStringLiteral("zip 解包后总大小超过上限 %1 字节")
                            .arg(kMaxBundleBytes));
        return false;
    }
    return true;
}

#if defined(Q_OS_WIN)

// PowerShell single-quoted strings are literal except for `'`, which is
// escaped by doubling. Everything else (backslashes, `$`, spaces, Chinese)
// needs no treatment.
QString quotePowerShellLiteral(const QString& value)
{
    QString escaped = value;
    escaped.replace(QLatin1Char('\''), QStringLiteral("''"));
    return QLatin1Char('\'') + escaped + QLatin1Char('\'');
}

QString findPowerShell(QString* error)
{
    const QString powershell =
        QStandardPaths::findExecutable(QStringLiteral("powershell.exe"));
    if (powershell.isEmpty())
        setError(error, QStringLiteral("需要 PowerShell 才能导入 zip 格式的 pvhtml"));
    return powershell;
}

// Fail fast instead of leaving half a listing behind.
//
// Do NOT touch [Console]::OutputEncoding here: Qt starts console children of a
// GUI process with CREATE_NO_WINDOW, so the child has no console and the
// property setter throws an IOException ("The handle is invalid"), which would
// make every import fail before the try block. Entry names are therefore sent
// as ASCII Base64 (see readZipListingWindows), which is immune to the code page
// PowerShell picks when stdout is redirected.
QString powerShellPrelude()
{
    return QStringLiteral("$ErrorActionPreference='Stop';");
}

QString powerShellFailureDetails(QProcess& process)
{
    QString details = QString::fromLocal8Bit(process.readAllStandardError()).trimmed();
    if (details.isEmpty())
        details = process.errorString();
    return details;
}

bool readZipListingWindows(const QString& zipPath, ZipListing* listing, QString* error)
{
    const QString powershell = findPowerShell(error);
    if (powershell.isEmpty())
        return false;

    const QString script =
        powerShellPrelude()
        + QStringLiteral(
              "Add-Type -AssemblyName System.IO.Compression.FileSystem;"
              "try {"
              " $archive=[System.IO.Compression.ZipFile]::OpenRead(%1);"
              " try {"
              "  $archive.Entries | ForEach-Object {"
              " $_.Length.ToString() + [char]9 +"
              " [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($_.FullName))"
              " }"
              " } finally { $archive.Dispose() }"
              "} catch { [Console]::Error.WriteLine($_.Exception.Message); exit 1 }")
              .arg(quotePowerShellLiteral(QDir::toNativeSeparators(zipPath)));

    QProcess process;
    pvf::hideConsoleWindow(process);
    process.start(powershell, {QStringLiteral("-NoProfile"),
                               QStringLiteral("-NonInteractive"),
                               QStringLiteral("-Command"), script});
    if (!process.waitForFinished(120000)
        || process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
    {
        setError(error, QStringLiteral("无法读取 zip 内容: %1")
                            .arg(powerShellFailureDetails(process)));
        return false;
    }

    QByteArray output = process.readAllStandardOutput();
    if (output.startsWith("\xEF\xBB\xBF"))
        output.remove(0, 3);
    const QList<QByteArray> lines = output.split('\n');
    for (const QByteArray& rawLine : lines)
    {
        // Only ASCII is on the wire: "<decimal size><TAB><Base64(UTF-8 name)>".
        const QString line = QString::fromLatin1(rawLine).trimmed();
        if (line.isEmpty())
            continue;
        const qsizetype tab = line.indexOf(QLatin1Char('\t'));
        bool ok = false;
        const qint64 size = tab > 0 ? line.left(tab).toLongLong(&ok) : 0;
        const QByteArray nameBytes =
            tab > 0 ? QByteArray::fromBase64(line.mid(tab + 1).toLatin1(),
                                             QByteArray::Base64Encoding)
                    : QByteArray();
        const QString entry = QString::fromUtf8(nameBytes);
        if (tab <= 0 || !ok || size < 0 || nameBytes.isEmpty() || entry.isEmpty())
        {
            setError(error, QStringLiteral("无法解析 zip 条目: %1").arg(line));
            return false;
        }
        listing->entries.append(entry);
        // Saturate instead of overflowing on a hostile entry size.
        if (size > kMaxBundleBytes
            || listing->totalUncompressedBytes > kMaxBundleBytes - size)
        {
            listing->totalUncompressedBytes = kMaxBundleBytes + 1;
        }
        else
        {
            listing->totalUncompressedBytes += size;
        }
    }
    return true;
}

#else

bool readZipListingUnix(const QString& zipPath, ZipListing* listing, QString* error)
{
    const QString unzip = QStandardPaths::findExecutable(QStringLiteral("unzip"));
    if (unzip.isEmpty())
    {
        setError(error, QStringLiteral("需要 unzip 才能导入 zip 格式的 pvhtml"));
        return false;
    }

    QProcess list;
    list.start(unzip, {QStringLiteral("-Z1"), zipPath});
    if (!list.waitForFinished(120000) || list.exitStatus() != QProcess::NormalExit
        || list.exitCode() != 0)
    {
        setError(error, QStringLiteral("无法读取 zip 内容: %1")
                            .arg(QString::fromLocal8Bit(list.readAllStandardError()).trimmed()));
        return false;
    }

    const QList<QByteArray> lines = list.readAllStandardOutput().split('\n');
    for (const QByteArray& rawLine : lines)
    {
        const QString entry = QString::fromLocal8Bit(rawLine).trimmed();
        if (entry.isEmpty())
            continue;
        listing->entries.append(entry);
    }

    // Reject zip bombs before extraction. `unzip -Z -l` prints one line per
    // entry plus a trailer; the uncompressed size is the fourth field.
    QProcess info;
    info.start(unzip, {QStringLiteral("-Z"), QStringLiteral("-l"), zipPath});
    if (!info.waitForFinished(120000)
        || info.exitStatus() != QProcess::NormalExit || info.exitCode() != 0)
    {
        setError(error, QStringLiteral("无法读取 zip 大小: %1")
                            .arg(QString::fromLocal8Bit(
                                     info.readAllStandardError())
                                     .trimmed()));
        return false;
    }
    qint64 totalBytes = 0;
    const QList<QByteArray> infoLines = info.readAllStandardOutput().split('\n');
    for (const QByteArray& rawLine : infoLines)
    {
        const QString line = QString::fromLocal8Bit(rawLine).trimmed();
        if (line.isEmpty() || (line[0] != QLatin1Char('-')
                               && line[0] != QLatin1Char('d')))
            continue;
        const QStringList fields = line.split(QRegularExpression(QStringLiteral("\\s+")),
                                              Qt::SkipEmptyParts);
        if (fields.size() < 4)
            continue;
        bool ok = false;
        const qint64 size = fields.at(3).toLongLong(&ok);
        if (!ok)
            continue;
        totalBytes += size;
    }
    listing->totalUncompressedBytes = totalBytes;
    return true;
}

#endif // Q_OS_WIN

bool validateZipEntries(const QString& zipPath, QString* error)
{
    ZipListing listing;
#if defined(Q_OS_WIN)
    if (!readZipListingWindows(zipPath, &listing, error))
        return false;
#else
    if (!readZipListingUnix(zipPath, &listing, error))
        return false;
#endif
    return validateZipListing(listing, error);
}

bool extractZip(const QString& zipPath, const QString& destDir, QString* error)
{
#if defined(Q_OS_WIN)
    const QString powershell = findPowerShell(error);
    if (powershell.isEmpty())
        return false;

    const QString script =
        powerShellPrelude()
        + QStringLiteral(
              "try { Expand-Archive -LiteralPath %1 -DestinationPath %2 -Force }"
              " catch { [Console]::Error.WriteLine($_.Exception.Message); exit 1 }")
              .arg(quotePowerShellLiteral(QDir::toNativeSeparators(zipPath)),
                   quotePowerShellLiteral(QDir::toNativeSeparators(destDir)));

    QProcess process;
    pvf::hideConsoleWindow(process);
    process.start(powershell, {QStringLiteral("-NoProfile"),
                               QStringLiteral("-NonInteractive"),
                               QStringLiteral("-Command"), script});
    if (!process.waitForFinished(300000)
        || process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
    {
        setError(error, QStringLiteral("zip 解包失败: %1")
                            .arg(powerShellFailureDetails(process)));
        return false;
    }
    return true;
#else
    const QString unzip = QStandardPaths::findExecutable(QStringLiteral("unzip"));
    if (unzip.isEmpty())
    {
        setError(error, QStringLiteral("需要 unzip 才能导入 zip 格式的 pvhtml"));
        return false;
    }

    QProcess process;
    process.start(unzip, {QStringLiteral("-q"), QStringLiteral("-o"), zipPath,
                          QStringLiteral("-d"), destDir});
    if (!process.waitForFinished(300000) || process.exitStatus() != QProcess::NormalExit
        || process.exitCode() != 0)
    {
        setError(error, QStringLiteral("zip 解包失败: %1")
                            .arg(QString::fromLocal8Bit(process.readAllStandardError()).trimmed()));
        return false;
    }
    return true;
#endif
}

QString findBundleRoot(const QString& stageDir)
{
    const QFileInfo stage(stageDir);
    if (QFileInfo::exists(stageDir + QStringLiteral("/pvhtml.json"))
        || QFileInfo::exists(stageDir + QStringLiteral("/index.html")))
    {
        return stage.absoluteFilePath();
    }

    QStringList dirs = QDir(stageDir).entryList(
        QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden, QDir::Name);
    dirs.removeAll(QStringLiteral("__MACOSX"));
    if (dirs.size() == 1)
    {
        const QString candidate = stage.absoluteFilePath() + QLatin1Char('/') + dirs.first();
        if (QFileInfo::exists(candidate + QStringLiteral("/pvhtml.json"))
            || QFileInfo::exists(candidate + QStringLiteral("/index.html")))
        {
            return candidate;
        }
    }
    return stage.absoluteFilePath();
}

bool readManifest(const QString& bundleRoot, PvhtmlManifest* manifest, QString* error)
{
    PvhtmlManifest result;
    const QString manifestPath = bundleRoot + QStringLiteral("/pvhtml.json");
    const QFileInfo manifestInfo(manifestPath);
    if (manifestInfo.isSymLink())
    {
        setError(error, QStringLiteral("pvhtml.json 不能是符号链接: %1").arg(manifestPath));
        return false;
    }
    if (!manifestInfo.exists())
    {
        *manifest = result;
        return true;
    }
    if (!manifestInfo.isFile())
    {
        setError(error, QStringLiteral("pvhtml.json 不是普通文件: %1").arg(manifestPath));
        return false;
    }

    QFile file(manifestPath);
    if (!file.open(QIODevice::ReadOnly))
    {
        setError(error, QStringLiteral("无法读取 %1: %2").arg(manifestPath, file.errorString()));
        return false;
    }
    if (file.size() > 1024 * 1024)
    {
        setError(error, QStringLiteral("pvhtml.json 超过 1MB 上限: %1").arg(manifestPath));
        return false;
    }

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject())
    {
        setError(error, QStringLiteral("pvhtml.json 不是有效的 JSON 对象: %1")
                            .arg(parseError.errorString()));
        return false;
    }

    const QJsonObject object = document.object();
    if (object.contains(QStringLiteral("entry")))
    {
        const QJsonValue entry = object.value(QStringLiteral("entry"));
        if (!entry.isString() || entry.toString().isEmpty())
        {
            setError(error, QStringLiteral("pvhtml.json 的 entry 必须是非空字符串"));
            return false;
        }
        result.entry = entry.toString();
        if (!isSafeRelativePath(result.entry))
        {
            setError(error, QStringLiteral("pvhtml.json 的 entry 不是安全的相对路径: %1")
                                .arg(result.entry));
            return false;
        }
    }

    const QJsonValue logicalSize = object.value(QStringLiteral("logicalSize"));
    if (logicalSize.isObject())
    {
        const QJsonObject size = logicalSize.toObject();
        const QJsonValue width = size.value(QStringLiteral("width"));
        const QJsonValue height = size.value(QStringLiteral("height"));
        if (!width.isDouble() || !height.isDouble() || width.toInt() <= 0
            || height.toInt() <= 0)
        {
            setError(error, QStringLiteral("pvhtml.json 的 logicalSize.width/height 无效"));
            return false;
        }
        result.logicalSize = QSize(width.toInt(), height.toInt());
    }
    else if (logicalSize.isArray())
    {
        const QJsonArray size = logicalSize.toArray();
        if (size.size() != 2 || !size[0].isDouble() || !size[1].isDouble()
            || size[0].toInt() <= 0 || size[1].toInt() <= 0)
        {
            setError(error, QStringLiteral("pvhtml.json 的 logicalSize 数组无效"));
            return false;
        }
        result.logicalSize = QSize(size[0].toInt(), size[1].toInt());
    }
    else if (logicalSize.isUndefined())
    {
        const QJsonValue width = object.value(QStringLiteral("width"));
        const QJsonValue height = object.value(QStringLiteral("height"));
        if (width.isDouble() && height.isDouble() && width.toInt() > 0
            && height.toInt() > 0)
        {
            result.logicalSize = QSize(width.toInt(), height.toInt());
        }
    }
    else
    {
        setError(error, QStringLiteral("pvhtml.json 的 logicalSize 格式无效"));
        return false;
    }

    const QJsonValue variables = object.value(QStringLiteral("variables"));
    if (!variables.isUndefined())
    {
        if (!variables.isObject())
        {
            setError(error, QStringLiteral("pvhtml.json 的 variables 必须是对象"));
            return false;
        }
        result.variables = variables.toObject().toVariantMap();
    }

    const QJsonValue timeDependent = object.value(QStringLiteral("timeDependent"));
    if (!timeDependent.isUndefined())
    {
        if (!timeDependent.isBool())
        {
            setError(error, QStringLiteral("pvhtml.json 的 timeDependent 必须是布尔值"));
            return false;
        }
        result.timeDependent = timeDependent.toBool();
    }

    *manifest = result;
    return true;
}

} // namespace

bool importPvhtml(const QString& sourceDirOrZip, const QString& destDir,
                  PvhtmlManifest* manifest, QString* error)
{
    const QFileInfo source(sourceDirOrZip);
    if (!source.exists())
    {
        setError(error, QStringLiteral("pvhtml 源不存在: %1").arg(sourceDirOrZip));
        return false;
    }

    QTemporaryDir stage;
    if (!stage.isValid())
    {
        setError(error, QStringLiteral("无法创建临时目录"));
        return false;
    }

    QString bundleRoot;
    if (source.isDir())
    {
        bundleRoot = source.absoluteFilePath();
    }
    else if (source.isFile())
    {
        QString zipError;
        if (!validateZipEntries(source.absoluteFilePath(), &zipError)
            || !extractZip(source.absoluteFilePath(), stage.path(), &zipError))
        {
            setError(error, zipError.isEmpty() ? QStringLiteral("zip 解包失败") : zipError);
            return false;
        }
        bundleRoot = findBundleRoot(stage.path());
    }
    else
    {
        setError(error, QStringLiteral("不支持的 pvhtml 源: %1").arg(sourceDirOrZip));
        return false;
    }

    if (QFileInfo(bundleRoot).isSymLink())
    {
        setError(error, QStringLiteral("pvhtml 包根目录不能是符号链接"));
        return false;
    }

    PvhtmlManifest parsed;
    if (!readManifest(bundleRoot, &parsed, error))
        return false;

    const QString entryPath = bundleRoot + QLatin1Char('/') + parsed.entry;
    if (!QFileInfo(entryPath).isFile())
    {
        setError(error, QStringLiteral("pvhtml 缺少入口文件: %1").arg(parsed.entry));
        return false;
    }

    const QString sourceAbsolute = QDir(bundleRoot).absolutePath();
    const QString destinationAbsolute = QFileInfo(destDir).absoluteFilePath();
    if (destinationAbsolute == sourceAbsolute
        || destinationAbsolute.startsWith(sourceAbsolute + QLatin1Char('/')))
    {
        setError(error, QStringLiteral("目标目录不能位于 pvhtml 源目录内部"));
        return false;
    }

    const QFileInfo destination(destDir);
    if (destination.exists() && !destination.isDir())
    {
        setError(error, QStringLiteral("目标路径不是目录: %1").arg(destDir));
        return false;
    }
    if (destination.isDir() && !QDir(destDir).isEmpty())
    {
        setError(error, QStringLiteral("目标目录必须为空: %1").arg(destDir));
        return false;
    }
    if (!QDir().mkpath(destDir))
    {
        setError(error, QStringLiteral("无法创建目标目录: %1").arg(destDir));
        return false;
    }

    qint64 totalBytes = 0;
    int fileCount = 0;
    if (!copyTreeContents(bundleRoot, destDir, error, &totalBytes, &fileCount))
        return false;

    if (manifest)
        *manifest = parsed;
    return true;
}

} // namespace pvf::assets
