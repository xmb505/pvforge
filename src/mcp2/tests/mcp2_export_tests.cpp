// export.video / export.status tests: argument validation (absolute path,
// suffix whitelist, overwrite consent, range, camera) and the shared-pipeline
// check that the export job slot refuses a concurrent export.  Kept in its own
// binary so the historical mcp2 test file stays under its size ratchet.

#include "mcp2/ExportSession.h"
#include "mcp2/ExportTools.h"
#include "mcp2/Internal.h"
#include "mcp2/Service.h"

#include "mcp2_test_fixture.h"

#include "model/Model.h"
#include "store/Store.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QGuiApplication>
#include <QJsonObject>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

#include <stdexcept>
#include <utility>

using namespace pvf;

namespace {

using pvf::mcp2test::errorCode;

QJsonObject dataOf(const QJsonObject& result)
{
    return result.value(QStringLiteral("data")).toObject();
}

QString errorMessage(const QJsonObject& result)
{
    return result.value(QStringLiteral("error"))
        .toObject()
        .value(QStringLiteral("message"))
        .toString();
}

QJsonObject errorDetails(const QJsonObject& result)
{
    return result.value(QStringLiteral("error"))
        .toObject()
        .value(QStringLiteral("details"))
        .toObject();
}

// One travel writer: ffmpeg can encode a text-free vector scene.  Not every
// machine ships an H.264 encoder, so the real-export case skips instead of
// failing when none is available.
bool h264EncoderAvailable()
{
    QProcess process;
    process.start(QStringLiteral("ffmpeg"), {QStringLiteral("-hide_banner"),
                                             QStringLiteral("-encoders")});
    if (!process.waitForStarted(5000) || !process.waitForFinished(15000))
        return false;
    return process.exitStatus() == QProcess::NormalExit
           && process.readAllStandardOutput().contains("libx264");
}

// A real asset directory (asset.json + content) so render2 sees the entity as
// present instead of painting the missing-asset card.  No media file is needed:
// the frame providers are fakes that never touch the bytes.
QString writeTestAsset(const QString& projectRoot, QChar hashFill,
                       AssetType type)
{
    const QString hash(64, hashFill);
    const QString directory = QDir(projectRoot).filePath(
        QStringLiteral("assets/") + hash);
    if (!QDir().mkpath(directory))
        return {};

    QJsonObject metadata;
    metadata.insert(QStringLiteral("hash"), hash);
    metadata.insert(QStringLiteral("type"),
                    type == AssetType::Html ? QStringLiteral("html")
                                            : QStringLiteral("video"));
    metadata.insert(QStringLiteral("name"), QStringLiteral("test-asset"));
    metadata.insert(QStringLiteral("width"), 64);
    metadata.insert(QStringLiteral("height"), 32);

    if (type == AssetType::Html)
    {
        if (!QDir().mkpath(directory + QStringLiteral("/bundle")))
            return QString{};
        metadata.insert(QStringLiteral("entry"), QStringLiteral("index.html"));
        QFile entry(directory + QStringLiteral("/bundle/index.html"));
        if (!entry.open(QIODevice::WriteOnly))
            return QString{};
        entry.write("<html><body></body></html>");
        entry.close();
    }
    else
    {
        QFile content(directory + QStringLiteral("/content.bin"));
        if (!content.open(QIODevice::WriteOnly))
            return QString{};
        content.write("asset-bytes");
        content.close();
    }

    QFile json(directory + QStringLiteral("/asset.json"));
    if (!json.open(QIODevice::WriteOnly))
        return QString{};
    json.write(QJsonDocument(metadata).toJson());
    json.close();
    return hash;
}

// export.video reads process-wide providers/installer and finished callback;
// keep every case from inheriting the one before it.
struct ExportProviderScope
{
    ~ExportProviderScope()
    {
        mcp2::setExportFrameProviderInstaller({});
        mcp2::setExportFinishedCallback({});
        mcp2::resetExportFrameProviders();
    }
};

// Creates a video/HTML asset entity covering frames [0, 9] through the public
// tools, so export.video sees a layer that needs a frame provider.
QString createAssetEntity(pvf::mcp2test::Fixture& fixture, QChar hashFill,
                          AssetType type, const QString& name)
{
    const QString hash = writeTestAsset(fixture.store->root(), hashFill, type);
    if (hash.isEmpty())
        return {};

    const QString typeName = type == AssetType::Html ? QStringLiteral("html")
                                                     : QStringLiteral("video");
    const QJsonObject created = fixture.call(
        QStringLiteral("entity.create"),
        QJsonObject{{QStringLiteral("name"), name},
                    {QStringLiteral("start"), 0},
                    {QStringLiteral("end"), 9},
                    {QStringLiteral("content"),
                     QJsonObject{{QStringLiteral("kind"), QStringLiteral("asset")},
                                 {QStringLiteral("assetHash"), hash},
                                 {QStringLiteral("assetType"), typeName}}}});
    if (!created.value(QStringLiteral("ok")).toBool())
        return {};
    return created.value(QStringLiteral("data"))
        .toObject()
        .value(QStringLiteral("uuid"))
        .toString();
}

QImage redFrame()
{
    QImage image(64, 32, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::red);
    return image;
}

QJsonObject argsFor(const QString& outputPath)
{
    return QJsonObject{{QStringLiteral("outputPath"), outputPath}};
}

struct Fixture : pvf::mcp2test::Fixture
{
    QString cameraUuid;

