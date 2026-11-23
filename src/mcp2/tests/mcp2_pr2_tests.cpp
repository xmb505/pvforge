// PR2 contract tests: tool self-description (animation parameter matrix,
// error-code catalogue, pitfalls guide) and the removal of the dead
// project.update `confirm` argument.  Kept in its own binary so the historical
// mcp2 test file stays under its size ratchet.
#include "mcp2/Service.h"

#include "mcp2_test_fixture.h"

#include "store/Store.h"

#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>
#include <QtTest>

using namespace pvf;

using pvf::mcp2test::errorCode;
using Fixture = pvf::mcp2test::Fixture;

namespace {

QString errorMessage(const QJsonObject& result)
{
    return result.value(QStringLiteral("error"))
        .toObject()
        .value(QStringLiteral("message"))
        .toString();
}

QJsonObject findTool(const QJsonObject& tools, const QString& name)
{
    const QJsonArray array = tools.value(QStringLiteral("tools")).toArray();
    for (const QJsonValue& value : array)
    {
        const QJsonObject tool = value.toObject();
        if (tool.value(QStringLiteral("name")).toString() == name)
            return tool;
    }
    return QJsonObject();
}

QJsonObject schemaOf(Fixture& fixture, const QString& topic)
{
    const QJsonObject result = fixture.call(
        QStringLiteral("schema.get"),
        QJsonObject{{QStringLiteral("topic"), topic}});
    if (!result.value(QStringLiteral("ok")).toBool())
        return QJsonObject();
    return result.value(QStringLiteral("data"))
        .toObject()
        .value(QStringLiteral("schema"))
        .toObject();
}

// Every animation parameter name that must appear in the keyframes.*
// descriptions.  strokeWidth is shared by text and vector but only needs to be
// present once in the prose; the list stays unique so a missing field anywhere
// still fails.
const QStringList& animationFieldNames()
{
    static const QStringList names = {
        QStringLiteral("pixelSize"),    QStringLiteral("lineHeight"),
        QStringLiteral("letterSpacing"), QStringLiteral("padding"),
        QStringLiteral("boxWidth"),     QStringLiteral("boxHeight"),
        QStringLiteral("strokeWidth"),  QStringLiteral("width"),
        QStringLiteral("height"),       QStringLiteral("cornerRadius"),
        QStringLiteral("volume"),
    };
    return names;
}

} // namespace

class Mcp2Pr2Tests : public QObject
{
    Q_OBJECT

private slots:
    void toolsListDocumentsKeyframeAnimationParams();
    void errorsSchemaListsAllCodes();
    void guidePitfallsTopicAvailable();
    void projectUpdateRejectsDeadConfirm();
    void entityUpdatePatchSchemaListsAllowedKeys();
    void trimAndMarkersSchemasDocumentDefaults();
    void assetDeleteReportsUsedByEntities();
    void guidesPointAtExportTools();
};

