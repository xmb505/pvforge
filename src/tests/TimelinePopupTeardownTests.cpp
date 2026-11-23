// Timeline popup teardown tests.
//
// Regression guard for the ClipPopup use-after-free.  A popup is parented to
// the top-level window, so Qt's deleteChildren() destroys it *after*
// ~TimelinePanel() has already dropped m_popups.  The broken implementation
// called removePopup() from ~ClipPopup(), which wrote into that dead member map
// (removePopup -> ~ClipPopup -> deleteChildren -> ~MainWindow).  The panel now
// detaches every popup from its destructor body, while the member is alive.
//
// Two checks pin that ordering down: destroying the whole window with a live
// popup must not crash, and destroying only the source panel must leave the
// popup alive with its back-pointer already cleared (a deterministic
// assertion, not just "did not crash").

#include "TestApp.h"
#include "TestRegistry.h"

#include <QPointer>
#include <QTemporaryDir>

namespace pvf::tests {
namespace {

bool check(bool condition, const QString& message)
{
    if (!condition)
        qCritical() << "timeline-popup-teardown-test:" << message;
    return condition;
}

struct Shell
{
    MainWindow* window = nullptr;
    TimelinePanel* timeline = nullptr;
    Uuid clip;
};

// Opens a MainWindow on a fresh project that holds one 10..130 text clip; the
// caller owns `shell->window`.
bool buildShell(const QString& projectDir, Shell* shell)
{
    pvf::model::ProjectSettings settings;
    settings.name = QStringLiteral("弹窗析构");
    settings.width = 640;
    settings.height = 360;
    settings.fps = 24;

    QString error;
    auto session = pvf::EditorSession::createProject(projectDir, settings,
                                                     &error);
    if (!session)
    {
        qCritical() << "timeline-popup-teardown-test: create failed" << error;
        return false;
    }
    auto* window = new pvf::MainWindow(session.release());
    window->setAttribute(Qt::WA_DeleteOnClose);
    window->resize(1400, 900);
    window->show();
    QApplication::processEvents();
    QApplication::processEvents();

    auto* live = window->editorSessionForTest();
    auto* document = live ? live->document() : nullptr;
    auto* timeline = window->timelineForTest();
    if (!live || !document || !timeline)
    {
        qCritical() << "timeline-popup-teardown-test: window/timeline missing";
        delete window;
        return false;
    }

    pvf::model::Entity clip;
    clip.uuid = pvf::model::newUuid();
    clip.name = QStringLiteral("弹窗片段");
    clip.start = 10;
    clip.end = 130;
    clip.row = 0;
    clip.content.kind = pvf::ContentKind::Text;
    live->mutableProject().entities.insert(clip.uuid, clip);
    if (!document->commitEntity(clip.uuid,
                                QStringLiteral("popup teardown setup"), &error))
    {
        qCritical() << "timeline-popup-teardown-test: setup failed" << error;
        delete window;
        return false;
    }
    live->flush();
    QApplication::processEvents();

    shell->window = window;
    shell->timeline = timeline;
    shell->clip = clip.uuid;
    return true;
}

// Opens the private timeline for `clip` and returns its panel; the popup widget
// itself is the panel's parent widget.
TimelinePanel* openPopup(Shell& shell)
{
    TimelinePanel* popup =
        shell.timeline->openPopup(shell.timeline->entityIdForUuid(shell.clip));
    QApplication::processEvents();
    return popup;
}

// The reported crash: closing the window tears the client area down while the
// popup still exists, so its destructor used to reach into the freed m_popups.
int popupDiesWithWindow()
{
    QTemporaryDir temp;
    if (!check(temp.isValid(), QStringLiteral("temporary dir is invalid")))
        return 1;
    Shell shell;
    if (!buildShell(QDir(temp.path()).filePath(QStringLiteral("teardown.pvproj")),
                    &shell))
        return 1;

    TimelinePanel* popup = openPopup(shell);
    if (!check(popup != nullptr, QStringLiteral("popup did not open")))
    {
        delete shell.window;
        return 1;
    }
    QWidget* popupWidget = popup->parentWidget();
    if (!check(popupWidget
                   && popupWidget->objectName()
                          == QStringLiteral("clipPopup"),
               QStringLiteral("popup is not the clip popup widget")))
    {
        delete shell.window;
        return 1;
    }

    // Track the popup's own destruction: the crash only exists if the window
    // teardown really deletes the popup after the panel's member map is gone.
    bool popupDestroyed = false;
    QObject::connect(popupWidget, &QObject::destroyed,
                     [&popupDestroyed] { popupDestroyed = true; });

    QPointer<MainWindow> guard(shell.window);
    shell.window->close();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QApplication::processEvents();
    // Surviving the teardown above is the regression assertion; the two guards
    // prove the window and the popup really were destroyed.
    if (!check(guard.isNull(),
               QStringLiteral("closing the window did not destroy it")))
        return 1;
    return check(popupDestroyed,
                 QStringLiteral("window teardown did not destroy the popup"))
               ? 0
               : 1;
}

// Same ordering as the client-area teardown, but spelled out so the popup's
// back-pointer can be inspected: the source panel dies first, the popup (child
// of the top-level window) outlives it.
int popupSurvivesSourcePanel()
{
    QTemporaryDir temp;
    if (!check(temp.isValid(), QStringLiteral("temporary dir is invalid")))
        return 1;
    Shell shell;
    if (!buildShell(QDir(temp.path()).filePath(QStringLiteral("detach.pvproj")),
                    &shell))
        return 1;

    TimelinePanel* popup = openPopup(shell);
    if (!check(popup != nullptr, QStringLiteral("popup did not open")))
    {
        delete shell.window;
        return 1;
    }
    QWidget* popupWidget = popup->parentWidget();
    QPointer<QWidget> popupGuard(popupWidget);
    // Keep the orphaned popup off the paint path: its inner panel borrows the
    // source panel's adapter, which dies with the source panel.
    if (popupWidget)
        popupWidget->hide();

    delete shell.timeline;
    if (!check(!popupGuard.isNull(),
               QStringLiteral("popup was destroyed with its source panel")))
    {
        delete shell.window;
        return 1;
    }
    if (!check(popup->sourcePanelForTest() == nullptr,
               QStringLiteral("popup still points at the destroyed source "
                              "panel")))
    {
        // The popup would reach into the freed panel on destruction; do not
        // touch the window here, let the non-zero exit report the failure.
        return 1;
    }

    // Now the deferred half of the teardown: destroying the window deletes the
    // popup, which must not call back into the panel it was detached from.
    QPointer<MainWindow> guard(shell.window);
    delete shell.window;
    QApplication::processEvents();
    return check(guard.isNull(),
                 QStringLiteral("window was not destroyed after the panel"))
               ? 0
               : 1;
}

} // namespace

void registerTimelinePopupTeardownTests(Registry& registry)
{
    registry.add(QStringLiteral("--timeline-popup-teardown-test"),
                 [](QApplication& app) {
                     Q_UNUSED(app);
                     if (popupDiesWithWindow() != 0)
                         return 1;
                     if (popupSurvivesSourcePanel() != 0)
                         return 1;
                     qInfo() << "timeline-popup-teardown-test OK: window "
                                "close and panel teardown";
                     return 0;
                 });
}

} // namespace pvf::tests