    // A camera covering [0, 149] plus one vector entity, so the export has
    // something to render without any asset or browser.
    bool setupSimpleScene()
    {
        if (!init())
            return false;
        const QJsonObject camera = call(
            QStringLiteral("entity.create"),
            QJsonObject{{QStringLiteral("name"), QStringLiteral("摄像机")},
                        {QStringLiteral("start"), 0},
                        {QStringLiteral("end"), 149},
                        {QStringLiteral("content"),
                         QJsonObject{{QStringLiteral("kind"),
                                      QStringLiteral("camera")}}}});
        cameraUuid = dataOf(camera).value(QStringLiteral("uuid")).toString();
        if (cameraUuid.isEmpty())
            return false;
        const QJsonObject rect = call(
            QStringLiteral("entity.create"),
            QJsonObject{{QStringLiteral("name"), QStringLiteral("方块")},
                        {QStringLiteral("start"), 0},
                        {QStringLiteral("end"), 149},
                        {QStringLiteral("content"),
                         QJsonObject{{QStringLiteral("kind"),
                                      QStringLiteral("vector")}}}});
        Q_UNUSED(rect);
        // Project canvas stays small so a real export is fast.
        model::ProjectSettings settings = store->project().settings;
        settings.width = 32;
        settings.height = 18;
        settings.fps = 10;
        store->mutableProject().settings = settings;
        QString saveError;
        if (!store->saveProject(&saveError))
            return false;
        service->setViewStateProvider([this] {
            mcp2::ViewState state;
            state.cameraUuid = cameraUuid;
            return state;
        });
        return true;
    }
};

} // namespace

class Mcp2ExportTests : public QObject
{
    Q_OBJECT

private slots:
    void toolsListedAndDocumented();
    void rejectsRelativePath();
    void rejectsDisallowedSuffix();
    void requiresOverwriteForExistingFile();
    void rejectsRangeOutsideCamera();
    void rejectsBadCrfAndFps();
    void statusWithoutJob();
    void statusReportsLastJobAfterSuccess();
    void statusReportsTerminalFailure();
    void exportNotifiesFinishedOnEveryReturn();
    void concurrentExportIsRefusedBeforeInstallingProviders();
    void failedEncodeReleasesExportSlot();
    void successfulExportReleasesInstalledProviders();
    void realExportWritesMp4();
    void realExportUsesInjectedFrameProviders();
    void placeholderFramesAreRefused();
    void editorSnapshotReplacesProject();
};

void Mcp2ExportTests::toolsListedAndDocumented()
{
    Fixture fixture;
    QVERIFY(fixture.init());

    const QJsonArray tools =
        fixture.service->listTools().value(QStringLiteral("tools")).toArray();
    QStringList names;
    QString exportDescription;
    for (const QJsonValue& value : tools)
    {
        const QJsonObject tool = value.toObject();
        names << tool.value(QStringLiteral("name")).toString();
        if (tool.value(QStringLiteral("name")).toString()
            == QLatin1String("export.video"))
        {
            exportDescription =
                tool.value(QStringLiteral("description")).toString();
        }
    }
    QVERIFY(names.contains(QStringLiteral("export.video")));
    QVERIFY(names.contains(QStringLiteral("export.status")));
    QCOMPARE(tools.size(), 50);

    // The description must state the operational limits an agent needs before
    // it tries: absolute path, suffix list, overwrite consent, long runtime.
    for (const QString& needle : {QStringLiteral("绝对路径"),
                                  QStringLiteral(".mp4"),
                                  QStringLiteral(".mov"),
                                  QStringLiteral("overwrite"),
                                  QStringLiteral("15 秒"),
                                  QStringLiteral("export.status")})
    {
        QVERIFY2(exportDescription.contains(needle),
                 qPrintable(exportDescription));
    }

    const QJsonObject guide = fixture.call(
        QStringLiteral("guide.get"),
        QJsonObject{{QStringLiteral("topic"), QStringLiteral("export")}});
    QVERIFY2(guide.value(QStringLiteral("ok")).toBool(),
             qPrintable(errorCode(guide)));
    const QString markdown = dataOf(guide).value(QStringLiteral("markdown")).toString();
    QVERIFY(markdown.contains(QStringLiteral("overwrite")));
    QVERIFY(markdown.contains(QStringLiteral(".mov")));
    QVERIFY(markdown.contains(QStringLiteral("part.mp4")));

    const QJsonObject schema = fixture.call(
        QStringLiteral("schema.get"),
        QJsonObject{{QStringLiteral("topic"), QStringLiteral("export")}});
    QVERIFY(schema.value(QStringLiteral("ok")).toBool());
    QVERIFY(!dataOf(schema).value(QStringLiteral("schema")).toObject().isEmpty());
}