void Mcp2Pr2Tests::toolsListDocumentsKeyframeAnimationParams()
{
    Fixture fixture;
    QVERIFY(fixture.init());

    const QJsonObject tools = fixture.service->listTools();
    const QStringList setters = {QStringLiteral("keyframes.set"),
                                 QStringLiteral("keyframes.setMany")};
    for (const QString& name : setters)
    {
        const QJsonObject tool = findTool(tools, name);
        QVERIFY2(!tool.isEmpty(), qPrintable(QStringLiteral("缺少工具 %1").arg(name)));
        const QString description =
            tool.value(QStringLiteral("description")).toString();
        for (const QString& field : animationFieldNames())
        {
            QVERIFY2(description.contains(field),
                     qPrintable(QStringLiteral("%1 描述缺少动画参数 %2：%3")
                                    .arg(name, field, description)));
        }
        QVERIFY2(description.contains(QStringLiteral("text")),
                 qPrintable(description));
        QVERIFY2(description.contains(QStringLiteral("vector")),
                 qPrintable(description));
        QVERIFY2(description.contains(QStringLiteral("audio")),
                 qPrintable(description));
        QVERIFY2(description.contains(QStringLiteral("image/video/html/camera/empty")),
                 qPrintable(description));
        QVERIFY2(description.contains(QStringLiteral("htmlVars")),
                 qPrintable(description));
    }

    // schema.get must carry the same matrix: both the keyframes topic and the
    // entity schema's embedded keyframes array.
    const QJsonObject keyframesSchema = schemaOf(fixture, QStringLiteral("keyframes"));
    QVERIFY(!keyframesSchema.isEmpty());
    const QString contentDescription =
        keyframesSchema.value(QStringLiteral("properties")).toObject()
            .value(QStringLiteral("content")).toObject()
            .value(QStringLiteral("description")).toString();
    for (const QString& field : animationFieldNames())
        QVERIFY2(contentDescription.contains(field), qPrintable(contentDescription));

    const QJsonObject entitySchema = schemaOf(fixture, QStringLiteral("entity"));
    QVERIFY(!entitySchema.isEmpty());
    const QString entityKeyframesDescription =
        entitySchema.value(QStringLiteral("properties")).toObject()
            .value(QStringLiteral("keyframes")).toObject()
            .value(QStringLiteral("description")).toString();
    for (const QString& field : animationFieldNames())
    {
        QVERIFY2(entityKeyframesDescription.contains(field),
                 qPrintable(entityKeyframesDescription));
    }
}

void Mcp2Pr2Tests::errorsSchemaListsAllCodes()
{
    Fixture fixture;
    QVERIFY(fixture.init());

    const QJsonObject schema = schemaOf(fixture, QStringLiteral("errors"));
    QVERIFY(!schema.isEmpty());
    const QJsonArray codeArray = schema.value(QStringLiteral("codes")).toArray();
    QStringList actual;
    for (const QJsonValue& value : codeArray)
        actual << value.toString();
    QCOMPARE(actual.size(), 9);

    const QStringList expected = {
        QStringLiteral("invalid_argument"),   QStringLiteral("conflict"),
        QStringLiteral("internal_error"),     QStringLiteral("limit_exceeded"),
        QStringLiteral("confirm_required"),   QStringLiteral("not_available"),
        QStringLiteral("permission_denied"),  QStringLiteral("stopped_by_human"),
        QStringLiteral("request_timeout"),
    };
    QStringList sortedActual = actual;
    QStringList sortedExpected = expected;
    sortedActual.sort();
    sortedExpected.sort();
    QCOMPARE(sortedActual, sortedExpected);
    QVERIFY2(actual.contains(QStringLiteral("request_timeout")),
             qPrintable(actual.join(QStringLiteral(", "))));

    // schema.get topic=all must embed the same complete list.
    const QJsonObject all = schemaOf(fixture, QStringLiteral("all"));
    QVERIFY(!all.isEmpty());
    QCOMPARE(all.value(QStringLiteral("errors")).toObject()
                 .value(QStringLiteral("codes")).toArray().size(),
             9);
}

