#include "mcp2/ExportTools.h"

#include "mcp2/ExportSession.h"

#include "export2/Export.h"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>

#include <algorithm>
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

// export.status only ever reads a finished job: the record is filled under
// jobMutex() and published as currentJob() in one critical section once the
// encode returned, so a draft is never observable and the record is immutable
// afterwards.
struct ExportJobState
{
    QString id;
    QString outputPath;
    qint64 startedAt = 0;
    qint64 finishedAt = 0;
    bool ok = false;
    int framesWritten = 0;
    int totalFrames = 0;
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

// Process-wide "one export at a time" flag, guarded by jobMutex().  It is kept
// separate from currentJob() on purpose: the slot must be claimed before the
// editor's frame source is installed, while the job record stays invisible to
// export.status until it is terminal.
bool& exportBusy()
{
    static bool busy = false;
    return busy;
}

// Owns the export slot for one call and always gives it back, including when
// export2 throws through this frame (Service catches std::exception).  Without
// it a single failed encode would leave the slot busy forever and every later
// export.video would answer "conflict".
struct ExportSlotGuard
{
    bool held = false;
    // This call's record, kept private until publishFinishedJob() swaps it in
    // as currentJob().  Every field write below happens while jobMutex() is
    // held, so no thread can observe a non-trivial Qt field mid-update.
    std::shared_ptr<ExportJobState> job;

    ExportSlotGuard() = default;
    ExportSlotGuard(const ExportSlotGuard&) = delete;
    ExportSlotGuard& operator=(const ExportSlotGuard&) = delete;

    ~ExportSlotGuard()
    {
        if (!held)
            return;
        std::lock_guard<std::mutex> lock(jobMutex());
        exportBusy() = false;
    }
};

// True when this call now owns the slot; on success the guard also holds a
// fresh, still-unpublished job record built in the same critical section.
bool claimExportSlot(ExportSlotGuard* guard, const QString& outputPath)
{
    std::lock_guard<std::mutex> lock(jobMutex());
    if (exportBusy())
        return false;
    exportBusy() = true;
    guard->held = true;
    guard->job = std::make_shared<ExportJobState>();
    guard->job->id = QStringLiteral("export-")
                     + QString::number(QDateTime::currentMSecsSinceEpoch());
    guard->job->outputPath = outputPath;
    guard->job->startedAt = QDateTime::currentMSecsSinceEpoch();
    return true;
}

// Publishes the terminal record: every field (including the non-trivial Qt
// strings) is written while jobMutex() is held, and currentJob() is replaced
// in the same critical section.  export.status therefore sees either the
// previous finished job or this complete one, never a half-written draft.
void publishFinishedJob(const std::shared_ptr<ExportJobState>& job,
                        const export2::Result& encoded)
{
    std::lock_guard<std::mutex> lock(jobMutex());
    job->finishedAt = QDateTime::currentMSecsSinceEpoch();
    job->ok = encoded.ok;
    job->framesWritten = encoded.framesWritten;
    job->totalFrames = encoded.framesWritten;
    job->error = encoded.error;
    job->warnings = encoded.warnings;
    currentJob() = job;
}

} // namespace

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
    QJsonObject data{
        {QStringLiteral("jobId"), job.id},
        {QStringLiteral("state"), QStringLiteral("finished")},
        {QStringLiteral("outputPath"), job.outputPath},
        {QStringLiteral("ok"), job.ok},
        {QStringLiteral("framesWritten"), job.framesWritten},
        {QStringLiteral("totalFrames"), job.totalFrames},
        {QStringLiteral("warnings"),
         QJsonArray::fromStringList(job.warnings)},
    };
    if (!job.ok)
        data.insert(QStringLiteral("error"), job.error);
    const qint64 finished = job.finishedAt > 0 ? job.finishedAt
                                               : QDateTime::currentMSecsSinceEpoch();
    data.insert(QStringLiteral("elapsedSeconds"),
                double(finished - job.startedAt) / 1000.0);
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

    // One encode per process, decided before anything is installed: a second
    // call that reached the installer first would overwrite the frame source
    // the running export is still decoding from (and its finish hook would
    // clear it on the way out) only to return conflict afterwards.
    ExportSlotGuard slot;
    if (!claimExportSlot(&slot, outputPath))
        return failure(QStringLiteral("conflict"),
                       QStringLiteral("已有导出任务在进行中，先等它结束"));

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

    // The editor's snapshot (decoders + final-only Chrome) must not outlive
    // this call, and mcp2 cannot reach EditorSession: every return after the
    // installer ran releases it through the callback the editor registered.
    struct FinishNotifier
    {
        ~FinishNotifier() { notifyExportFinished(); }
    } finishNotifier;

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

    QElapsedTimer timer;
    timer.start();
    const export2::Result encoded =
        export2::exportVideo(exportProject, tx.store->assets(), options);
    // Terminal fields (and the current-job pointer) are written in one locked
    // section; the record is read-only from here on.
    publishFinishedJob(slot.job, encoded);

    if (!encoded.ok)
    {
        // export2 removes its <path>.part.mp4 on every failure, so nothing is
        // left behind even when the encode dies mid-way.
        QJsonObject details;
        details.insert(QStringLiteral("outputPath"), outputPath);
        details.insert(QStringLiteral("encoderError"), encoded.error);
        if (!encoded.warnings.isEmpty())
            details.insert(QStringLiteral("warnings"),
                           QJsonArray::fromStringList(encoded.warnings));
        return failure(QStringLiteral("internal_error"),
                       QStringLiteral("导出失败：%1").arg(encoded.error),
                       details);
    }

    QJsonObject data = jobJson(*slot.job);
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
    return success(data);
}

Result exportStatus(Tx& tx, const QJsonObject& args)
{
    Q_UNUSED(tx);
    Result error;
    QString jobId;
    if (!readString(args, "jobId", &jobId, &error))
        return error;

    // Read the record under the same mutex that publishes it: no field is
    // touched after publication, and status never sees a draft.
    QJsonObject data;
    {
        std::lock_guard<std::mutex> lock(jobMutex());
        const std::shared_ptr<ExportJobState>& job = currentJob();
        if (!job)
            return failure(QStringLiteral("not_available"),
                           QStringLiteral("还没有已完成的导出任务"));
        if (!jobId.isEmpty() && jobId != job->id)
        {
            return failure(QStringLiteral("invalid_argument"),
                           QStringLiteral("jobId 与最近一次导出任务不符"),
                           QJsonObject{{QStringLiteral("jobId"), job->id}});
        }
        data = jobJson(*job);
    }
    return success(data);
}

} // namespace pvf::mcp2::detail