void Mcp2ExportTests::rejectsRelativePath()
{
    Fixture fixture;
    QVERIFY(fixture.setupSimpleScene());

    const QJsonObject result = fixture.call(
        QStringLiteral("export.video"),
        argsFor(QStringLiteral("output/demo.mp4")));
    QCOMPARE(errorCode(result), QStringLiteral("invalid_argument"));
    QVERIFY(errorMessage(result).contains(QStringLiteral("绝对路径")));
}

void Mcp2ExportTests::rejectsDisallowedSuffix()
{
    Fixture fixture;
    QVERIFY(fixture.setupSimpleScene());
    const QString path = fixture.temp.filePath(QStringLiteral("demo.mkv"));

    const QJsonObject result =
        fixture.call(QStringLiteral("export.video"), argsFor(path));
    QCOMPARE(errorCode(result), QStringLiteral("invalid_argument"));
    QVERIFY(errorMessage(result).contains(QStringLiteral(".mp4")));
    QVERIFY(!QFileInfo::exists(path));

    // A missing directory is refused before any encode starts, too.
    const QJsonObject missingDir = fixture.call(
        QStringLiteral("export.video"),
        argsFor(fixture.temp.filePath(QStringLiteral("nope/demo.mp4"))));
    QCOMPARE(errorCode(missingDir), QStringLiteral("invalid_argument"));
}

void Mcp2ExportTests::requiresOverwriteForExistingFile()
{
    Fixture fixture;
    QVERIFY(fixture.setupSimpleScene());
    const QString path = fixture.temp.filePath(QStringLiteral("demo.mp4"));

    QFile existing(path);
    QVERIFY(existing.open(QIODevice::WriteOnly));
    existing.write("keep me");
    existing.close();

    const QJsonObject blocked =
        fixture.call(QStringLiteral("export.video"), argsFor(path));
    QCOMPARE(errorCode(blocked), QStringLiteral("conflict"));
    QCOMPARE(errorDetails(blocked).value(QStringLiteral("reason")).toString(),
             QStringLiteral("output_exists"));
    // Untouched: no encode ran, the placeholder file is unchanged.
    QCOMPARE(QFileInfo(path).size(), qint64(7));
    QVERIFY(!QFileInfo::exists(path + QStringLiteral(".part.mp4")));
}

void Mcp2ExportTests::rejectsRangeOutsideCamera()
{
    Fixture fixture;
    QVERIFY(fixture.setupSimpleScene());

    QJsonObject args = argsFor(fixture.temp.filePath(QStringLiteral("r.mp4")));
    args.insert(QStringLiteral("startFrame"), 0);
    args.insert(QStringLiteral("endFrame"), 500);
    const QJsonObject outside =
        fixture.call(QStringLiteral("export.video"), args);
    QCOMPARE(errorCode(outside), QStringLiteral("invalid_argument"));

    // An end frame before the start frame is empty, not silently swapped.
    QJsonObject empties = argsFor(fixture.temp.filePath(QStringLiteral("e.mp4")));
    empties.insert(QStringLiteral("startFrame"), 10);
    empties.insert(QStringLiteral("endFrame"), 5);
    const QJsonObject empty =
        fixture.call(QStringLiteral("export.video"), empties);
    QCOMPARE(errorCode(empty), QStringLiteral("invalid_argument"));

    // Without a camera in view.state the tool must say so instead of guessing.
    fixture.service->setViewStateProvider([] { return mcp2::ViewState(); });
    const QJsonObject noCamera = fixture.call(
        QStringLiteral("export.video"),
        argsFor(fixture.temp.filePath(QStringLiteral("c.mp4"))));
    QCOMPARE(errorCode(noCamera), QStringLiteral("invalid_argument"));
    QVERIFY(errorMessage(noCamera).contains(QStringLiteral("摄像机")));
}