void Mcp2Pr2Tests::guidePitfallsTopicAvailable()
{
    Fixture fixture;
    QVERIFY(fixture.init());

    // The topic is advertised by tools/list so an agent can discover it.
    const QJsonObject guideTool =
        findTool(fixture.service->listTools(), QStringLiteral("guide.get"));
    QVERIFY(!guideTool.isEmpty());
    const QString topicDescription =
        guideTool.value(QStringLiteral("inputSchema")).toObject()
            .value(QStringLiteral("properties")).toObject()
            .value(QStringLiteral("topic")).toObject()
            .value(QStringLiteral("description")).toString();
    QVERIFY2(topicDescription.contains(QStringLiteral("pitfalls")),
             qPrintable(topicDescription));

    const QJsonObject result = fixture.call(
        QStringLiteral("guide.get"),
        QJsonObject{{QStringLiteral("topic"), QStringLiteral("pitfalls")}});
    QVERIFY2(result.value(QStringLiteral("ok")).toBool(),
             qPrintable(errorCode(result)));
    const QString markdown = result.value(QStringLiteral("data")).toObject()
                                 .value(QStringLiteral("markdown")).toString();
    QVERIFY(!markdown.trimmed().isEmpty());
    QVERIFY(markdown.size() > 200);

    // Each documented pitfall must actually be covered; these keywords match
    // the post-PR1 behaviour the guide promises.
    for (const QString& keyword :
         {QStringLiteral("entity.update"), QStringLiteral("assetType"),
          QStringLiteral("audioAsset"), QStringLiteral("fadeIn"),
          QStringLiteral("fadeOut"), QStringLiteral("project.update"),
          QStringLiteral("keyframes.setMany"), QStringLiteral("asset.assign"),
          QStringLiteral("not_available"), QStringLiteral("request_timeout")})
    {
        QVERIFY2(markdown.contains(keyword),
                 qPrintable(QStringLiteral("pitfalls 缺少 %1").arg(keyword)));
    }
    QVERIFY2(markdown.contains(QStringLiteral("row")), qPrintable(markdown));

    // Unknown topics still fail cleanly.
    const QJsonObject unknown = fixture.call(
        QStringLiteral("guide.get"),
        QJsonObject{{QStringLiteral("topic"), QStringLiteral("no-such-topic")}});
    QCOMPARE(errorCode(unknown), QStringLiteral("invalid_argument"));
}

void Mcp2Pr2Tests::projectUpdateRejectsDeadConfirm()
{
    Fixture fixture;
    QVERIFY(fixture.init());

    // The dead argument is gone from both the tool schema and the data schema.
    const QJsonObject tool =
        findTool(fixture.service->listTools(), QStringLiteral("project.update"));
    QVERIFY(!tool.isEmpty());
    const QJsonObject toolProperties =
        tool.value(QStringLiteral("inputSchema")).toObject()
            .value(QStringLiteral("properties")).toObject();
    QVERIFY(!toolProperties.contains(QStringLiteral("confirm")));

    const QJsonObject projectSchema = schemaOf(fixture, QStringLiteral("project"));
    QVERIFY(!projectSchema.value(QStringLiteral("properties")).toObject()
                 .contains(QStringLiteral("confirm")));

    // Passing it is an argument error, even alongside an otherwise valid field.
    for (const QJsonObject& args :
         {QJsonObject{{QStringLiteral("confirm"), true}},
          QJsonObject{{QStringLiteral("name"), QStringLiteral("改名")},
                      {QStringLiteral("confirm"), true}}})
    {
        const QJsonObject result =
            fixture.call(QStringLiteral("project.update"), args);
        QVERIFY(!result.value(QStringLiteral("ok")).toBool());
        QCOMPARE(errorCode(result), QStringLiteral("invalid_argument"));
        QVERIFY2(errorMessage(result).contains(QStringLiteral("confirm")),
                 qPrintable(errorMessage(result)));
    }
    // Rejected calls must not have changed the project name.
    QCOMPARE(fixture.store->project().settings.name,
             model::ProjectSettings().name);

    // The whitelist still accepts the supported fields.
    const QJsonObject renamed = fixture.call(
        QStringLiteral("project.update"),
        QJsonObject{{QStringLiteral("name"), QStringLiteral("新名字")}});
    QVERIFY2(renamed.value(QStringLiteral("ok")).toBool(),
             qPrintable(errorCode(renamed)));
    QCOMPARE(fixture.store->project().settings.name, QStringLiteral("新名字"));
}

