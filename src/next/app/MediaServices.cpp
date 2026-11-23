#include "next/app/MediaServices.h"

#include "assets/AssetStore.h"
#include "html2/HtmlFrameService.h"
#include "html2/PvhtmlRenderer.h"
#include "model/Entity.h"
#include "next/app/ProjectDocument.h"
#include "video2/VideoFrames.h"
#include "video2/VideoSequenceService.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonObject>
#include <QJsonValue>
#include <QVariantMap>

#include <QDebug>

#include <algorithm>
#include <cmath>
#include <optional>

namespace pvf::next {

namespace {

constexpr qint64 kVideoDiskBudgetBytes = 2LL * 1024 * 1024 * 1024;
constexpr int kDefaultVideoProxyWidth = 960;
constexpr int kDefaultVideoMemoryFrames = 64;
// HTML prefetch budget, in requests per plan (one plan is submitted whenever
// the playhead moves, playback starts or a debounced edit lands).
//
// One timeline frame costs one request per *active, time-dependent* HTML
// entity, so a fixed request count only ever covered a fraction of a second:
// with the previous flat 60 a project showing 11 HTML layers at 30 fps got 5
// timeline frames (0.17 s) of warm cache, and the background renderer can
// never catch up with playback.  The plan therefore targets one second of
// playback scaled by the number of active HTML entities (kPrefetchCoverSeconds
// x fps x activeEntities, static layers cost 1 each).
//
// Hard ceiling reasoning: the plan replaces the pending HtmlFrameService
// prefetch batch, and that worker renders strictly serially, so a huge batch is
// not "more cache", it is a very long queue: 600 requests at ~11.5 ms/render is
// ~7 s of backlog, already far past the point where the next playhead move
// throws the batch away.  600 also matches the largest useful case measured
// here (11 entities x 30 fps = 330) with headroom for 60 fps projects, and
// bounds the transient memory of the replacement batch (~600 x 400x60 RGB
// preview frames is a few tens of MB before the cache's own byte budget
// evicts older entries).
constexpr int kMaxHtmlPrefetchFrames = 600;
// Seconds of playback a single prefetch plan should keep warm.
constexpr int kPrefetchCoverSeconds = 1;
// Mirrors render2's fallback for an HTML asset without a declared logicalSize.
constexpr int kDefaultHtmlWidth = 800;
constexpr int kDefaultHtmlHeight = 120;

int floorFrame(double value)
{
    return int(std::floor(value));
}

int projectContentEnd(const model::Project& project)
{
    // Exclusive boundary one past the furthest closed root end.
    int end = 0;
    for (auto it = project.entities.constBegin(); it != project.entities.constEnd();
         ++it)
    {
        if (it.value().parentUuid.isEmpty())
            end = std::max(end, it.value().end + 1);
    }
    return end;
}

// The pvhtml.json logicalSize is stored as width/height metadata.  HTML entities
// use it as their model size; frames at any preview/export resolution only
// change sharpness, never placement.
QSize htmlLogicalSize(const assets::StoredAsset& asset)
{
    QSize logical(asset.metadata.value(QStringLiteral("width")).toInt(),
                  asset.metadata.value(QStringLiteral("height")).toInt());
    if (logical.width() <= 0 || logical.height() <= 0)
        logical = QSize(kDefaultHtmlWidth, kDefaultHtmlHeight);
    return logical;
}

} // namespace

MediaServices::MediaServices(ProjectDocument* document, const AppSettings& settings,
                             QObject* parent)
    : QObject(parent)
    , m_document(document)
    , m_settings(settings)
{
    if (m_document)
    {
        const QString assetsDir = m_document->assets().assetsDirectory();
        m_cacheRoot = QDir(QFileInfo(assetsDir).absolutePath())
                          .filePath(QStringLiteral(".cache"));
    }

    m_videoFrames = makeVideoFrames();
    m_html = std::make_unique<html2::HtmlFrameService>(
        QDir(m_cacheRoot).filePath(QStringLiteral("html")),
        settings.htmlMemoryBytes, settings.htmlDiskBytes);
    m_html->setChromeExecutable(settings.chromeExecutable);

    // frameReady is already emitted through a queued invocation; the extra
    // queued hop keeps the viewport refresh out of the render completion stack.
    connect(m_html.get(), &html2::HtmlFrameService::frameReady, this,
            [this](const AssetHash& assetHash, int, const QImage&) {
                m_htmlPending = false;
                m_thumbnailPending.remove(assetHash);
                emit htmlFrameReady();
            },
            Qt::QueuedConnection);
}

MediaServices::~MediaServices()
{
    stop();
}

bool MediaServices::start(QString* error)
{
    if (!m_html)
    {
        if (error)
            *error = tr("HTML 服务不可用");
        return false;
    }
    if (error)
        error->clear();

    // An explicit start always wins over a previous stop().
    m_stopped = false;

    // Browsers are only kept alive for projects that actually show HTML.
    if (!projectHasHtml())
        return true;

    return startHtml(error);
}

void MediaServices::stop()
{
    m_sequences.clear();
    if (m_videoFrames)
        m_videoFrames->clear();
    m_exportDecoders.clear();
    if (m_html)
        m_html->stop();
    m_stopped = true;
    m_htmlInFlight = false;
    m_htmlPending = false;
    m_lastPrefetchFrame = -1;
    // Queued thumbnails will never report back: the browsers are gone.  Left
    // in place they would block every later request for the same asset.
    m_thumbnailPending.clear();
}

void MediaServices::applySettings(const AppSettings& settings)
{
    const bool videoChanged = settings.videoProxyWidth != m_settings.videoProxyWidth
                              || settings.videoMemoryFrames != m_settings.videoMemoryFrames;
    const bool htmlConfigChanged = settings.htmlMemoryBytes != m_settings.htmlMemoryBytes
                                   || settings.htmlDiskBytes != m_settings.htmlDiskBytes
                                   || settings.chromeExecutable != m_settings.chromeExecutable;
    m_settings = settings;

    if (htmlConfigChanged && m_html)
    {
        m_html->stop();
        m_html = std::make_unique<html2::HtmlFrameService>(
            QDir(m_cacheRoot).filePath(QStringLiteral("html")),
            settings.htmlMemoryBytes, settings.htmlDiskBytes);
        m_html->setChromeExecutable(settings.chromeExecutable);
        connect(m_html.get(), &html2::HtmlFrameService::frameReady, this,
                [this](const AssetHash& assetHash, int, const QImage&) {
                    m_htmlPending = false;
                    m_thumbnailPending.remove(assetHash);
                    emit htmlFrameReady();
                },
                Qt::QueuedConnection);
        m_htmlInFlight = false;
        m_htmlPending = false;
        m_lastPrefetchFrame = -1;
        m_htmlStartFailed = false;
        m_htmlError.clear();
        // The old service is gone with its queued renders; a new one starts
        // from a clean command line and must not inherit the stopped state.
        m_stopped = false;
        m_thumbnailPending.clear();
        if (projectHasHtml())
        {
            QString startError;
            if (!startHtml(&startError))
                emit htmlServiceFailed(startError);
        }
    }

    if (!videoChanged)
        return;

    // SequenceOptions bake in the proxy width and memory budget, so both the
    // extracted sequences and the proxy decoder start over.
    m_sequences.clear();
    m_videoFrames = makeVideoFrames();
}

bool MediaServices::htmlRunning() const
{
    return m_html && m_html->isRunning();
}

void MediaServices::stopExportHtml()
{
    if (m_html)
        m_html->stopFinal();
}

bool MediaServices::startHtml(QString* error)
{
    if (htmlRunning())
    {
        if (error)
            error->clear();
        return true;
    }
    if (m_htmlStartFailed)
    {
        if (error)
            *error = m_htmlError;
        return false;
    }

    QString message;
    if (!m_html->start(&message))
    {
        m_htmlStartFailed = true;
        m_htmlError = message.isEmpty() ? tr("HTML 服务启动失败") : message;
        if (error)
            *error = m_htmlError;
        emit htmlServiceFailed(m_htmlError);
        return false;
    }

    m_htmlError.clear();
    if (error)
        error->clear();
    return true;
}

bool MediaServices::projectHasHtml() const
{
    if (!m_document)
        return false;
    const auto& entities = m_document->project().entities;
    for (auto it = entities.constBegin(); it != entities.constEnd(); ++it)
    {
        const model::Entity& entity = it.value();
        if (entity.content.kind == ContentKind::Asset
            && entity.content.asset.type == AssetType::Html)
            return true;
    }

    // HTML dragged from the asset bin onto the timeline is still an asset, and
    // an asset that was imported but not placed yet must get its thumbnail.
    // list() already drops assets whose bundle went missing.
    const QVector<assets::StoredAsset> stored = m_document->assets().list();
    for (const assets::StoredAsset& asset : stored)
    {
        if (asset.type == AssetType::Html)
            return true;
    }
    return false;
}

const model::Entity* MediaServices::findAssetEntity(const Uuid& uuid,
                                                    AssetType type) const
{
    if (!m_document)
        return nullptr;
    const auto& entities = m_document->project().entities;
    const auto it = entities.constFind(uuid);
    if (it == entities.constEnd())
        return nullptr;
    const model::Entity& entity = it.value();
    if (entity.content.kind != ContentKind::Asset
        || entity.content.asset.type != type)
        return nullptr;
    return &entity;
}

QString MediaServices::contentFilePath(const assets::StoredAsset& asset) const
{
    const QStringList names = QDir(asset.directory).entryList(
        {QStringLiteral("content.*")}, QDir::Files, QDir::Name);
    if (names.isEmpty())
        return {};
    return QDir(asset.directory).filePath(names.first());
}

int MediaServices::projectFps() const
{
    if (!m_document)
        return 30;
    return std::max(1, m_document->project().settings.fps);
}

QSize MediaServices::proxySize(const assets::StoredAsset& asset) const
{
    const int sourceWidth = asset.metadata.value(QStringLiteral("width")).toInt();
    const int sourceHeight = asset.metadata.value(QStringLiteral("height")).toInt();
    if (sourceWidth <= 0 || sourceHeight <= 0)
        return {};

    const int maxWidth = m_settings.videoProxyWidth > 0
                             ? m_settings.videoProxyWidth
                             : kDefaultVideoProxyWidth;
    const int width = std::min(maxWidth, sourceWidth);
    const int height = std::max(
        1, int(std::lround(double(sourceHeight) * double(width) / double(sourceWidth))));
    return QSize(width, height);
}

QImage MediaServices::videoFrame(const Uuid& entityUuid, double projectFrame)
{
    const model::Entity* entity = findAssetEntity(entityUuid, AssetType::Video);
    if (!entity)
        return {};

    const auto asset =
        m_document->assets().get(entity->content.asset.hash);
    if (!asset)
        return {};

    const int localFrame = floorFrame(projectFrame - entity->start);
    const int sourceFrame = entity->content.asset.sourceIn + localFrame;

    if (video2::VideoSequenceService* sequence = sequenceService(*asset))
    {
        const QImage frame = sequence->frame(sourceFrame);
        if (!frame.isNull())
            return frame;
    }

    const QString path = contentFilePath(*asset);
    if (!path.isEmpty() && m_videoFrames)
    {
        video2::Request request;
        request.path = path;
        request.sourceFrame = sourceFrame;
        request.fps = projectFps();
        request.size = proxySize(*asset);
        request.proxy = true;
        const QImage frame = m_videoFrames->frame(request);
        if (!frame.isNull())
            return frame;
    }
    return {};
}

QImage MediaServices::htmlFrame(const Uuid& entityUuid, double projectFrame)
{
    if (!m_html || m_htmlInFlight)
        return {};

    const model::Entity* entity = findAssetEntity(entityUuid, AssetType::Html);
    if (!entity)
        return {};

    const auto asset =
        m_document->assets().get(entity->content.asset.hash);
    if (!asset)
        return {};

    const html2::FrameRequest request =
        makeHtmlRequest(*entity, *asset, projectFrame);

    // paintEvent() must never wait: a cache hit draws now, a miss queues the
    // frontend worker and the frameReady signal refreshes the viewport.
    QImage image = m_html->cachedLowRes(request);
    if (!image.isNull())
    {
        m_htmlPending = false;
        return image;
    }

    m_html->requestLowRes(request);
    m_htmlPending = true;
    return {};
}

void MediaServices::prepareHtmlPreview(int maxWaitMs){
    if (!m_html || !m_document || m_preparingHtml || m_htmlInFlight)
        return;

    const int playhead = m_document->playhead();
    QElapsedTimer elapsed;
    elapsed.start();

    const model::Project& project = m_document->project();
    for (auto it = project.entities.constBegin(); it != project.entities.constEnd();
         ++it)
    {
        const model::Entity& entity = it.value();
        if (entity.content.kind != ContentKind::Asset
            || entity.content.asset.type != AssetType::Html)
            continue;
        if (playhead < entity.start || playhead > entity.end)
            continue;

        const auto asset = m_document->assets().get(entity.content.asset.hash);
        if (!asset)
            continue;

        const html2::FrameRequest request =
            makeHtmlRequest(entity, *asset, double(playhead));
        if (!m_html->cachedLowRes(request).isNull())
            continue;

        const int remaining = maxWaitMs - int(elapsed.elapsed());
        if (remaining <= 0)
            break;

        m_preparingHtml = true;
        const QImage image = m_html->lowResWait(request, remaining);
        m_preparingHtml = false;
        if (!image.isNull())
            m_htmlPending = false;
    }
}

void MediaServices::prefetchHtml(int frame, bool force)
{
    if (!m_html || !m_document)
        return;
    if (force)
        m_lastPrefetchFrame = -1;
    if (m_lastPrefetchFrame == frame)
        return;
#ifdef PVFORGE_TEST_HOOKS
    if (!m_prefetchSink && !m_html->isRunning())
        return;
#else
    if (!m_html->isRunning())
        return;
#endif

    const QVector<html2::FrameRequest> requests =
        buildHtmlPrefetchRequests(frame);
    // Record the frame even for an empty plan: repeating it would only rebuild
    // the same empty list.
    m_lastPrefetchFrame = frame;
    if (requests.isEmpty())
        return;

#ifdef PVFORGE_TEST_HOOKS
    if (m_prefetchSink)
    {
        m_prefetchSink(requests);
        return;
    }
#endif
    m_html->prefetch(requests);
}

QVector<html2::FrameRequest> MediaServices::buildHtmlPrefetchRequests(
    int frame) const
{
    QVector<html2::FrameRequest> requests;
    if (!m_document)
        return requests;

    const model::Project& project = m_document->project();
    const int contentEnd = projectContentEnd(project);
    const int fps = projectFps();

    // The active HTML layers, each one with its own quota.  "Active" is the
    // same test the fill applies: the playhead lies inside the clip and the
    // asset still exists.  A static page shares one cache entry for every
    // timeline frame, so it costs a single request, never a whole second.
    struct HtmlLayer
    {
        const model::Entity* entity = nullptr;
        std::optional<assets::StoredAsset> asset;
        bool timeDependent = true;
        int quota = 0;
        int boundary = 0;    // the first frame whose cache key can differ
        int nextHistory = 0; // the first frame before the playhead still free
    };
    QVector<HtmlLayer> layers;
    for (auto it = project.entities.constBegin(); it != project.entities.constEnd();
         ++it)
    {
        const model::Entity& entity = it.value();
        if (entity.content.kind != ContentKind::Asset
            || entity.content.asset.type != AssetType::Html)
            continue;
        if (frame < entity.start || frame > entity.end)
            continue;
        const auto asset = m_document->assets().get(entity.content.asset.hash);
        if (!asset)
            continue;

        int segmentEnd = entity.end + 1;
        if (contentEnd > 0)
            segmentEnd = std::min(segmentEnd, contentEnd);
        if (segmentEnd <= frame)
            continue;

        // The next whole-frame keyframe is the first frame whose cache key can
        // differ from the current one; stop before it because the frontend
        // browser renders that frame when playback reaches it.
        int boundary = segmentEnd;
        for (const model::Keyframe& key : entity.keyframes)
        {
            const qint64 absolute = qint64(entity.start) + key.frame;
            if (absolute > frame && absolute < boundary)
            {
                boundary = int(absolute);
                break;
            }
        }

        HtmlLayer layer;
        layer.entity = &entity;
        layer.asset = asset;
        layer.timeDependent =
            asset->metadata.value(QStringLiteral("timeDependent")).toBool(true);
        layer.boundary = boundary;
        layer.nextHistory = frame - 1;
        layers.append(layer);
    }
    if (layers.isEmpty())
        return requests;

    // The demand: one second of playback per time-dependent layer, a single
    // request per static one.
    int demand = 0;
    for (const HtmlLayer& layer : layers)
        demand += layer.timeDependent ? fps * kPrefetchCoverSeconds : 1;

    // The hard cap.  Every layer gets its own quota, never a shared counter:
    // with one shared counter the first layer filled the whole budget from
    // the playhead to its keyframe boundary and every other layer got
    // nothing.  When the demand does not fit the cap, the quota is scaled
    // down proportionally so that every layer keeps a share (never zero).
    const bool capped = demand > kMaxHtmlPrefetchFrames;
    const int share = std::max(1, kMaxHtmlPrefetchFrames / int(layers.size()));
    int maxQuota = 0;
    for (HtmlLayer& layer : layers)
    {
        layer.quota = layer.timeDependent
                          ? (capped ? share : fps * kPrefetchCoverSeconds)
                          : 1;
        maxQuota = std::max(maxQuota, layer.quota);
    }

    if (capped)
    {
        // The batch sits at the hard cap and the renderer walks it serially,
        // so it is filled in rounds, one frame per layer per round: every
        // layer reaches its earliest frames first and the truncation stays
        // fair instead of favouring the first layer of the list.
        for (int round = 0; round < maxQuota; ++round)
        {
            for (const HtmlLayer& layer : layers)
            {
                if (round >= layer.quota)
                    continue;
                const int f = layer.timeDependent ? frame + round : frame;
                if (f >= layer.boundary)
                    continue;
                requests.append(
                    makeHtmlRequest(*layer.entity, *layer.asset, double(f)));
                if (requests.size() >= kMaxHtmlPrefetchFrames)
                    return requests;
            }
        }
        return requests;
    }

    // The batch fits the hard cap: every layer spends its own quota, forward
    // first (up to its keyframe boundary), then the frames before the
    // playhead for scrubbing backwards.
    for (HtmlLayer& layer : layers)
    {
        if (!layer.timeDependent)
        {
            // A static page shares one cache entry for every timeline frame.
            requests.append(
                makeHtmlRequest(*layer.entity, *layer.asset, double(frame)));
            continue;
        }

        int used = 0;
        for (int f = frame; f < layer.boundary && used < layer.quota; ++f)
        {
            requests.append(
                makeHtmlRequest(*layer.entity, *layer.asset, double(f)));
            ++used;
        }
        // Then fill the frames before the playhead for scrubbing backwards.
        for (int f = layer.nextHistory; f >= layer.entity->start && used < layer.quota;
             --f)
        {
            requests.append(
                makeHtmlRequest(*layer.entity, *layer.asset, double(f)));
            ++used;
            layer.nextHistory = f - 1;
        }
    }

    // A lone layer owns the whole hard cap: its batch may also reach back
    // through the layer's own history.  That only happens when the clip
    // reaches that far back, otherwise the batch would end in a half covered
    // window; a layer that shares the budget keeps its quota only.
    if (layers.size() == 1 && layers.first().timeDependent)
    {
        const HtmlLayer& layer = layers.first();
        int leftover = kMaxHtmlPrefetchFrames - demand;
        const int history = layer.nextHistory - layer.entity->start + 1;
        if (leftover > 0 && history >= leftover)
        {
            for (int f = layer.nextHistory; f >= layer.entity->start && leftover > 0;
                 --f)
            {
                requests.append(
                    makeHtmlRequest(*layer.entity, *layer.asset, double(f)));
                --leftover;
            }
        }
    }
    return requests;
}

QImage MediaServices::htmlFrameBlocking(const Uuid& entityUuid,
                                        double projectFrame, int maxWaitMs)
{
    if (!m_html || m_htmlInFlight)
        return {};

    const model::Entity* entity = findAssetEntity(entityUuid, AssetType::Html);
    if (!entity)
        return {};
    const auto asset = m_document->assets().get(entity->content.asset.hash);
    if (!asset)
        return {};

    const html2::FrameRequest request =
        makeHtmlRequest(*entity, *asset, projectFrame);
    m_htmlInFlight = true;
    const QImage image = m_html->lowResWait(request, maxWaitMs);
    m_htmlInFlight = false;
    return image;
}

QImage MediaServices::htmlThumbnail(const AssetHash& hash, const QSize& target)
{
    if (!m_html || !m_document || hash.isEmpty())
        return {};
    if (!target.isValid() || target.isEmpty())
        return {};

    const auto asset = m_document->assets().get(hash);
    if (!asset || asset->type != AssetType::Html)
        return {};

    // One render size for every caller: the hover card's 240x150 box.  Asking
    // Chrome for the icon-sized frame instead would give the icon and the card
    // different request keys (so neither reuses the other's render) and the
    // card would upscale a 48x27 image; callers downscale the shared base
    // image to whatever they paint.  Still far below a keyframe-sized render.
    constexpr QSize kThumbnailBaseSize(240, 150);
    const QSize logical = htmlLogicalSize(*asset);
    const QSize size = QSize(logical.width(), logical.height())
                           .scaled(kThumbnailBaseSize, Qt::KeepAspectRatio);
    if (size.isEmpty())
        return {};
#ifdef PVFORGE_TEST_HOOKS
    m_lastThumbnailRequestSize = size;
#endif

    html2::FrameRequest request;
    request.assetHash = hash;
    request.bundleDir = QDir(asset->directory).filePath(QStringLiteral("bundle"));
    request.entry = asset->metadata.value(QStringLiteral("entry")).toString();
    if (request.entry.isEmpty())
        request.entry = QStringLiteral("index.html");
    request.timeDependent =
        asset->metadata.value(QStringLiteral("timeDependent")).toBool(true);
    // Frame 0 with the declared defaults: no entity, no keyframe sample.
    request.localFrame = 0;
    request.time = 0.0;
    request.size = size;
    request.vars =
        asset->metadata.value(QStringLiteral("variables")).toObject().toVariantMap();

    const QImage cached = m_html->cachedLowRes(request);
    if (!cached.isNull())
        return cached;

    // An HTML asset that is only in the asset bin never reaches start() (the
    // project used to look HTML-free), so the browser pipeline is started here,
    // once.  The conditions mirror startHtml(): never revive an explicitly
    // stopped service, never retry after a recorded start failure, and a second
    // icon repaint is a no-op thanks to the pending set below.
    if (!m_html->isRunning() && !m_htmlStartFailed && !m_stopped)
    {
        QString startError;
        if (!startHtml(&startError) || !m_html->isRunning())
            return {};
    }

    // Queue only while the browser pipeline is actually running.  Asking a
    // stopped service leaves a pending frame that never reports back, so the
    // pending entry (and the worker it pins) outlives the request and blocks
    // teardown; a project whose browsers failed to start must stay on the
    // placeholder anyway, and the asset bin repaints often enough that
    // restarting Chrome per icon is not an option either.
    if (m_html->isRunning() && !m_thumbnailPending.contains(hash))
    {
        m_html->requestLowRes(request);
        m_thumbnailPending.insert(hash);
    }
    return {};
}

QImage MediaServices::exportVideoFrame(const Uuid& entityUuid,
                                       double projectFrame)
{
    const model::Entity* entity = findAssetEntity(entityUuid, AssetType::Video);
    if (!entity || !m_document)
        return {};

    const auto asset =
        m_document->assets().get(entity->content.asset.hash);
    if (!asset)
        return {};

    const QString path = contentFilePath(*asset);
    if (path.isEmpty())
        return {};

    if (m_exportDecoders.find(asset->hash) == m_exportDecoders.end())
    {
        // One sequential decoder per video asset: an export that interleaves
        // two clips keeps both files open and decodes each strictly forward
        // instead of re-opening/seeking per frame (issue #131).
        m_exportDecoders.emplace(
            asset->hash, std::make_unique<video2::VideoFrames>(0, 2));
    }
    video2::VideoFrames& decoder = *m_exportDecoders.at(asset->hash);

    video2::Request request;
    request.path = path;
    // Keep the fractional project frame so 2x/4x export samples the source
    // between project frames instead of repeating floor()ed ones.
    request.sourceFrame =
        entity->content.asset.sourceIn + (projectFrame - entity->start);
    request.fps = projectFps();
    request.size = QSize();
    request.proxy = false;

    QString error;
    const QImage image = decoder.frame(request, &error);
    if (!error.isEmpty())
        qWarning().noquote() << "export video frame failed:" << error;
    return image;
}

QImage MediaServices::exportHtmlFrame(const Uuid& entityUuid,
                                      double projectFrame,
                                      const QSize& exportPixelSize)
{
    if (!m_html || !m_document)
        return {};
    if (!exportPixelSize.isValid() || exportPixelSize.isEmpty())
        return {};

    const model::Entity* entity = findAssetEntity(entityUuid, AssetType::Html);
    if (!entity)
        return {};

    const auto asset =
        m_document->assets().get(entity->content.asset.hash);
    if (!asset)
        return {};

    // Renderer/service is started lazily by finalFrame(); the export caller
    // normally pre-starts it on the main thread before launching the worker.
    html2::FrameRequest request =
        makeHtmlRequest(*entity, *asset, projectFrame);

    // Export density: exportPixelSize is the encoded canvas in pixels, so the
    // logical-size model rect maps to that many pixels per model unit.  This
    // keeps 2x/4x exports at the same composition as 1x and the preview.
    const model::ProjectSettings& settings = m_document->project().settings;
    const double densityX = settings.width > 0
                                ? double(exportPixelSize.width())
                                      / double(settings.width)
                                : 1.0;
    const double densityY = settings.height > 0
                                ? double(exportPixelSize.height())
                                      / double(settings.height)
                                : 1.0;
    const double density = std::min(densityX, densityY);
    const QSize logical = htmlLogicalSize(*asset);
    request.size = QSize(
        std::max(1, int(std::lround(double(logical.width()) * density))),
        std::max(1, int(std::lround(double(logical.height()) * density))));

    QString error;
    const QImage image = m_html->finalFrame(request, &error);
    if (image.isNull())
        qWarning().noquote() << "export HTML frame failed:"
                             << (error.isEmpty() ? m_htmlError : error);
    return image;
}

#ifdef PVFORGE_TEST_HOOKS
QSize MediaServices::htmlRequestSizeForTest(const Uuid& entityUuid) const
{
    const model::Entity* entity = findAssetEntity(entityUuid, AssetType::Html);
    if (!entity || !m_document)
        return {};
    const auto asset = m_document->assets().get(entity->content.asset.hash);
    return asset ? htmlRequestSize(*asset) : QSize();
}

QVariantMap MediaServices::htmlRequestVarsForTest(const Uuid& entityUuid,
                                                  double projectFrame) const
{
    // Deliberately no browser: makeHtmlRequest() and the manifest merge run
    // before any renderer is started, so this also guards the default merge on
    // machines where Chrome cannot start.
    const model::Entity* entity = findAssetEntity(entityUuid, AssetType::Html);
    if (!entity || !m_document)
        return {};
    const auto asset = m_document->assets().get(entity->content.asset.hash);
    if (!asset)
        return {};
    return makeHtmlRequest(*entity, *asset, projectFrame).vars;
}
#endif

QSize MediaServices::htmlRequestSize(const assets::StoredAsset& asset) const
{
    // Preview clarity is a fraction of the logical model size, so a 0.5
    // preview and a 2x export draw the same composition at different
    // resolutions.
    const QSize logical = htmlLogicalSize(asset);

    const double scale = m_settings.htmlScale > 0.0 ? m_settings.htmlScale : 0.5;
    int width = std::max(1, int(std::lround(double(logical.width()) * scale)));
    int height = std::max(1, int(std::lround(double(logical.height()) * scale)));

    const int maxWidth = m_settings.htmlMaxWidth;
    if (maxWidth > 0 && width > maxWidth)
    {
        height = std::max(
            1, int(std::lround(double(height) * double(maxWidth) / double(width))));
        width = maxWidth;
    }
    return QSize(width, height);
}

html2::FrameRequest MediaServices::makeHtmlRequest(const model::Entity& entity,
                                                   const assets::StoredAsset& asset,
                                                   double projectFrame) const
{
    html2::FrameRequest request;
    request.assetHash = entity.content.asset.hash;
    request.bundleDir =
        QDir(asset.directory).filePath(QStringLiteral("bundle"));
    request.entry = asset.metadata.value(QStringLiteral("entry")).toString();
    if (request.entry.isEmpty())
        request.entry = QStringLiteral("index.html");
    request.timeDependent =
        asset.metadata.value(QStringLiteral("timeDependent")).toBool(true);
    request.localFrame = floorFrame(projectFrame - entity.start);
    request.time = (projectFrame - entity.start) / double(projectFps());
    request.size = htmlRequestSize(asset);

    // Metadata declares the variables (and their defaults); the whole-frame
    // keyframe sample overrides numeric variables at the entity-relative
    // frame.  Non-number variables never enter a keyframe.  The defaults go in
    // as the sample fallback too, so a keyframe that sets only some of the
    // declared variables keeps the rest at their manifest value.
    const QJsonObject declared =
        asset.metadata.value(QStringLiteral("variables")).toObject();
    request.vars = declared.toVariantMap();
    const model::KeyframeSample sample =
        model::entitySampleAt(entity, projectFrame - entity.start, declared);
    for (auto it = sample.htmlVars.constBegin();
         it != sample.htmlVars.constEnd(); ++it)
    {
        if (it.value().isDouble())
            request.vars.insert(it.key(), it.value().toDouble());
    }
    return request;
}

video2::VideoSequenceService* MediaServices::sequenceService(
    const assets::StoredAsset& asset)
{
    const auto existing = m_sequences.find(asset.hash);
    if (existing != m_sequences.end())
        return existing->second.get();

    const QString path = contentFilePath(asset);
    if (path.isEmpty())
        return nullptr;

    video2::SequenceOptions options;
    options.cacheRoot = QDir(m_cacheRoot).filePath(QStringLiteral("video"));
    options.assetHash = asset.hash;
    options.videoPath = path;
    options.projectFps = projectFps();
    options.maxWidth = m_settings.videoProxyWidth > 0
                           ? m_settings.videoProxyWidth
                           : kDefaultVideoProxyWidth;
    options.diskBudgetBytes = kVideoDiskBudgetBytes;
    options.memoryEntries = m_settings.videoMemoryFrames;
    // The viewport only consumes the sequence the extraction queue wrote; it
    // must never race that single writer (issue #126).
    options.readOnly = true;

    auto sequence = std::make_unique<video2::VideoSequenceService>(options);
    video2::VideoSequenceService* raw = sequence.get();
    m_sequences.emplace(asset.hash, std::move(sequence));
    return raw;
}

#ifdef PVFORGE_TEST_HOOKS
video2::VideoSequenceService* MediaServices::videoSequenceForTest(
    const AssetHash& hash) const
{
    const auto it = m_sequences.find(hash);
    return it == m_sequences.end() ? nullptr : it->second.get();
}
#endif

std::unique_ptr<video2::VideoFrames> MediaServices::makeVideoFrames() const
{
    const int proxyWidth = m_settings.videoProxyWidth > 0
                               ? m_settings.videoProxyWidth
                               : kDefaultVideoProxyWidth;
    const int memoryEntries = m_settings.videoMemoryFrames >= 0
                                  ? m_settings.videoMemoryFrames
                                  : kDefaultVideoMemoryFrames;
    return std::make_unique<video2::VideoFrames>(proxyWidth, memoryEntries);
}

} // namespace pvf::next
