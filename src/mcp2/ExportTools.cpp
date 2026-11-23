#include "mcp2/ExportTools.h"

#include "mcp2/ExportSession.h"

#include "export2/Export.h"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>

namespace pvf::mcp2::detail {

namespace {

constexpr int kMaxExportSide = 8192;
// MP4 is the only container export2 writes; .mov is accepted because it is the
// same ISO-BMFF family the user asked for, but the file is always H.264/AAC.
const QStringList& allowedSuffixes()
{
    static const QStringList suffixes{QStringLiteral("mp4"),
                                      QStringLiteral("mov")};
    return suffixes;
}

// export.status reads only the plain data below, so the progress callback can
// publish it from the export thread without touching the project.
struct ExportJobState
{
    QString id;
    std::atomic_bool running{false};
    std::atomic_bool cancel{false};
    std::atomic_int framesWritten{0};
    std::atomic_int totalFrames{0};
    std::atomic<double> etaSeconds{0.0};
    QString outputPath;
    qint64 startedAt = 0;
    qint64 finishedAt = 0;
    bool ok = false;
    QString error;
    QStringList warnings;
};

// One export at a time per process: two encodes would fight over the encoder
// and the same project snapshot.  The slot outlives a single Service because
// the tool runs long enough for an MCP client to reconnect.
std::mutex& jobMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::shared_ptr<ExportJobState>& currentJob()
{
    static std::shared_ptr<ExportJobState> job;
    return job;
}

} // namespace

bool exportJobRunning()
{
    std::lock_guard<std::mutex> lock(jobMutex());
    const std::shared_ptr<ExportJobState>& job = currentJob();
    return job && job->running.load(std::memory_order_relaxed);
}

void cancelExportJob()
{
    std::lock_guard<std::mutex> lock(jobMutex());
    const std::shared_ptr<ExportJobState>& job = currentJob();
    if (job && job->running.load(std::memory_order_relaxed))
        job->cancel.store(true, std::memory_order_relaxed);
}

namespace {

QString normalizeOutputPath(const QJsonObject& args, Result* error)
{
    QString raw;
    if (!readString(args, "outputPath", &raw, error, true))
        return QString();

    // Reject relative paths here instead of resolving them against the
    // editor's cwd, which the AI cannot see.
    const QFileInfo info(raw);
    if (!info.isAbsolute())
    {
        *error = failure(QStringLiteral("invalid_argument"),
                         QStringLiteral("outputPath 必须是绝对路径"),
                         QJsonObject{{QStringLiteral("outputPath"), raw}});
        return QString();
    }
    if (!allowedSuffixes().contains(info.suffix().toLower()))
    {
        QJsonObject details;
        details.insert(QStringLiteral("outputPath"), raw);
        details.insert(QStringLiteral("allowedSuffixes"),
                       QJsonArray::fromStringList(allowedSuffixes()));
        *error = failure(QStringLiteral("invalid_argument"),
                         QStringLiteral("outputPath 扩展名必须是 .mp4 或 .mov"),
                         details);
        return QString();
    }
    const QDir directory = info.absoluteDir();
    if (!directory.exists())
    {
        *error = failure(QStringLiteral("invalid_argument"),
                         QStringLiteral("outputPath 所在目录不存在"),
                         QJsonObject{{QStringLiteral("outputPath"),
                                      info.absoluteFilePath()}});
        return QString();
    }
    return directory.filePath(info.fileName());
}

// True when the exported range contains a video/HTML asset entity.  Images are
// drawn from the asset store directly; only these two kinds need a frame
// provider, so a vector/image-only project exports without one.
bool rangeNeedsFrameProviders(const model::Project& project, int startFrame,
                              int endFrame)
{
    for (auto it = project.entities.constBegin();
         it != project.entities.constEnd(); ++it)
    {
        const model::Entity& entity = it.value();
        if (entity.content.kind != ContentKind::Asset)
            continue;
        const AssetType type = entity.content.asset.type;
        if (type != AssetType::Video && type != AssetType::Html)
            continue;
        if (entity.end >= startFrame && entity.start < endFrame)
            return true;
    }
    return false;
}

QJsonObject jobJson(const ExportJobState& job)
{
    const QJsonObject data{
        {QStringLiteral("jobId"), job.id},
        {QStringLiteral("state"), QStringLiteral("running")},
        {QStringLiteral("outputPath"), job.outputPath},
        {QStringLiteral("framesWritten"),
         job.framesWritten.load(std::memory_order_relaxed)},
        {QStringLiteral("totalFrames"),
         job.totalFrames.load(std::memory_order_relaxed)},
        {QStringLiteral("etaSeconds"),
         job.etaSeconds.load(std::memory_order_relaxed)},
    };
    return data;
}

} // namespace

Result exportVideo(Tx& tx, const QJsonObject& args)
{
    Result error;
    const QString outputPath = normalizeOutputPath(args, &error);
    if (outputPath.isEmpty())
        return error;

    bool overwrite = false;
    if (!readBool(args, "overwrite", &overwrite, &error))
        return error;
    if (QFileInfo::exists(outputPath) && !overwrite)
    {
        QJsonObject details;
        details.insert(QStringLiteral("outputPath"), outputPath);
        details.insert(QStringLiteral("reason"), QStringLiteral("output_exists"));
        return failure(QStringLiteral("conflict"),
                       QStringLiteral("输出文件已存在；确认覆盖请传 overwrite=true"),
                       details);
    }

    const model::Project& project = tx.p();
    Uuid cameraUuid = tx.viewState.cameraUuid;
    if (!readUuid(args, "cameraUuid", &cameraUuid, &error, false, false))
        return error;
    if (cameraUuid.isEmpty())
        return failure(QStringLiteral("invalid_argument"),
                       QStringLiteral("没有活动摄像机；请先选中摄像机或传 cameraUuid"));
    const model::Entity* camera = findEntity(project, cameraUuid);
    if (!camera || camera->content.kind != ContentKind::Camera)
        return failure(QStringLiteral("invalid_argument"),
                       QStringLiteral("cameraUuid 必须是已存在的摄像机实体"),
                       QJsonObject{{QStringLiteral("cameraUuid"), cameraUuid}});

    int startFrame = camera->start;
    int endFrame = camera->end + 1; // exclusive
    if (!readInt(args, "startFrame", &startFrame, &error)
        || !readInt(args, "endFrame", &endFrame, &error))
        return error;
    // The public range is the closed [startFrame, endFrame] the rest of the API
    // uses; export2 takes a half-open end.
    if (args.contains(QStringLiteral("endFrame")))
        endFrame += 1;

    if (startFrame < camera->start || endFrame > camera->end + 1
        || endFrame <= startFrame)
    {
        QJsonObject details;
        details.insert(QStringLiteral("cameraStart"), camera->start);
        details.insert(QStringLiteral("cameraEnd"), camera->end);
        return failure(QStringLiteral("invalid_argument"),
                       QStringLiteral("导出范围必须位于摄像机范围 "
                                      "[start,end] 内且非空"),
                       details);
    }

    int crf = 20;
    if (!readInt(args, "crf", &crf, &error))
        return error;
    if (crf < 0 || crf > 51)
        return failure(QStringLiteral("invalid_argument"),
                       QStringLiteral("crf 必须在 0..51"));

    QSize outputSize;
    int width = 0;
    int height = 0;
    if (!readInt(args, "width", &width, &error)
        || !readInt(args, "height", &height, &error))
        return error;
    if (width > 0 || height > 0)
    {
        // Same aspect-preserving rule as preview.render_frame.
        if (width <= 0)
        {
            if (project.settings.height <= 0)
                height = 0;
            else
                width = int(std::lround(double(height)
                                        * project.settings.width
                                        / project.settings.height));
        }
        else if (height <= 0)
        {
            if (project.settings.width <= 0)
                width = 0;
            else
                height = int(std::lround(double(width)
                                         * project.settings.height
                                         / project.settings.width));
        }
        if (width < 1 || height < 1 || width > kMaxExportSide
            || height > kMaxExportSide)
        {
            return failure(QStringLiteral("invalid_argument"),
                           QStringLiteral("width/height 必须在 1..%1")
                               .arg(kMaxExportSide));
        }
        outputSize = QSize(width, height);
    }

    int fps = project.settings.fps;
    if (!readInt(args, "fps", &fps, &error))
        return error;
    if (fps <= 0)
        return failure(QStringLiteral("invalid_argument"),
                       QStringLiteral("fps 必须大于 0"));

    if (tx.stopped)
        return stoppedByHuman();

    const QSize exportSize =
        outputSize.isEmpty()
            ? QSize(std::max(2, project.settings.width & ~1),
                    std::max(2, project.settings.height & ~1))
            : QSize(std::max(2, outputSize.width() & ~1),
                    std::max(2, outputSize.height() & ~1));

    // Frames come from the editor's MediaExportSession.  Ask the editor for a
    // snapshot covering this range/size every time: providers left over from an
    // earlier export decode a stale project and must never be reused.  An empty
    // outputSize means "the project canvas" and is forwarded as such.
    if (ExportFrameProviderInstaller installer = exportFrameProviderInstaller())
        installer(startFrame, endFrame, outputSize);

    model::Project exportProject = project;
    render2::FrameProvider videoFrame;
    render2::FrameProvider htmlFrame;
    const bool providersReady =
        takeExportFrameProviders(&exportProject, &videoFrame, &htmlFrame);
    // The copies above own everything they need (the providers keep the
    // editor's snapshot alive), so the process-wide installation can be
    // dropped now: a stale one must never be reused by the next export.
    clearInstalledExport();
    if (!providersReady && rangeNeedsFrameProviders(project, startFrame, endFrame))
    {
        // Without providers render2 draws placeholder cards for video/HTML
        // layers, so the encode would either fail on the first such frame or -
        // worse - look like a finished video.
        return failure(
            QStringLiteral("not_available"),
            QStringLiteral("没有可用的素材帧来源（编辑器未注入导出帧提供者）；"
                           "此时导出只会得到占位图，请在 PVForge 窗口里导出视频"),
            QJsonObject{{QStringLiteral("reason"),
                         QStringLiteral("export_frame_providers_missing")}});
    }

    std::shared_ptr<ExportJobState> job;
    {
        // Reuse the state exportJobRunning() just took the lock for: taking the
        // same mutex twice here would deadlock.
        std::lock_guard<std::mutex> lock(jobMutex());
        const bool busy = currentJob()
                          && currentJob()->running.load(std::memory_order_relaxed);
        if (busy)
        {
            return failure(QStringLiteral("conflict"),
                           QStringLiteral("已有导出任务在进行中，先等它结束"));
        }
        job = std::make_shared<ExportJobState>();
        job->id = QStringLiteral("export-")
                  + QString::number(QDateTime::currentMSecsSinceEpoch());
        job->outputPath = outputPath;
        job->startedAt = QDateTime::currentMSecsSinceEpoch();
        job->running.store(true, std::memory_order_relaxed);
        currentJob() = job;
    }

    export2::Options options;
    options.outputPath = outputPath;
    options.cameraUuid = cameraUuid;
    options.startFrame = startFrame;
    options.endFrame = endFrame;
    options.outputSize = outputSize;
    options.outputFps = fps;
    options.crf = crf;
    options.overwrite = overwrite;
    options.videoFrame = videoFrame;
    options.htmlFrame = htmlFrame;
    options.progress = [job](int frame, int total, double eta) {
        job->framesWritten.store(frame, std::memory_order_relaxed);
        job->totalFrames.store(total, std::memory_order_relaxed);
        job->etaSeconds.store(eta, std::memory_order_relaxed);
        return !job->cancel.load(std::memory_order_relaxed);
    };

    QElapsedTimer timer;
    timer.start();
    const export2::Result encoded =
        export2::exportVideo(exportProject, tx.store->assets(), options);
    job->running.store(false, std::memory_order_relaxed);
    job->finishedAt = QDateTime::currentMSecsSinceEpoch();
    job->ok = encoded.ok;
    job->error = encoded.error;
    job->warnings = encoded.warnings;

    if (!encoded.ok)
    {
        // export2 writes to <path>.part.mp4 and removes it on every failure, so
        // nothing is left behind even when the encode dies mid-way.
        QFile::remove(outputPath + QStringLiteral(".part.mp4"));
        const bool cancelled = encoded.error == QLatin1String("cancelled");
        QJsonObject details;
        details.insert(QStringLiteral("outputPath"), outputPath);
        details.insert(QStringLiteral("encoderError"), encoded.error);
        if (!encoded.warnings.isEmpty())
            details.insert(QStringLiteral("warnings"),
                           QJsonArray::fromStringList(encoded.warnings));
        return failure(
            cancelled ? QStringLiteral("stopped_by_human")
                      : QStringLiteral("internal_error"),
            cancelled ? QStringLiteral("导出已取消，未写出文件")
                      : QStringLiteral("导出失败：%1").arg(encoded.error),
            details);
    }

    QJsonObject data = jobJson(*job);
    data.insert(QStringLiteral("state"), QStringLiteral("done"));
    data.insert(QStringLiteral("width"), exportSize.width());
    data.insert(QStringLiteral("height"), exportSize.height());
    data.insert(QStringLiteral("fps"), fps);
    data.insert(QStringLiteral("crf"), crf);
    data.insert(QStringLiteral("framesWritten"), encoded.framesWritten);
    data.insert(QStringLiteral("totalFrames"), encoded.framesWritten);
    data.insert(QStringLiteral("startFrame"), startFrame);
    data.insert(QStringLiteral("endFrame"), endFrame - 1);
    data.insert(QStringLiteral("elapsedSeconds"),
                double(timer.elapsed()) / 1000.0);
    data.insert(QStringLiteral("cameraUuid"), cameraUuid);
    data.insert(QStringLiteral("warnings"),
                QJsonArray::fromStringList(encoded.warnings));
    return success(data);
}

Result exportStatus(Tx& tx, const QJsonObject& args)
{
    Q_UNUSED(tx);
    Result error;
    QString jobId;
    if (!readString(args, "jobId", &jobId, &error))
        return error;

    std::shared_ptr<ExportJobState> job;
    {
        std::lock_guard<std::mutex> lock(jobMutex());
        job = currentJob();
    }
    if (!job)
        return failure(QStringLiteral("not_available"),
                       QStringLiteral("当前没有导出任务"));
    if (!jobId.isEmpty() && jobId != job->id)
    {
        return failure(QStringLiteral("invalid_argument"),
                       QStringLiteral("jobId 与当前导出任务不符"),
                       QJsonObject{{QStringLiteral("jobId"), job->id}});
    }

    const bool running = job->running.load(std::memory_order_relaxed);
    QJsonObject data = jobJson(*job);
    data.insert(QStringLiteral("state"), running ? QStringLiteral("running")
                                                 : QStringLiteral("finished"));
    data.insert(QStringLiteral("ok"), job->ok);
    if (!running)
    {
        data.insert(QStringLiteral("error"),
                    job->error.isEmpty() ? QJsonValue(QJsonValue::Null)
                                         : QJsonValue(job->error));
        data.insert(QStringLiteral("warnings"),
                    QJsonArray::fromStringList(job->warnings));
        const qint64 finished = job->finishedAt > 0 ? job->finishedAt
                                                    : QDateTime::currentMSecsSinceEpoch();
        data.insert(QStringLiteral("elapsedSeconds"),
                    double(finished - job->startedAt) / 1000.0);
    }
    return success(data);
}

} // namespace pvf::mcp2::detail