// The patch object is closed in the schema, so the text must name every key
// applyEntityPatch() accepts and nothing it rejects (start/end/parentUuid).
void Mcp2Pr2Tests::entityUpdatePatchSchemaListsAllowedKeys()
{
    Fixture fixture;
    QVERIFY(fixture.init());

    const QJsonObject tool =
        findTool(fixture.service->listTools(), QStringLiteral("entity.update"));
    QVERIFY(!tool.isEmpty());
    const QJsonObject patchProperties =
        tool.value(QStringLiteral("inputSchema")).toObject()
            .value(QStringLiteral("properties")).toObject()
            .value(QStringLiteral("patch")).toObject()
            .value(QStringLiteral("properties")).toObject();

    const QStringList allowed = {
        QStringLiteral("name"),         QStringLiteral("row"),
        QStringLiteral("hidden"),       QStringLiteral("locked"),
        QStringLiteral("inheritVisibility"), QStringLiteral("visible"),
        QStringLiteral("physicsInteract"),   QStringLiteral("space"),
        QStringLiteral("followParentRange"), QStringLiteral("transform"),
        QStringLiteral("content"),
    };
    QCOMPARE(patchProperties.size(), allowed.size());
    for (const QString& key : allowed)
    {
        QVERIFY2(patchProperties.contains(key),
                 qPrintable(QStringLiteral("patch schema 缺少 %1").arg(key)));
    }
    // Type changes and destructive defaults carry prose; plain booleans may not.
    for (const QString& key :
         {QStringLiteral("name"), QStringLiteral("row"), QStringLiteral("hidden"),
          QStringLiteral("locked"), QStringLiteral("space"),
          QStringLiteral("followParentRange"), QStringLiteral("transform"),
          QStringLiteral("content")})
    {
        QVERIFY2(patchProperties.value(key).toObject().contains(
                     QStringLiteral("description")),
                 qPrintable(QStringLiteral("patch.%1 没有说明").arg(key)));
    }
    for (const QString& key : {QStringLiteral("start"), QStringLiteral("end"),
                               QStringLiteral("parentUuid"),
                               QStringLiteral("keyframes")})
    {
        QVERIFY2(!patchProperties.contains(key),
                 qPrintable(QStringLiteral("patch schema 不该声明 %1").arg(key)));
    }

    // The rejection itself stays a refusal, but now hands back the whitelist.
    const QString uuid =
        fixture.call(QStringLiteral("entity.create"),
                     QJsonObject{{QStringLiteral("name"), QStringLiteral("补丁")},
                                 {QStringLiteral("start"), 0},
                                 {QStringLiteral("end"), 30}})
            .value(QStringLiteral("data")).toObject()
            .value(QStringLiteral("uuid")).toString();
    QVERIFY(!uuid.isEmpty());
    const QJsonObject result = fixture.call(
        QStringLiteral("entity.update"),
        QJsonObject{{QStringLiteral("uuid"), uuid},
                    {QStringLiteral("patch"),
                     QJsonObject{{QStringLiteral("start"), 5}}}});
    QVERIFY(!result.value(QStringLiteral("ok")).toBool());
    QCOMPARE(errorCode(result), QStringLiteral("invalid_argument"));
    const QJsonObject details =
        result.value(QStringLiteral("error")).toObject()
            .value(QStringLiteral("details")).toObject();
    const QJsonArray allowedFields =
        details.value(QStringLiteral("allowedFields")).toArray();
    QCOMPARE(allowedFields.size(), allowed.size());
    for (const QString& key : allowed)
        QVERIFY2(allowedFields.contains(QJsonValue(key)), qPrintable(key));
    QVERIFY2(errorMessage(result).contains(QStringLiteral("允许")),
             qPrintable(errorMessage(result)));
}

