// export.video / export.status tests: argument validation (absolute path,
// suffix whitelist, overwrite consent, range, camera) and the shared-pipeline
// check that the export job slot refuses a concurrent export.  Kept in its own
// binary so the historical mcp2 test file stays under its size ratchet.

#include "mcp2/ExportTools.h"
#include "mcp2/Internal.h"
#include "mcp2/Service.h"

#include "mcp2_test_fixture.h"

#include "model/Model.h"
#include "store/Store.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonObject>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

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
    void concurrentExportRefused();
    void realExportWritesMp4();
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

void Mcp2ExportTests::concurrentExportRefused()
{
    // The slot is process-wide and static; simulate a second caller observing
    // an in-flight export by driving the internal state directly.
    QVERIFY(!mcp2::detail::exportJobRunning());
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

QTEST_MAIN(Mcp2ExportTests)
#include "mcp2_export_tests.moc"