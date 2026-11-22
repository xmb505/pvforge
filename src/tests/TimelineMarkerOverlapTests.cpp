#include "TestApp.h"
#include "TestRegistry.h"

#include <QMouseEvent>
#include <QTemporaryDir>

namespace pvf::tests {

namespace {

// Two markers a few frames apart paint flags wider than the gap, so their
// rectangles overlap.  A double-click on the right-hand flag must rename the
// right-hand marker (not the left one the array order would hand it to), the
// rename prompt seam being the only dialog involved.
int timelineMarkerOverlapTest(QApplication& app)
{
    Q_UNUSED(app);
    QTemporaryDir temp;
    if (!temp.isValid())
        return 1;
    const QString projectDir =
        QDir(temp.path()).filePath(QStringLiteral("marker-overlap.pvproj"));

    pvf::model::ProjectSettings settings;
    settings.name = QStringLiteral("标记重叠");
    settings.width = 640;
    settings.height = 360;
    settings.fps = 30;

    QString error;
    auto session = pvf::EditorSession::createProject(projectDir, settings, &error);
    if (!session)
    {
        qCritical() << "timeline-marker-overlap-test: create failed" << error;
        return 1;
    }
    auto* document = session->document();
    const auto check = [](bool condition, const QString& message) {
        if (!condition)
            qCritical() << "timeline-marker-overlap-test:" << message;
        return condition;
    };

    pvf::model::Entity entity;
    entity.uuid = pvf::model::newUuid();
    entity.name = QStringLiteral("片段");
    entity.start = 0;
    entity.end = 240;
    entity.content.kind = pvf::ContentKind::Empty;
    session->mutableProject().entities.insert(entity.uuid, entity);
    pvf::model::Marker left;
    left.id = QStringLiteral("left");
    left.frame = 30;
    left.title = QStringLiteral("左标记");
    left.color = QStringLiteral("#ffbe3c");
    pvf::model::Marker right;
    right.id = QStringLiteral("right");
    right.frame = 31;
    right.title = QStringLiteral("右标记");
    right.color = QStringLiteral("#3cbeff");
    session->mutableProject().markers = {left, right};
    if (!document->commitEntities({entity.uuid},
                                  QStringLiteral("marker overlap setup"), &error)
        || !session->commitProject(QStringLiteral("marker overlap setup"),
                                   &error))
    {
        qCritical() << "timeline-marker-overlap-test: setup failed" << error;
        return 1;
    }
    session->flush();

    auto* window = new pvf::MainWindow(session.release());
    window->setAttribute(Qt::WA_DeleteOnClose);
    window->resize(1200, 800);
    window->show();
    QApplication::processEvents();
    QApplication::processEvents();
    auto* live = window->editorSessionForTest();
    auto* timeline = window->findChild<pvf::TimelinePanel*>();
    if (!check(live && timeline, QStringLiteral("window/timeline missing")))
        return 1;
    // Pin the zoom so one frame is a whole pixel and the flags overlap.
    timeline->setPixelsPerFrameForTest(1.0);
    QApplication::processEvents();
    if (!check(timeline->markerCountForTest() == 2,
               QStringLiteral("expected two markers")))
        return 1;
    const QRect leftFlag = timeline->markerRectForTest(0);
    const QRect rightFlag = timeline->markerRectForTest(1);
    if (!check(!leftFlag.isEmpty() && !rightFlag.isEmpty(),
               QStringLiteral("marker flags missing")))
        return 1;
    if (!check(rightFlag.left() > leftFlag.left(),
               QStringLiteral("markers not laid out left to right")))
        return 1;
    if (!check(leftFlag.intersects(rightFlag),
               QStringLiteral("flags did not overlap; scenario not covered")))
        return 1;
    if (!check(timeline->markerAtForTest(rightFlag.center())
                   == QStringLiteral("right"),
               QStringLiteral("point on the right flag resolved to another "
                              "marker")))
        return 1;

    const auto doubleClick = [&](const QPoint& at) {
        auto* event = new QMouseEvent(QEvent::MouseButtonDblClick,
                                      QPointF(at),
                                      QPointF(timeline->mapToGlobal(at)),
                                      Qt::LeftButton, Qt::LeftButton,
                                      Qt::NoModifier);
        QApplication::sendEvent(timeline, event);
        delete event;
        QApplication::processEvents();
    };

    bool prompted = false;
    timeline->setMarkerRenamePromptForTest([&prompted](QString* title) {
        prompted = true;
        *title = QStringLiteral("右侧已改名");
        return true;
    });
    doubleClick(rightFlag.center());
    live->flush();
    if (!check(prompted, QStringLiteral("double-click did not prompt")))
        return 1;
    const auto& markers = live->project().markers;
    if (!check(markers.size() == 2, QStringLiteral("marker count changed")))
        return 1;
    const auto titleOf = [&markers](const QString& id) {
        for (const pvf::model::Marker& marker : markers)
            if (marker.id == id)
                return marker.title;
        return QString();
    };
    if (!check(titleOf(QStringLiteral("right")) == QStringLiteral("右侧已改名"),
               QStringLiteral("right-hand marker was not renamed")))
        return 1;
    if (!check(titleOf(QStringLiteral("left")) == QStringLiteral("左标记"),
               QStringLiteral("left-hand marker was renamed instead")))
        return 1;
    timeline->setMarkerRenamePromptForTest(nullptr);

    window->close();
    QApplication::processEvents();
    qInfo() << "timeline-marker-overlap-test OK: overlapping flags hit the"
               " nearest marker";
    return 0;
}

} // namespace

void registerTimelineMarkerOverlapTests(Registry& registry)
{
    registry.add(QStringLiteral("--timeline-marker-overlap-test"),
                 [](QApplication& app) {
                     return timelineMarkerOverlapTest(app);
                 });
}

} // namespace pvf::tests