void Mcp2Pr2Tests::trimAndMarkersSchemasDocumentDefaults()
{
    Fixture fixture;
    QVERIFY(fixture.init());

    const QJsonObject tools = fixture.service->listTools();
    const QJsonObject trimProperties =
        findTool(tools, QStringLiteral("entity.trim"))
            .value(QStringLiteral("inputSchema")).toObject()
            .value(QStringLiteral("properties")).toObject();
    for (const QString& key :
         {QStringLiteral("start"), QStringLiteral("end"),
          QStringLiteral("confirm")})
    {
        QVERIFY2(trimProperties.value(key).toObject()
                     .value(QStringLiteral("description")).toString().size() > 4,
                 qPrintable(QStringLiteral("entity.trim.%1 没有说明").arg(key)));
    }
    const QString trimConfirm =
        trimProperties.value(QStringLiteral("confirm")).toObject()
            .value(QStringLiteral("description")).toString();
    QVERIFY2(trimConfirm.contains(QStringLiteral("删")), qPrintable(trimConfirm));

    // Both the tool schema and the data schema must say that omitting color/tags
// resets them; the implementation always assigns the whole marker.
    const QJsonObject markerShape = schemaOf(fixture, QStringLiteral("markers"));
    QVERIFY(!markerShape.isEmpty());
    const std::initializer_list<QJsonObject> markerPropertiesSets = {
        findTool(tools, QStringLiteral("markers.set"))
            .value(QStringLiteral("inputSchema")).toObject()
            .value(QStringLiteral("properties")).toObject(),
        markerShape.value(QStringLiteral("properties")).toObject(),
    };
    for (const QJsonObject& markerProperties : markerPropertiesSets)
    {
        const QString colorDoc = markerProperties.value(QStringLiteral("color"))
                                     .toObject()
                                     .value(QStringLiteral("description")).toString();
        QVERIFY2(colorDoc.contains(QStringLiteral("#ffbe3c")), qPrintable(colorDoc));
        const QString tagsDoc = markerProperties.value(QStringLiteral("tags"))
                                    .toObject()
                                    .value(QStringLiteral("description")).toString();
        QVERIFY2(tagsDoc.contains(QStringLiteral("清空")), qPrintable(tagsDoc));
    }

    // Behaviour proof for the documented default reset: an update that omits
    // color/tags drops the previous values instead of keeping them.
    const QJsonObject created = fixture.call(
        QStringLiteral("markers.set"),
        QJsonObject{{QStringLiteral("frame"), 12},
                    {QStringLiteral("title"), QStringLiteral("A")},
                    {QStringLiteral("tags"),
                     QJsonArray{QStringLiteral("music")}}});
    QVERIFY2(created.value(QStringLiteral("ok")).toBool(),
             qPrintable(errorCode(created)));
    const QJsonObject firstMarker = created.value(QStringLiteral("data")).toObject()
                                        .value(QStringLiteral("marker")).toObject();
    const QString id = firstMarker.value(QStringLiteral("id")).toString();
    QVERIFY(!id.isEmpty() || firstMarker.contains(QStringLiteral("id")));
    const QJsonObject updated = fixture.call(
        QStringLiteral("markers.set"),
        QJsonObject{{QStringLiteral("id"), id},
                    {QStringLiteral("frame"), 13},
                    {QStringLiteral("title"), QStringLiteral("B")}});
    QVERIFY2(updated.value(QStringLiteral("ok")).toBool(),
             qPrintable(errorCode(updated)));
    const QJsonObject marker = updated.value(QStringLiteral("data")).toObject()
                                   .value(QStringLiteral("marker")).toObject();
    QCOMPARE(marker.value(QStringLiteral("color")).toString(),
             QStringLiteral("#ffbe3c"));
    QVERIFY(marker.value(QStringLiteral("tags")).toArray().isEmpty());
}