void Mcp2ExportTests::rejectsBadCrfAndFps()
{
    Fixture fixture;
    QVERIFY(fixture.setupSimpleScene());

    QJsonObject args = argsFor(fixture.temp.filePath(QStringLiteral("q.mp4")));
    args.insert(QStringLiteral("crf"), 99);
    QCOMPARE(errorCode(fixture.call(QStringLiteral("export.video"), args)),
             QStringLiteral("invalid_argument"));

    QJsonObject fps = argsFor(fixture.temp.filePath(QStringLiteral("f.mp4")));
    fps.insert(QStringLiteral("fps"), 0);
    QCOMPARE(errorCode(fixture.call(QStringLiteral("export.video"), fps)),
             QStringLiteral("invalid_argument"));

    QJsonObject size = argsFor(fixture.temp.filePath(QStringLiteral("s.mp4")));
    size.insert(QStringLiteral("width"), 20000);
    QCOMPARE(errorCode(fixture.call(QStringLiteral("export.video"), size)),
             QStringLiteral("invalid_argument"));
}

void Mcp2ExportTests::statusWithoutJob()
{
    Fixture fixture;
    QVERIFY(fixture.init());

    const QJsonObject result =
        fixture.call(QStringLiteral("export.status"), QJsonObject());
    QCOMPARE(errorCode(result), QStringLiteral("not_available"));
    // Status is read-only: it must keep working while writes are locked out.
    fixture.service->setWritesEnabled(false);
    QCOMPARE(errorCode(fixture.call(QStringLiteral("export.status"),
                                    QJsonObject())),
             QStringLiteral("not_available"));
}

void Mcp2ExportTests::statusReportsLastJobAfterSuccess()
{
    if (!h264EncoderAvailable())
        QSKIP("ffmpeg 缺少 libx264，无法执行真实导出用例");

    ExportProviderScope scope;
    int finished = 0;
    mcp2::setExportFinishedCallback([&finished] { ++finished; });

    Fixture fixture;
    QVERIFY(fixture.setupSimpleScene());
    const QString path = fixture.temp.filePath(QStringLiteral("status.mp4"));
    QJsonObject args = argsFor(path);
    args.insert(QStringLiteral("startFrame"), 0);
    args.insert(QStringLiteral("endFrame"), 9);
    const QJsonObject exported =
        fixture.call(QStringLiteral("export.video"), args);
    QVERIFY2(exported.value(QStringLiteral("ok")).toBool(),
             qPrintable(errorCode(exported) + QStringLiteral(": ")
                        + errorMessage(exported)));
    QCOMPARE(finished, 1);

    const QJsonObject status =
        fixture.call(QStringLiteral("export.status"), QJsonObject());
    QVERIFY2(status.value(QStringLiteral("ok")).toBool(),
             qPrintable(errorCode(status)));
    const QJsonObject data = dataOf(status);
    QCOMPARE(data.value(QStringLiteral("state")).toString(),
             QStringLiteral("finished"));
    QVERIFY(data.value(QStringLiteral("ok")).toBool());
    QVERIFY(!data.value(QStringLiteral("jobId")).toString().isEmpty());

    // A stale jobId is rejected rather than silently answered.
    const QJsonObject stale = fixture.call(
        QStringLiteral("export.status"),
        QJsonObject{{QStringLiteral("jobId"), QStringLiteral("export-0")}});
    QCOMPARE(errorCode(stale), QStringLiteral("invalid_argument"));
}

