#include "MainWindow.h"

#include "EditorSession.h"
#include "SettingsDialog.h"
#include "TestMode.h"
#include "core/Lang.h"
#include "core/Settings.h"
#include "next/app/PlaybackController.h"
#include "next/app/ProjectDocument.h"
#include "next/core/Document.h"
#include "next/history/HistoryPanel.h"
#include "next/settings/SettingsStore.h"
#include "mcp2/HttpServer.h"
#include "model/Project.h"
#include "ui/AssetLibraryPanel.h"
#include "ui/CameraMonitor.h"
#include "ui/CollapsibleSection.h"
#include "ui/EnvironmentPanel.h"
#include "ui/McpLogPanel.h"
#include "ui/ProjectPropertiesPanel.h"
#include "ui/PropertiesPanel.h"
#include "ui/TimelinePanel.h"
#include "ui/Viewport.h"
#include "ui/WorkbenchPanel.h"
#include "ui/panels/PanelGeometry.h"

#include <QAction>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QCloseEvent>
#include <QComboBox>
#include <QDockWidget>
#include <QFrame>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenuBar>
#include <QMessageBox>
#include <QPalette>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSet>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStatusBar>
#include <QTextEdit>
#include <QTimer>

#include <cmath>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>

namespace pvf {

MainWindow::MainWindow(EditorSession* session, QWidget* parent)
    : QMainWindow(parent)
    , m_session(session)
    , m_sessionOwner(session)
{
    buildSessionShell();
    // A repository PVForge did not create (or one carrying hooks/filters) is
    // ignored instead of executed; say so instead of silently losing the undo
    // history the user expects.
    if (m_session && m_session->document())
    {
        const QString warning = m_session->document()->store()->gitWarning();
        if (!warning.isEmpty())
        {
            statusBar()->showMessage(
                QStringLiteral("Git 已禁用：%1").arg(warning), 15000);
        }
    }
}

void MainWindow::buildSessionShell()
{
    resize(1440, 900);
    setMinimumSize(1000, 620);
    setDockNestingEnabled(true);
    setDockOptions(QMainWindow::AllowNestedDocks | QMainWindow::AllowTabbedDocks
                   | QMainWindow::AnimatedDocks);

    // OBS-style dockable Stage (视口窗口), Properties, and Timeline+Assets.
    m_viewport = new Viewport(m_session, this);
    m_viewport->setObjectName(QStringLiteral("viewport"));
    m_viewport->setMinimumSize(320, 200);
    m_viewport->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    // P4b: the legacy workbench button keeps its place; session mode only
    // exposes the workbench page through the new model.
    if (m_session)
    {
        m_workbench = new WorkbenchPanel(m_session, m_viewport);
        m_workbench->setIgnoreMouseWidget(m_viewport->workbenchButton());
        m_workbench->hide();
        connect(m_viewport, &Viewport::workbenchRequested, this,
                &MainWindow::toggleWorkbench);
        connect(m_workbench, &WorkbenchPanel::sessionCreated, this,
                [this](const Uuid& uuid) {
                    if (m_session && m_session->document())
                        m_session->document()->setSelection(uuid);
                    if (m_library)
                        m_library->enqueueMissingVideoExtractions();
                });
    }

    // P3b: the legacy floating monitor, rendering through render2 and the
    // per-project media services.  It starts docked in the viewport corner.
    if (m_session)
    {
        m_hadCamera = sessionHasCamera();
        m_monitor = new CameraMonitor(m_session, m_viewport, m_viewport);
        m_monitor->setFrame(m_session->playhead());
        m_monitor->setVisible(m_hadCamera && Settings::monitorVisible());
    }

    // P6: the old floating MCP log keeps its place beside the camera monitor.
    // It is a child of the viewport (drag/detach like the monitor), never a
    // dock, so the legacy arrangeMcpLog() geometry still applies.
    if (m_session)
    {
        m_mcpLog = new McpLogPanel(m_viewport);
        m_mcpLog->setLoggingEnabled(Settings::mcpLogVisible());
        m_mcpLog->setServerState(false, 0);
        m_mcpLog->hide();
        connect(m_mcpLog, &McpLogPanel::visibilityChanged, this,
                [this](bool visible) {
                    if (m_mcpLogAction)
                    {
                        const QSignalBlocker blocker(m_mcpLogAction);
                        m_mcpLogAction->setChecked(visible);
                    }
                    if (visible)
                        arrangeMcpLog();
                });
        connect(m_mcpLog, &McpLogPanel::entityUuidActivated, this,
                [this](const QString& uuid) {
                    if (m_session && m_session->document())
                        m_session->document()->setSelection(uuid);
                });
        connect(m_mcpLog, &McpLogPanel::frameRequested, this,
                [this](int frame) { sessionGoToFrame(frame); });
        connect(m_mcpLog, &McpLogPanel::stopAiRequested, this, [this] {
            if (m_session && m_session->mcpServer())
                m_session->mcpServer()->stopAi();
        });
        connect(m_mcpLog, &McpLogPanel::resumeAiRequested, this, [this] {
            if (m_session && m_session->mcpServer())
                m_session->mcpServer()->resumeAi();
        });
    }

    m_sessionProps = new ProjectPropertiesPanel(m_session, this);
    m_sessionEnvironment = new EnvironmentPanel(m_session, this);
    m_library = new AssetLibraryPanel(m_session, this);

    // P4a: the legacy entity properties panel comes back next to the project
    // tab. It shows a placeholder until an entity is selected.
    m_props = new PropertiesPanel(m_session, this);
    m_objectTab = new QScrollArea(this);
    m_objectTab->setObjectName(QStringLiteral("objectTab"));
    m_objectTab->setWidgetResizable(true);
    m_objectTab->setFrameShape(QFrame::NoFrame);
    m_objectTab->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_objectTab->setWidget(m_props);

    auto* projectTab = new QWidget(this);
    auto* projectScroll = new QScrollArea(projectTab);
    projectScroll->setObjectName(QStringLiteral("projectScroll"));
    projectScroll->setWidgetResizable(true);
    projectScroll->setFrameShape(QFrame::NoFrame);
    projectScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* projectContent = new QWidget(projectScroll);
    auto* projectLayout = new QVBoxLayout(projectContent);
    projectLayout->setContentsMargins(0, 0, 0, 0);
    projectLayout->setSpacing(0);

    auto* settingsSection = new CollapsibleSection(
        Lang::t(QStringLiteral("section.projectSettings"), QStringLiteral("项目设置")),
        m_sessionProps, projectContent);
    auto* environmentSection = new CollapsibleSection(
        Lang::t(QStringLiteral("section.environment"), QStringLiteral("环境设置")),
        m_sessionEnvironment, projectContent);
    settingsSection->setExpanded(true);
    environmentSection->setExpanded(false);
    projectLayout->addWidget(settingsSection);
    projectLayout->addWidget(environmentSection);
    projectLayout->addStretch(1);
    projectScroll->setWidget(projectContent);

    auto* projectTabLayout = new QVBoxLayout(projectTab);
    projectTabLayout->setContentsMargins(0, 0, 0, 0);
    projectTabLayout->addWidget(projectScroll);

    m_objectTab->hide();

    m_rightTabs = new QTabWidget(this);
    m_rightTabs->setObjectName(QStringLiteral("rightTabs"));
    m_rightTabs->setDocumentMode(true);
    m_rightTabs->setMinimumWidth(280);
    m_rightTabs->addTab(projectTab,
                        Lang::t(QStringLiteral("panel.projectTab"),
                                QStringLiteral("项目属性")));

    m_timeline = new TimelinePanel(
        static_cast<EditorSession*>(m_session), this);
    m_timeline->setObjectName(QStringLiteral("timelinePanel"));
    // The OBS-style dock lets the timeline be dragged down to a compact height
    // (the dock title bar plus one clips row stay usable); the legacy 220 px
    // floor is what used to stop the resize handle.
    m_timeline->setMinimumHeight(110);

    auto* timelineAssets = new QSplitter(Qt::Horizontal, this);
    timelineAssets->setObjectName(QStringLiteral("timelineAssetSplit"));
    timelineAssets->setChildrenCollapsible(false);
    m_library->setObjectName(QStringLiteral("timelineAssetPanel"));
    m_library->setCompactMode(true);
    m_library->setMinimumWidth(0);
    timelineAssets->addWidget(m_library);
    timelineAssets->addWidget(m_timeline);
    timelineAssets->setStretchFactor(0, 0);
    timelineAssets->setStretchFactor(1, 1);
    timelineAssets->setSizes({180, 1000});

    const auto dockFeatures = QDockWidget::DockWidgetClosable
                              | QDockWidget::DockWidgetMovable
                              | QDockWidget::DockWidgetFloatable;

    m_stageDock = new QDockWidget(QStringLiteral("舞台"), this);
    m_stageDock->setObjectName(QStringLiteral("stageDock"));
    m_stageDock->setFeatures(dockFeatures);
    m_stageDock->setAllowedAreas(Qt::AllDockWidgetAreas);
    m_stageDock->setWidget(m_viewport);

    m_propsDock = new QDockWidget(QStringLiteral("属性"), this);
    m_propsDock->setObjectName(QStringLiteral("propsDock"));
    m_propsDock->setFeatures(dockFeatures);
    m_propsDock->setAllowedAreas(Qt::AllDockWidgetAreas);
    m_propsDock->setWidget(m_rightTabs);

    m_timelineDock = new QDockWidget(QStringLiteral("时间轴与素材箱"), this);
    m_timelineDock->setObjectName(QStringLiteral("timelineDock"));
    m_timelineDock->setFeatures(dockFeatures);
    m_timelineDock->setAllowedAreas(Qt::AllDockWidgetAreas);
    m_timelineDock->setWidget(timelineAssets);

    addDockWidget(Qt::LeftDockWidgetArea, m_stageDock);
    addDockWidget(Qt::RightDockWidgetArea, m_propsDock);
    addDockWidget(Qt::BottomDockWidgetArea, m_timelineDock);
    resizeDocks({m_stageDock, m_propsDock}, {1100, 320}, Qt::Horizontal);
    resizeDocks({m_stageDock, m_timelineDock}, {640, 240}, Qt::Vertical);

    m_status = new QLabel(this);
    m_status->setObjectName(QStringLiteral("statusInfo"));
    statusBar()->addPermanentWidget(m_status);

    // P6: Git history dock.  The panel is the existing next/history widget,
    // styled with the old dark palette and hidden until View -> Git 历史.
    if (m_session)
    {
        m_sessionHistory = new next::HistoryPanel(this);
        m_sessionHistory->setObjectName(QStringLiteral("sessionHistoryPanel"));

        m_sessionHistoryDock = new QDockWidget(QStringLiteral("Git 历史"), this);
        m_sessionHistoryDock->setObjectName(QStringLiteral("sessionHistoryDock"));
        m_sessionHistoryDock->setAllowedAreas(Qt::AllDockWidgetAreas);
        m_sessionHistoryDock->setFeatures(QDockWidget::DockWidgetClosable
                                          | QDockWidget::DockWidgetMovable
                                          | QDockWidget::DockWidgetFloatable);
        m_sessionHistoryDock->setWidget(m_sessionHistory);
        addDockWidget(Qt::RightDockWidgetArea, m_sessionHistoryDock);
        m_sessionHistoryDock->hide();
        connect(m_sessionHistory, &next::HistoryPanel::refreshRequested, this,
                &MainWindow::refreshSessionHistory);
        connect(m_sessionHistory, &next::HistoryPanel::restoreRequested, this,
                [this](const QString& hash, const QString&) {
                    restoreSessionCommit(hash);
                });
        connect(m_sessionHistoryDock, &QDockWidget::visibilityChanged, this,
                [this](bool visible) {
                    if (m_historyAction)
                    {
                        const QSignalBlocker blocker(m_historyAction);
                        m_historyAction->setChecked(visible);
                    }
                    if (visible)
                        refreshSessionHistory();
                });
    }

    m_mcpStatusButton = new QToolButton(this);
    m_mcpStatusButton->setObjectName(QStringLiteral("mcpStatusButton"));
    m_mcpStatusButton->setAutoRaise(true);
    m_mcpStatusButton->setToolButtonStyle(Qt::ToolButtonTextOnly);
    m_mcpStatusButton->setFocusPolicy(Qt::NoFocus);
    connect(m_mcpStatusButton, &QToolButton::clicked, this,
            &MainWindow::showSessionMcpLog);
    if (m_session)
        statusBar()->addPermanentWidget(m_mcpStatusButton);

    m_autosaveTimer = new QTimer(this);
    connect(m_autosaveTimer, &QTimer::timeout, this, &MainWindow::sessionAutoSave);
    updateAutosaveTimer();

    // Scrub blips are coalesced: at most one mix/start per interval, so a
    // held arrow key or a fast drag cannot rebuild a slice every mouse event.
    m_scrubTimer = new QTimer(this);
    m_scrubTimer->setSingleShot(true);
    connect(m_scrubTimer, &QTimer::timeout, this, [this] {
        if (!m_session || m_pendingScrubFrame < 0)
            return;
        auto* playback = m_session->playback();
        const int toFrame = m_pendingScrubFrame;
        m_pendingScrubFrame = -1;
        const bool audible =
            playback && !playback->isPlaying()
            && m_session->appSettings().audioScrub;
        if (!audible || m_lastScrubFrame < 0
            || m_lastScrubFrame == toFrame)
        {
            m_lastScrubFrame = toFrame;
            return;
        }
        playback->scrub(m_lastScrubFrame, toFrame);
        m_lastScrubFrame = toFrame;
        m_scrubClock.restart();
    });

    connect(m_sessionProps, &ProjectPropertiesPanel::settingsChanged, this,
            [this] {
                updateWindowTitle();
                if (m_viewport)
                    m_viewport->refreshSession();
                if (m_monitor)
                    m_monitor->setProjectChanged();
                updateSessionStatus();
            });
    connect(m_sessionEnvironment, &EnvironmentPanel::changed, this,
            [this] {
                if (m_viewport)
                    m_viewport->refreshSession();
                if (m_monitor)
                    m_monitor->setProjectChanged();
                updateSessionStatus();
            });
    if (m_props)
    {
        connect(m_props, &PropertiesPanel::sessionEditFailed, this,
                [this](const QString& message) {
                    statusBar()->showMessage(
                        QStringLiteral("编辑失败：%1").arg(message), 5000);
                });
        connect(m_props, &PropertiesPanel::sessionStatusMessage, this,
                [this](const QString& message) {
                    statusBar()->showMessage(message, 5000);
                });
        connect(m_props, &PropertiesPanel::sessionReplaceSourceRequested, this,
                &MainWindow::replaceSessionAssetFromDialog);
        if (m_viewport)
            connect(m_props, &PropertiesPanel::scaleLinkChanged, m_viewport,
                    &Viewport::setScaleLinkEnabled);
    }
    if (m_library)
    {
        connect(m_library, &AssetLibraryPanel::statusMessage, this,
                [this](const QString& message) {
                    statusBar()->showMessage(message, 5000);
                });
        connect(m_library, &AssetLibraryPanel::assetsChanged, this, [this] {
            if (m_viewport)
                m_viewport->refreshSession();
            if (m_monitor)
                m_monitor->setProjectChanged();
        });
    }

    if (m_session && m_session->document())
    {
        auto* document = m_session->document();
        connect(document, &next::Document::changed, this, [this] {
            if (m_monitor)
                m_monitor->setProjectChanged();
            refreshSession();
        });
        connect(document, &next::Document::pendingCommitChanged, this,
                [this](bool) {
                    updateWindowTitle();
                    refreshSession();
                });
        connect(document, &next::Document::commitFailed, this,
                [this](const QString& message) {
                    statusBar()->showMessage(
                        QStringLiteral("提交失败：%1").arg(message), 5000);
                });
        connect(document, &next::Document::playheadChanged, this, [this] {
            if (!m_session)
                return;
            m_frame = m_session->playhead();
            if (m_timeline)
                m_timeline->setCurrentFrame(m_frame);
            if (m_viewport)
                m_viewport->setCurrentFrame(m_frame);
            if (m_monitor)
                m_monitor->setFrame(m_frame);
            updateSessionStatus();
        });
        connect(document, &next::Document::selectionChanged, this, [this] {
            if (!m_session)
                return;
            m_selected = m_timeline
                             ? m_timeline->entityIdForUuid(
                                   m_session->document()->selection())
                             : kInvalidEntity;
            if (m_timeline)
                m_timeline->setSelectedEntity(m_selected);
            if (m_props)
            {
                m_props->setSelectedUuid(m_session->document()->selection());
                if (m_rightTabs && m_objectTab)
                {
                    const int index = m_rightTabs->indexOf(m_objectTab);
                    const Uuid selectedUuid = m_session->document()->selection();
                    if (selectedUuid.isEmpty())
                    {
                        if (index >= 0)
                            m_rightTabs->removeTab(index);
                        m_objectTab->hide();
                        m_rightTabs->setCurrentIndex(0);
                    }
                    else
                    {
                        const auto it =
                            m_session->project().entities.constFind(selectedUuid);
                        const QString tabTitle =
                            it == m_session->project().entities.constEnd()
                                ? QStringLiteral("实体属性")
                                : it.value().name;
                        if (index < 0)
                        {
                            m_rightTabs->addTab(m_objectTab, tabTitle);
                            m_objectTab->show();
                        }
                        else
                        {
                            m_rightTabs->setTabText(index, tabTitle);
                        }
                        m_rightTabs->setCurrentWidget(m_objectTab);
                    }
                }
            }
            // Selecting a camera makes it the framing camera and asks the
            // monitor to show it, matching the legacy interaction.
            const Uuid selected = m_session->document()->selection();
            m_session->syncSelectionCamera(selected);
            if (m_monitor)
                m_monitor->syncCameraView();
            // The canvas workbench cache does not depend on the selected
            // camera, but the monitor and viewfinder do; repaint both.
            if (m_viewport)
                m_viewport->refreshSession();
            updateSessionStatus();
        });

        if (m_viewport)
        {
            connect(m_viewport, &Viewport::uuidSelected, this,
                    [this](const Uuid& uuid) {
                        if (m_session && m_session->document())
                            m_session->document()->setSelection(uuid);
                    });
            connect(m_viewport, &Viewport::sessionEditFailed, this,
                    [this](const QString& message) {
                        statusBar()->showMessage(
                            QStringLiteral("编辑失败：%1").arg(message), 5000);
                    });
            if (auto* playback = m_session->playback())
            {
                connect(m_viewport, &Viewport::framePresented, playback,
                        [playback](int) { playback->noteFramePresented(); });
                connect(playback, &next::PlaybackController::playbackStateChanged,
                        this, [this](bool) {
                            updateSessionPlaybackUi();
                            // Never audition across a playback run or a pause:
                            // the next step starts from the frame on screen.
                            resetScrubAudio(m_session ? m_session->playhead()
                                                      : 0);
                        });
                connect(playback, &next::PlaybackController::stalled, this,
                        [this](const QString& message) {
                            statusBar()->showMessage(message, 5000);
                        });
            }
        }

        if (m_monitor)
        {
            connect(m_viewport, &Viewport::viewChanged, m_monitor,
                    &CameraMonitor::updateFromViewport);
            connect(m_monitor, &CameraMonitor::cameraUuidActivated, this,
                    [this](const Uuid& uuid) {
                        if (!m_session)
                            return;
                        m_session->setMonitorCameraUuid(uuid);
                        if (m_viewport)
                            m_viewport->refreshSession();
                        updateSessionStatus();
                    });
            connect(m_monitor, &CameraMonitor::visibilityChanged, this,
                    [this](bool visible) {
                        if (auto* action = findChild<QAction*>(
                                QStringLiteral("monitorAction")))
                        {
                            QSignalBlocker blocker(action);
                            action->setChecked(visible);
                        }
                    });
            if (auto* playback = m_session->playback())
                connect(playback, &next::PlaybackController::playbackStateChanged,
                        m_monitor, [this](bool playing) {
                            if (m_monitor)
                                m_monitor->setPlaying(playing);
                        });
        }

        if (m_timeline)
        {
            connect(m_timeline, &TimelinePanel::frameRequested, this,
                    [this](int frame) { sessionGoToFrame(frame); });
            connect(m_timeline, &TimelinePanel::scrubFrameRequested, this,
                    [this](int frame) { sessionGoToFrame(frame, true); });
            connect(m_timeline, &TimelinePanel::entitySelected, this,
                    [this](EntityId id) {
                        if (!m_session || !m_timeline)
                            return;
                        m_selected = id;
                        m_session->document()->setSelection(
                            m_timeline->uuidForEntityId(id));
                        updateSessionStatus();
                    });
            connect(m_timeline, &TimelinePanel::scrubStarted, this, [this] {
                if (m_session && m_session->playback()
                    && m_session->playback()->isPlaying())
                    m_session->playback()->pause();
            });
            connect(m_timeline, &TimelinePanel::keyframeSelectionChanged, this,
                    [this](const QVector<KeyframeSelection>& selection) {
                        if (!m_props || !m_session || !m_timeline)
                            return;
                        QVector<KeyRef> refs;
                        const model::Project& project = m_session->project();
                        for (const KeyframeSelection& item : selection)
                        {
                            const Uuid uuid = m_timeline->uuidForEntityId(
                                item.entity);
                            const auto it = project.entities.constFind(uuid);
                            if (it == project.entities.constEnd())
                                continue;
                            refs.append(KeyRef{
                                uuid,
                                int(std::lround(item.frame)) - it->start});
                        }
                        m_props->setSelectedKeyframes(refs);
                        if (m_viewport)
                            m_viewport->setSelectedKeyframes(refs);
                    });
            connect(m_timeline, &TimelinePanel::editCommitted, this,
                    [this](const QString& text) {
                        statusBar()->showMessage(text, 2000);
                    });
            connect(m_timeline, &TimelinePanel::editFailed, this,
                    [this](const QString& message) {
                        statusBar()->showMessage(
                            QStringLiteral("编辑失败：%1").arg(message), 5000);
                    });
        }

        // Opening a project always starts the viewport at frame 0, even when
        // the project carries a persisted playhead.
        m_session->setPlayhead(0);
        m_frame = m_session->playhead();
        // Opening a project positions the playhead without an audible blip.
        resetScrubAudio(m_frame);
        m_selected = m_timeline
                         ? m_timeline->entityIdForUuid(document->selection())
                         : kInvalidEntity;
        if (m_props)
            m_props->setSelectedUuid(document->selection());
    }

    // P6: MCP endpoint, AI lock and history wiring.  The server itself was
    // started by EditorSession when the project opened; this connects its
    // signals to the legacy panels.
    if (m_session)
    {
        if (m_timeline)
        {
            m_session->setViewStateExtras([this](mcp2::ViewState& state) {
                if (m_timeline)
                    state.viewScale = m_timeline->pixelsPerFrame();
            });
        }
        // export.video must not open a second decoder set / Chrome instance
        // while the GUI export of this same project is still encoding.
        m_session->setExportFramesBusy([this] { return m_exportRunning; });
        wireSessionMcpServer();
        updateSessionMcpStatus();
        refreshSessionHistory();
    }

    createSessionMenus();
    createSessionToolBar();
    refreshSession();
    updateSessionPlaybackUi();
    updateWindowTitle();
    showSessionOnboardingIfNeeded();
}

bool MainWindow::sessionHasCamera() const
{
    if (!m_session)
        return false;
    const auto& entities = m_session->project().entities;
    for (auto it = entities.constBegin(); it != entities.constEnd(); ++it)
    {
        if (it.value().content.kind == ContentKind::Camera)
            return true;
    }
    return false;
}

void MainWindow::refreshSession()
{
    if (!m_session)
        return;

    const bool hasCamera = sessionHasCamera();
    if (m_monitor)
    {
        if (!m_hadCamera && hasCamera)
            m_monitor->setVisibleFromMenu(true);
        else if (m_hadCamera && !hasCamera && m_monitor->isVisible())
            m_monitor->setVisibleFromMenu(false);
    }
    m_hadCamera = hasCamera;

    if (m_sessionProps)
        m_sessionProps->refresh();
    if (m_sessionEnvironment)
        m_sessionEnvironment->refresh();
    if (m_props)
        m_props->refresh();
    if (m_viewport)
        m_viewport->refreshSession();

    updateSessionStatus();
    updateWindowTitle();

    if (auto* document = m_session->document())
    {
        if (m_undoAction)
            m_undoAction->setEnabled(document->store()->undoDepth() > 0);
        if (m_redoAction)
            m_redoAction->setEnabled(document->store()->redoDepth() > 0);
    }
    updateSessionActionStates();
}

void MainWindow::sessionGoToFrame(int frame, bool audible)
{
    if (!m_session)
        return;
    const int previous = m_session->playhead();
    const int clamped = std::max(0, frame);
    m_session->setPlayhead(clamped);
    m_frame = clamped;
    if (m_timeline)
        m_timeline->setCurrentFrame(clamped);
    if (m_viewport)
        m_viewport->setCurrentFrame(clamped);
    if (m_monitor)
        m_monitor->setFrame(clamped);
    updateSessionStatus();

    if (audible)
        requestScrubAudio(previous, clamped);
    else if (clamped != previous)
        resetScrubAudio(clamped);
}

void MainWindow::resetScrubAudio(int frame)
{
    if (m_scrubTimer)
        m_scrubTimer->stop();
    m_pendingScrubFrame = -1;
    m_lastScrubFrame = std::max(0, frame);
}

void MainWindow::requestScrubAudio(int fromFrame, int toFrame)
{
    if (!m_session || !m_scrubTimer)
        return;
    // A pointer that moved inside the same frame must not cancel a blip that
    // is still inside the throttle window.
    if (toFrame == fromFrame)
        return;

    auto* playback = m_session->playback();
    const bool audible = playback && !playback->isPlaying()
                         && m_session->appSettings().audioScrub;
    if (!audible)
    {
        resetScrubAudio(toFrame);
        return;
    }

    if (m_lastScrubFrame < 0)
        m_lastScrubFrame = fromFrame;
    m_pendingScrubFrame = toFrame;

    constexpr int kScrubIntervalMs = 30;
    const qint64 elapsed =
        m_scrubClock.isValid() ? m_scrubClock.elapsed() : kScrubIntervalMs;
    if (elapsed >= kScrubIntervalMs)
    {
        if (m_lastScrubFrame != toFrame)
            playback->scrub(m_lastScrubFrame, toFrame);
        m_lastScrubFrame = toFrame;
        m_pendingScrubFrame = -1;
        m_scrubClock.restart();
        return;
    }
    m_scrubTimer->start(int(kScrubIntervalMs - elapsed));
}

void MainWindow::updateSessionPlaybackUi()
{
    const bool playing = m_session && m_session->playback()
                         && m_session->playback()->isPlaying();
    if (m_playAction)
        m_playAction->setText(
            playing ? Lang::t(QStringLiteral("action.pause"), QStringLiteral("暂停"))
                    : Lang::t(QStringLiteral("action.play"), QStringLiteral("播放")));
    updateSessionStatus();
}

void MainWindow::updateSessionStatus()
{
    if (!m_status)
        return;

    if (!m_session)
    {
        m_status->setText(QStringLiteral("没有打开的工程"));
        return;
    }

    const model::ProjectSettings& settings = m_session->settings();
    const model::Project& project = m_session->project();
    int totalEnd = 0;
    for (auto it = project.entities.constBegin(); it != project.entities.constEnd();
         ++it)
    {
        if (it->parentUuid.isEmpty())
            totalEnd = std::max(totalEnd, it->end);
    }

    QString selection = QStringLiteral("无");
    if (auto* document = m_session->document())
    {
        const auto found = project.entities.constFind(document->selection());
        if (found != project.entities.constEnd())
            selection = found->name.isEmpty() ? found->uuid : found->name;
    }

    const bool playing = m_session->playback() && m_session->playback()->isPlaying();
    QString aiState;
    if (m_sessionAiStopped)
        aiState = QStringLiteral(" · AI 已急停");
    else if (m_sessionAiBusyWrites > 0)
        aiState = QStringLiteral(" · AI 修改中");
    m_status->setText(
        QStringLiteral("%1 × %2 @ %3 fps · 帧 %4 / 总长 %5 · %6 · 选中 %7%8")
            .arg(settings.width)
            .arg(settings.height)
            .arg(settings.fps)
            .arg(m_session->playhead())
            .arg(totalEnd)
            .arg(playing ? QStringLiteral("播放中") : QStringLiteral("暂停"))
            .arg(selection)
            .arg(aiState));
}

void MainWindow::setHumanEditingEnabled(bool enabled)
{
    if (m_session)
        m_session->setHumanEditingEnabled(enabled);

    // Playback, view navigation, the camera monitor and the MCP log stay live
    // so the human can stop the AI or inspect the timeline while locked.
    for (QWidget* panel : {static_cast<QWidget*>(m_timeline),
                           static_cast<QWidget*>(m_props),
                           static_cast<QWidget*>(m_library),
                           static_cast<QWidget*>(m_workbench),
                           static_cast<QWidget*>(m_sessionProps),
                           static_cast<QWidget*>(m_sessionEnvironment),
                           static_cast<QWidget*>(m_sessionHistory),
                           static_cast<QWidget*>(m_sessionSettingsDialog)})
    {
        if (panel)
            panel->setEnabled(enabled);
    }
    if (m_viewport)
        m_viewport->setEditingEnabled(enabled);

    updateSessionActionStates();
}

void MainWindow::updateSessionActionStates()
{
    if (!m_session)
        return;

    const bool human = m_session->humanEditingEnabled();
    bool canUndo = false;
    bool canRedo = false;
    if (auto* document = m_session->document())
    {
        canUndo = document->store()->undoDepth() > 0;
        canRedo = document->store()->redoDepth() > 0;
    }
    if (m_undoAction)
        m_undoAction->setEnabled(human && canUndo);
    if (m_redoAction)
        m_redoAction->setEnabled(human && canRedo);
    if (m_exportAction)
        m_exportAction->setEnabled(human && !m_exportRunning);
    for (const QString& name : {QStringLiteral("saveAction"),
                                QStringLiteral("newProjectAction"),
                                QStringLiteral("openProjectAction")})
    {
        if (auto* action = findChild<QAction*>(name))
            action->setEnabled(human && !m_exportRunning);
    }
    if (m_settingsAction)
        m_settingsAction->setEnabled(human && !m_exportRunning);
}

void MainWindow::refreshSessionAfterExternalChange()
{
    if (!m_session || !m_session->document())
        return;

    QString error;
    if (!m_session->document()->notifyExternalChange(&error)
        && !error.isEmpty())
    {
        if (m_mcpLog)
            m_mcpLog->addSystemEvent(QStringLiteral("刷新工程失败"), error);
        statusBar()->showMessage(
            QStringLiteral("刷新工程失败：%1").arg(error), 8000);
    }

    // The whole-frame cache key includes the content hash; dropping it forces a
    // rescan on the next paint instead of showing stale pre-rendered frames.
    m_session->invalidateWorkbench();
    if (m_timeline)
        m_timeline->refreshFromSession();
    if (m_library)
        m_library->refresh();
    if (m_props)
        m_props->refresh();
    if (m_sessionProps)
        m_sessionProps->refresh();
    if (m_sessionEnvironment)
        m_sessionEnvironment->refresh();
    if (m_workbench)
        m_workbench->refreshSession();
    if (m_viewport)
        m_viewport->refreshSession();
    if (m_monitor)
        m_monitor->setProjectChanged();
    refreshSession();
}

MainWindow::~MainWindow()
{
    // The export worker borrows MediaServices and a project snapshot; wait for
    // it before the session (and its decoders) are destroyed.
    if (m_exportWatcher && m_exportWatcher->isRunning())
    {
        if (m_exportCancelled)
            m_exportCancelled->store(true);
        m_exportWatcher->waitForFinished();
    }
    if (m_exportTimer)
        m_exportTimer->stop();

}

void MainWindow::toggleWorkbench()
{
    if (!m_workbench || !m_viewport)
        return;
    if (m_workbench->isVisible())
    {
        m_workbench->hidePanel();
        return;
    }

    const QPoint anchor =
        m_viewport->workbenchButton()->geometry().bottomLeft() + QPoint(0, 8);
    const QSize parentSize = m_viewport->size();
    m_workbench->showDocked(
        pvf::panels::defaultDockRect(anchor, parentSize, QSize(640, 560),
                                     QSize(420, 300)));
}

void MainWindow::updateWindowTitle()
{
    if (m_session)
    {
        const bool pending = m_session->document()
                             && m_session->document()->hasPendingCommit();
        setWindowTitle(QStringLiteral("PVForge — %1%2")
                           .arg(m_session->name(),
                                pending ? QStringLiteral(" *") : QString()));
        return;
    }
}


void MainWindow::keyPressEvent(QKeyEvent* event)
{
    if (m_session)
    {
        QWidget* focus = QApplication::focusWidget();
        const bool textEditing =
            qobject_cast<QLineEdit*>(focus) || qobject_cast<QTextEdit*>(focus)
            || qobject_cast<QPlainTextEdit*>(focus)
            || qobject_cast<QAbstractSpinBox*>(focus)
            || qobject_cast<QComboBox*>(focus);
        if (!textEditing && !(event->modifiers() & ~Qt::KeypadModifier))
        {
            if (event->key() == Qt::Key_Delete
                || event->key() == Qt::Key_Backspace)
            {
                if (m_timeline)
                {
                    m_timeline->requestDeleteSelection();
                    event->accept();
                    return;
                }
            }
            if (event->key() == Qt::Key_Left || event->key() == Qt::Key_Right)
            {
                const int direction = event->key() == Qt::Key_Right ? 1 : -1;
                sessionGoToFrame(std::max(0, m_session->playhead() + direction),
                                 true);
                event->accept();
                return;
            }
        }
        QMainWindow::keyPressEvent(event);
        return;
    }
    QMainWindow::keyPressEvent(event);
}

bool MainWindow::saveProject()
{
    if (m_session)
        return saveSessionProject();
    return false;
}

void MainWindow::autoSave()
{
    if (m_session)
    {
        sessionAutoSave();
        return;
    }
}

void MainWindow::updateAutosaveTimer()
{
    if (!m_autosaveTimer)
        return;
    if (m_session)
    {
        const int minutes =
            std::clamp(m_session->appSettings().autoSaveMinutes, 1, 60);
        m_autosaveTimer->start(minutes * 60 * 1000);
        return;
    }
    m_autosaveTimer->stop();
}

#ifdef PVFORGE_TEST_HOOKS
void MainWindow::autoSaveNowForTest()
{
    autoSave();
}

void MainWindow::triggerSessionAutoSaveForTest()
{
    sessionAutoSave();
}
#endif

void MainWindow::sessionAutoSave()
{
    if (!m_session || !m_session->document())
        return;
    if (!m_session->document()->hasPendingCommit())
        return;

    QString error;
    m_session->flush(&error);
    if (!error.isEmpty())
    {
        statusBar()->showMessage(
            QStringLiteral("自动保存失败：%1").arg(error), 8000);
        return;
    }
    m_session->savePlayhead();
    statusBar()->showMessage(QStringLiteral("已自动保存"), 3000);
}

#ifdef PVFORGE_TEST_HOOKS
bool MainWindow::humanEditingEnabledForTest() const
{
    return m_session ? m_session->humanEditingEnabled() : true;
}

void MainWindow::reloadAutosaveSettingsForTest()
{
    updateAutosaveTimer();
}

bool MainWindow::autosaveActiveForTest() const
{
    return m_autosaveTimer && m_autosaveTimer->isActive();
}

int MainWindow::autosaveIntervalForTest() const
{
    return m_autosaveTimer ? m_autosaveTimer->interval() : 0;
}
#endif

void MainWindow::closeEvent(QCloseEvent* event)
{
    if (m_exportRunning)
    {
        statusBar()->showMessage(
            QStringLiteral("导出正在进行中，请先取消或等待完成。"), 5000);
        event->ignore();
        return;
    }

    if (m_session && m_session->toolCallInProgress())
    {
        // handleRpc() is still on the stack and will dereference the server
        // and Service after execute() returns. Destroying the session here
        // (even through a queued close) is a use-after-free.
        statusBar()->showMessage(
            QStringLiteral("AI 工具正在执行，请等待本次调用结束再关闭。"), 5000);
        event->ignore();
        return;
    }

    if (m_session)
    {
        // Edits are already on disk; flush only the debounced git commit and
        // persist the playhead next to the project.
        if (m_session->playback())
            m_session->playback()->pause();
        QString error;
        m_session->flush(&error);
        if (!error.isEmpty())
        {
            // A failed commit is not the same as an abnormal exit. Ask before
            // closing, and leave a persistent hint for the next open.
            bool closeAnyway = false;
            if (testMode())
            {
                closeAnyway = true;
            }
            else
            {
                for (;;)
                {
                    QMessageBox box(
                        QMessageBox::Warning, QStringLiteral("保存到 Git 失败"),
                        QStringLiteral("工程文本已保存在磁盘上，但 Git 提交失败：\n\n%1\n\n"
                                       "现在关闭会在下次打开时提示“提交失败”，"
                                       "未提交的文本不会被自动丢弃。")
                            .arg(error),
                        QMessageBox::NoButton, this);
                    QPushButton* retry = box.addButton(
                        QStringLiteral("重试提交"), QMessageBox::ActionRole);
                    QPushButton* close =
                        box.addButton(QStringLiteral("仍然关闭"),
                                      QMessageBox::DestructiveRole);
                    QPushButton* cancel =
                        box.addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
                    box.setDefaultButton(retry);
                    box.setEscapeButton(cancel);
                    box.exec();
                    if (box.clickedButton() == retry)
                    {
                        error.clear();
                        m_session->flush(&error);
                        if (error.isEmpty())
                            break;
                        continue;
                    }
                    closeAnyway = box.clickedButton() == close;
                    break;
                }
            }
            if (!closeAnyway)
            {
                event->ignore();
                return;
            }
            if (!error.isEmpty())
                m_session->document()->store()->markCommitFailure(error);
        }
        // Free the fixed MCP port before a project switch constructs the next
        // session (the new listener binds the same configured port).
        m_session->stopMcpServer();
        m_wiredSessionMcpServer = nullptr;
        event->accept();
        return;
    }

    event->accept();
}


void MainWindow::setFrame(int frame)
{
    if (m_session)
    {
        sessionGoToFrame(frame);
        return;
    }
}


void MainWindow::refreshAll()
{
    if (m_session)
    {
        refreshSession();
        return;
    }
}


void MainWindow::togglePlayback()
{
    if (m_session)
    {
        auto* playback = m_session->playback();
        if (!playback)
            return;
        if (playback->isPlaying())
        {
            playback->pause();
        }
        else
        {
            if (m_session->playhead() >= playback->contentEnd())
                sessionGoToFrame(0);
            playback->play();
        }
        updateSessionPlaybackUi();
        return;
    }
}

} // namespace pvf