void Mcp2Pr2Tests::assetDeleteReportsUsedByEntities()
{
    Fixture fixture;
    QVERIFY(fixture.init());
    fixture.service->setExternalImportConfirmer([](const QString&) { return true; });

    const QString imagePath = fixture.temp.filePath(QStringLiteral("pic.png"));
    QImage image(8, 8, QImage::Format_ARGB32);
    image.fill(Qt::red);
    QVERIFY(image.save(imagePath));

    const QJsonObject imported = fixture.call(
        QStringLiteral("asset.import"),
        QJsonObject{{QStringLiteral("path"), imagePath},
                    {QStringLiteral("name"), QStringLiteral("红图")}});
    QVERIFY2(imported.value(QStringLiteral("ok")).toBool(),
             qPrintable(errorCode(imported)));
    const QString hash = imported.value(QStringLiteral("data")).toObject()
                             .value(QStringLiteral("asset")).toObject()
                             .value(QStringLiteral("hash")).toString();
    QVERIFY(!hash.isEmpty());

    const QJsonObject entity = fixture.call(
        QStringLiteral("entity.create"),
        QJsonObject{{QStringLiteral("name"), QStringLiteral("引用者")},
                    {QStringLiteral("start"), 0},
                    {QStringLiteral("end"), 30},
                    {QStringLiteral("content"),
                     QJsonObject{{QStringLiteral("kind"), QStringLiteral("asset")},
                                 {QStringLiteral("assetHash"), hash}}}});
    QVERIFY2(entity.value(QStringLiteral("ok")).toBool(),
             qPrintable(errorCode(entity)));
    const QString uuid = entity.value(QStringLiteral("data")).toObject()
                             .value(QStringLiteral("uuid")).toString();
    QVERIFY(!uuid.isEmpty());

    // Refusing without confirm reports the referencing entity under the new
    // name: these entities are kept, they only lose their asset.
    const QJsonObject refused = fixture.call(
        QStringLiteral("asset.delete"), QJsonObject{{QStringLiteral("hash"), hash}});
    QCOMPARE(errorCode(refused), QStringLiteral("confirm_required"));
    const QJsonArray affected = refused.value(QStringLiteral("error")).toObject()
                                    .value(QStringLiteral("details")).toObject()
                                    .value(QStringLiteral("affected")).toObject()
                                    .value(QStringLiteral("usedByEntities")).toArray();
    QCOMPARE(affected.size(), 1);
    QCOMPARE(affected.at(0).toString(), uuid);

    const QJsonObject deleted = fixture.call(
        QStringLiteral("asset.delete"),
        QJsonObject{{QStringLiteral("hash"), hash}, {QStringLiteral("confirm"), true}});
    QVERIFY2(deleted.value(QStringLiteral("ok")).toBool(), qPrintable(errorCode(deleted)));
    const QJsonObject data = deleted.value(QStringLiteral("data")).toObject();
    QCOMPARE(data.value(QStringLiteral("usedByEntities")).toArray().size(), 1);
    // The legacy alias keeps the same value for existing callers.
    QCOMPARE(data.value(QStringLiteral("missingEntities")).toArray(),
             data.value(QStringLiteral("usedByEntities")).toArray());
    // Deleting the asset never deletes the entity that referenced it.
    QVERIFY(fixture.store->project().entities.contains(uuid));

    const QString description =
        findTool(fixture.service->listTools(), QStringLiteral("asset.delete"))
            .value(QStringLiteral("description")).toString();
    QVERIFY2(description.contains(QStringLiteral("usedByEntities")),
             qPrintable(description));
}

void Mcp2Pr2Tests::guidesPointAtExportTools()
{
    Fixture fixture;
    QVERIFY(fixture.init());

    // tools/list really has the export tools, so the guide may name them.
    const QJsonArray tools = fixture.service->listTools()
                                 .value(QStringLiteral("tools")).toArray();
    QCOMPARE(tools.size(), 50);

    // The guide must point at the real export tool instead of the removed
    // "there is no export tool" wording, and must say the frames are real.
    QStringList toolNames;
    for (const QJsonValue& value : tools)
        toolNames << value.toObject().value(QStringLiteral("name")).toString();
    QVERIFY(toolNames.contains(QStringLiteral("export.video")));
    QVERIFY(toolNames.contains(QStringLiteral("export.status")));

    for (const QString& topic :
         {QStringLiteral("authoring"), QStringLiteral("pitfalls")})
    {
        const QJsonObject result = fixture.call(
            QStringLiteral("guide.get"), QJsonObject{{QStringLiteral("topic"), topic}});
        QVERIFY2(result.value(QStringLiteral("ok")).toBool(), qPrintable(errorCode(result)));
        const QString markdown = result.value(QStringLiteral("data")).toObject()
                                     .value(QStringLiteral("markdown")).toString();
        QVERIFY2(markdown.contains(QStringLiteral("export.video")),
                 qPrintable(markdown));
        QVERIFY2(!markdown.contains(QStringLiteral("没有视频导出工具")),
                 qPrintable(markdown));
    }
}

int main(int argc, char** argv)
{
    if (!qEnvironmentVariableIsSet("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
    QGuiApplication application(argc, argv);
    Mcp2Pr2Tests tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "mcp2_pr2_tests.moc"