// export.status only reports terminal jobs.  A failed encode must still leave
// one, with state=finished and the encoder error, never a "running" record.
void Mcp2ExportTests::statusReportsTerminalFailure()
{
    Fixture fixture;
    QVERIFY(fixture.setupSimpleScene());
    const QString path = fixture.temp.filePath(QStringLiteral("failed.mp4"));
    QJsonObject args = argsFor(path);
    args.insert(QStringLiteral("startFrame"), 0);
    args.insert(QStringLiteral("endFrame"), 9);
    // The project runs at 10 fps, so 3 fps is not a 1x/2x/4x multiple and
    // export2 rejects the job after it was created without encoding a frame.
    args.insert(QStringLiteral("fps"), 3);
    const QJsonObject failed =
        fixture.call(QStringLiteral("export.video"), args);
    QCOMPARE(errorCode(failed), QStringLiteral("internal_error"));
    QVERIFY(!QFileInfo::exists(path));

    const QJsonObject status =
        fixture.call(QStringLiteral("export.status"), QJsonObject());
    QVERIFY2(status.value(QStringLiteral("ok")).toBool(),
             qPrintable(errorCode(status)));
    const QJsonObject data = dataOf(status);
    QCOMPARE(data.value(QStringLiteral("state")).toString(),
             QStringLiteral("finished"));
    QVERIFY(!data.value(QStringLiteral("ok")).toBool());
    QVERIFY(data.value(QStringLiteral("error")).toString().contains(
        QStringLiteral("帧率")));
    QCOMPARE(data.value(QStringLiteral("framesWritten")).toInt(), 0);
}

// The editor snapshot must not outlive export.video: every return after the
// installer ran (providers missing, encoder failure) fires the finished hook.
void Mcp2ExportTests::exportNotifiesFinishedOnEveryReturn()
{
    ExportProviderScope scope;
    Fixture fixture;
    QVERIFY(fixture.setupSimpleScene());
    QVERIFY(!createAssetEntity(fixture, QLatin1Char('f'), AssetType::Video,
                               QStringLiteral("视频"))
                 .isEmpty());

    int finished = 0;
    mcp2::setExportFrameProviderInstaller(
        [](int, int, QSize) { return false; });
    mcp2::setExportFinishedCallback([&finished] { ++finished; });

    const QJsonObject refused = fixture.call(
        QStringLiteral("export.video"),
        argsFor(fixture.temp.filePath(QStringLiteral("missing.mp4"))));
    QCOMPARE(errorCode(refused), QStringLiteral("not_available"));
    QCOMPARE(finished, 1);

    // A failure inside export2 (invalid fps) returns through the same path;
    // the asset entity sits on [0, 9], so export [10, 19] needs no provider.
    QJsonObject args = argsFor(fixture.temp.filePath(QStringLiteral("bad.mp4")));
    args.insert(QStringLiteral("startFrame"), 10);
    args.insert(QStringLiteral("endFrame"), 19);
    args.insert(QStringLiteral("fps"), 3);
    QCOMPARE(errorCode(fixture.call(QStringLiteral("export.video"), args)),
             QStringLiteral("internal_error"));
    QCOMPARE(finished, 2);
}

// The concurrency slot is claimed before any editor state is installed, so a
// second export.video arriving while the first is encoding (here: re-entered
// from the first export's frame provider) must answer conflict without calling
// the installer, without registering a finish hook, and without letting
// export.status see the running job as a fake terminal one.
void Mcp2ExportTests::concurrentExportIsRefusedBeforeInstallingProviders()
{
    if (!h264EncoderAvailable())
        QSKIP("ffmpeg 缺少 libx264，无法执行真实导出用例");

    ExportProviderScope scope;
    Fixture fixture;
    QVERIFY(fixture.setupSimpleScene());
    QVERIFY(!createAssetEntity(fixture, QLatin1Char('f'), AssetType::Video,
                               QStringLiteral("视频"))
                 .isEmpty());

    const QJsonObject statusBefore =
        fixture.call(QStringLiteral("export.status"), QJsonObject());

    int installerCalls = 0;
    int finished = 0;
    bool nested = false;
    bool installerUntouched = false;
    bool finishUntouched = false;
    bool statusUnchanged = false;
    QJsonObject nestedResult;

    mcp2::setExportFinishedCallback([&finished] { ++finished; });
    mcp2::setExportFrameProviders(
        [&](const Uuid&, double) {
            if (!nested)
            {
                nested = true;
                // A job is running: status must still report the previous
                // terminal one, never a draft with ok=false/error="".
                const QJsonObject statusDuring =
                    fixture.call(QStringLiteral("export.status"), QJsonObject());
                statusUnchanged = statusDuring == statusBefore;

                const int installerBefore = installerCalls;
                nestedResult = fixture.call(
                    QStringLiteral("export.video"),
                    argsFor(fixture.temp.filePath(
                        QStringLiteral("nested.mp4"))));
                installerUntouched = installerCalls == installerBefore;
                // The refused call must not have registered a FinishNotifier:
                // only the outer export releases the editor snapshot.
                finishUntouched = finished == 0;
            }
            return redFrame();
        },
        [](const Uuid&, double) { return redFrame(); });
    mcp2::setExportFrameProviderInstaller(
        [&installerCalls](int, int, QSize) {
            ++installerCalls;
            return true;
        });

    QJsonObject args = argsFor(fixture.temp.filePath(QStringLiteral("outer.mp4")));
    args.insert(QStringLiteral("startFrame"), 0);
    args.insert(QStringLiteral("endFrame"), 9);
    args.insert(QStringLiteral("crf"), 35);
    const QJsonObject outer = fixture.call(QStringLiteral("export.video"), args);
    QVERIFY2(outer.value(QStringLiteral("ok")).toBool(),
             qPrintable(errorCode(outer) + QStringLiteral(": ")
                        + errorMessage(outer)));
    QVERIFY(QFileInfo::exists(
        fixture.temp.filePath(QStringLiteral("outer.mp4"))));

    QCOMPARE(errorCode(nestedResult), QStringLiteral("conflict"));
    QVERIFY(errorMessage(nestedResult).contains(
        QStringLiteral("已有导出任务")));
    QVERIFY2(installerUntouched,
             "并发导出在 installer 之前就应返回 conflict");
    QVERIFY2(finishUntouched,
             "被拒绝的导出不应注册 FinishNotifier");
    QVERIFY2(statusUnchanged,
             "编码期间 export.status 读到了未完成的 job");
    // Only the outer export installed a frame source and fired the hook.
    QCOMPARE(installerCalls, 1);
    QCOMPARE(finished, 1);
    QVERIFY(!QFileInfo::exists(
        fixture.temp.filePath(QStringLiteral("nested.mp4"))));
}

// An exception escaping export2 (Service catches std::exception) must not
// leave the process-wide slot busy forever: the RAII guard releases it while
// the stack unwinds, so the next export runs instead of reporting conflict.
void Mcp2ExportTests::failedEncodeReleasesExportSlot()
{
    if (!h264EncoderAvailable())
        QSKIP("ffmpeg 缺少 libx264，无法执行真实导出用例");

    ExportProviderScope scope;
    Fixture fixture;
    QVERIFY(fixture.setupSimpleScene());
    QVERIFY(!createAssetEntity(fixture, QLatin1Char('e'), AssetType::Video,
                               QStringLiteral("视频"))
                 .isEmpty());

    int finished = 0;
    bool throwArmed = true;
    mcp2::setExportFinishedCallback([&finished] { ++finished; });
    mcp2::setExportFrameProviders(
        [&throwArmed](const Uuid&, double) -> QImage {
            if (throwArmed)
            {
                throwArmed = false;
                throw std::runtime_error("injected provider failure");
            }
            return redFrame();
        },
        [](const Uuid&, double) { return redFrame(); });

    const QJsonObject statusBefore =
        fixture.call(QStringLiteral("export.status"), QJsonObject());
    QJsonObject args =
        argsFor(fixture.temp.filePath(QStringLiteral("throwing.mp4")));
    args.insert(QStringLiteral("startFrame"), 0);
    args.insert(QStringLiteral("endFrame"), 9);
    const QJsonObject failed =
        fixture.call(QStringLiteral("export.video"), args);
    QCOMPARE(errorCode(failed), QStringLiteral("internal_error"));
    QVERIFY(errorMessage(failed).contains(
        QStringLiteral("injected provider failure")));
    // Unwinding still ran the finish hook exactly once.
    QCOMPARE(finished, 1);
    // No job is published for an aborted encode: status still reports the
    // previous terminal record, not a half-written draft.
    const QJsonObject statusAfterFailure =
        fixture.call(QStringLiteral("export.status"), QJsonObject());
    QCOMPARE(statusAfterFailure, statusBefore);

    // The slot must be free again; a conflict here means the exception left
    // busy stuck at true.
    QJsonObject retry =
        argsFor(fixture.temp.filePath(QStringLiteral("retry.mp4")));
    retry.insert(QStringLiteral("startFrame"), 0);
    retry.insert(QStringLiteral("endFrame"), 9);
    const QJsonObject retried =
        fixture.call(QStringLiteral("export.video"), retry);
    QVERIFY2(retried.value(QStringLiteral("ok")).toBool(),
             qPrintable(errorCode(retried) + QStringLiteral(": ")
                        + errorMessage(retried)));
    QCOMPARE(finished, 2);
}

// A successful export must give the editor its snapshot back: the finish hook
// runs on return and no installed provider survives the call.
void Mcp2ExportTests::successfulExportReleasesInstalledProviders()
{
    if (!h264EncoderAvailable())
        QSKIP("ffmpeg 缺少 libx264，无法执行真实导出用例");

    ExportProviderScope scope;
    Fixture fixture;
    QVERIFY(fixture.setupSimpleScene());
    QVERIFY(!createAssetEntity(fixture, QLatin1Char('d'), AssetType::Video,
                               QStringLiteral("视频"))
                 .isEmpty());

    int finished = 0;
    mcp2::setExportFinishedCallback([&finished] { ++finished; });
    model::Project snapshot = fixture.store->project();
    mcp2::setExportFrameProviderInstaller(
        [&snapshot](int, int, QSize) {
            mcp2::setInstalledExport(
                snapshot,
                [](const Uuid&, double) { return redFrame(); },
                [](const Uuid&, double) { return redFrame(); });
            return true;
        });

    QJsonObject args =
        argsFor(fixture.temp.filePath(QStringLiteral("released.mp4")));
    args.insert(QStringLiteral("startFrame"), 0);
    args.insert(QStringLiteral("endFrame"), 9);
    args.insert(QStringLiteral("crf"), 35);
    const QJsonObject exported =
        fixture.call(QStringLiteral("export.video"), args);
    QVERIFY2(exported.value(QStringLiteral("ok")).toBool(),
             qPrintable(errorCode(exported) + QStringLiteral(": ")
                        + errorMessage(exported)));

    // The editor's release hook ran on the ordinary return path...
    QCOMPARE(finished, 1);
    // ...and the installed snapshot is gone, so a later export cannot pick up
    // providers that decode this one's project.
    model::Project leftover;
    render2::FrameProvider videoFrame;
    render2::FrameProvider htmlFrame;
    QVERIFY(!mcp2::takeExportFrameProviders(&leftover, &videoFrame,
                                            &htmlFrame));
}

void Mcp2ExportTests::realExportWritesMp4()
{
    if (!h264EncoderAvailable())
        QSKIP("ffmpeg 缺少 libx264，无法执行真实导出用例");

    Fixture fixture;
    QVERIFY(fixture.setupSimpleScene());
    const QString path = fixture.temp.filePath(QStringLiteral("out.mp4"));
    QJsonObject args = argsFor(path);
    args.insert(QStringLiteral("startFrame"), 0);
    args.insert(QStringLiteral("endFrame"), 19);
    args.insert(QStringLiteral("crf"), 28);

    const QJsonObject result =
        fixture.call(QStringLiteral("export.video"), args);
    QVERIFY2(result.value(QStringLiteral("ok")).toBool(),
             qPrintable(errorCode(result) + QStringLiteral(": ")
                        + errorMessage(result)));
    const QJsonObject data = dataOf(result);
    QCOMPARE(data.value(QStringLiteral("state")).toString(),
             QStringLiteral("done"));
    QCOMPARE(data.value(QStringLiteral("startFrame")).toInt(), 0);
    QCOMPARE(data.value(QStringLiteral("endFrame")).toInt(), 19);
    QVERIFY(QFileInfo::exists(path));
    QVERIFY(!QFileInfo::exists(path + QStringLiteral(".part.mp4")));

    // Exports write outside the project, so no commit is ever created for them.
    QCOMPARE(fixture.store->history(0).size(), fixture.historySize());
}

// The whole point of the provider handshake: an export of real asset entities
// must ask the installed providers once per encoded frame, not fall back to
// render2 placeholder cards.
void Mcp2ExportTests::realExportUsesInjectedFrameProviders()
{
    if (!h264EncoderAvailable())
        QSKIP("ffmpeg 缺少 libx264，无法执行真实导出用例");

    ExportProviderScope scope;
    Fixture fixture;
    QVERIFY(fixture.setupSimpleScene());
    QVERIFY(!createAssetEntity(fixture, QLatin1Char('a'), AssetType::Video,
                               QStringLiteral("视频"))
                 .isEmpty());
    QVERIFY(!createAssetEntity(fixture, QLatin1Char('b'), AssetType::Html,
                               QStringLiteral("HTML"))
                 .isEmpty());

    int videoCalls = 0;
    int htmlCalls = 0;
    int installerCalls = 0;
    QSize installerSize(-1, -1);
    mcp2::setExportFrameProviders(
        [&videoCalls](const Uuid&, double) {
            ++videoCalls;
            return redFrame();
        },
        [&htmlCalls](const Uuid&, double) {
            ++htmlCalls;
            return redFrame();
        });
    mcp2::setExportFrameProviderInstaller(
        [&installerCalls, &installerSize](int, int, QSize outputSize) {
            ++installerCalls;
            installerSize = outputSize;
            return true;
        });

    const QString path = fixture.temp.filePath(QStringLiteral("frames.mp4"));
    QJsonObject args = argsFor(path);
    args.insert(QStringLiteral("startFrame"), 0);
    args.insert(QStringLiteral("endFrame"), 9);
    args.insert(QStringLiteral("crf"), 35);
    const QJsonObject result = fixture.call(QStringLiteral("export.video"), args);
    QVERIFY2(result.value(QStringLiteral("ok")).toBool(),
             qPrintable(errorCode(result) + QStringLiteral(": ")
                        + errorMessage(result)));

    const QJsonObject data = dataOf(result);
    QCOMPARE(data.value(QStringLiteral("framesWritten")).toInt(), 10);
    // The editor was asked for a snapshot covering exactly this request; an
    // unset outputSize is forwarded as "the project canvas".
    QCOMPARE(installerCalls, 1);
    QVERIFY(installerSize.isEmpty());
    // ...and both providers rendered one frame per encoded frame.
    QCOMPARE(videoCalls, 10);
    QCOMPARE(htmlCalls, 10);
    QVERIFY(QFileInfo::exists(path));
}

// Without providers export2 would draw "视频"/"HTML" placeholder cards.  The
// tool refuses instead of handing the agent such a file.
void Mcp2ExportTests::placeholderFramesAreRefused()
{
    ExportProviderScope scope;
    Fixture fixture;
    QVERIFY(fixture.setupSimpleScene());
    QVERIFY(!createAssetEntity(fixture, QLatin1Char('c'), AssetType::Video,
                               QStringLiteral("视频"))
                 .isEmpty());

    const QString path = fixture.temp.filePath(QStringLiteral("placeholder.mp4"));
    QJsonObject args = argsFor(path);
    args.insert(QStringLiteral("startFrame"), 0);
    args.insert(QStringLiteral("endFrame"), 9);
    const QJsonObject result = fixture.call(QStringLiteral("export.video"), args);
    QCOMPARE(errorCode(result), QStringLiteral("not_available"));
    QCOMPARE(errorDetails(result).value(QStringLiteral("reason")).toString(),
             QStringLiteral("export_frame_providers_missing"));
    QVERIFY(!QFileInfo::exists(path));
    QVERIFY(!QFileInfo::exists(path + QStringLiteral(".part.mp4")));
}

// The editor path hands export.video its own project snapshot: the export must
// render that copy, never the transaction's (live) project.
void Mcp2ExportTests::editorSnapshotReplacesProject()
{
    if (!h264EncoderAvailable())
        QSKIP("ffmpeg 缺少 libx264，无法执行真实导出用例");

    ExportProviderScope scope;
    Fixture fixture;
    QVERIFY(fixture.setupSimpleScene());
    QVERIFY(!createAssetEntity(fixture, QLatin1Char('d'), AssetType::Video,
                               QStringLiteral("视频"))
                 .isEmpty());
    const QString htmlUuid = createAssetEntity(
        fixture, QLatin1Char('e'), AssetType::Html, QStringLiteral("HTML"));
    QVERIFY(!htmlUuid.isEmpty());

    // Snapshot without the HTML entity: if the export rendered the store
    // project instead, the HTML provider would still be called once per frame.
    model::Project snapshot = fixture.store->project();
    snapshot.entities.remove(htmlUuid);

    int videoCalls = 0;
    int htmlCalls = 0;
    mcp2::setExportFrameProviderInstaller(
        [&snapshot, &videoCalls, &htmlCalls](int, int, QSize) {
            mcp2::setInstalledExport(
                snapshot,
                [&videoCalls](const Uuid&, double) {
                    ++videoCalls;
                    return redFrame();
                },
                [&htmlCalls](const Uuid&, double) {
                    ++htmlCalls;
                    return redFrame();
                });
            return true;
        });

    const QString path = fixture.temp.filePath(QStringLiteral("snapshot.mp4"));
    QJsonObject args = argsFor(path);
    args.insert(QStringLiteral("startFrame"), 0);
    args.insert(QStringLiteral("endFrame"), 9);
    args.insert(QStringLiteral("crf"), 35);
    const QJsonObject result = fixture.call(QStringLiteral("export.video"), args);
    QVERIFY2(result.value(QStringLiteral("ok")).toBool(),
             qPrintable(errorCode(result) + QStringLiteral(": ")
                        + errorMessage(result)));
    QCOMPARE(videoCalls, 10);
    QCOMPARE(htmlCalls, 0);
}

QTEST_MAIN(Mcp2ExportTests)
#include "mcp2_export_tests.moc"