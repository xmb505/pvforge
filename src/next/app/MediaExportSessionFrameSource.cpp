#include "next/app/MediaExportSessionFrameSource.h"

#include "next/app/MediaExportSession.h"
#include "next/settings/SettingsStore.h"

#include <mutex>
#include <utility>

namespace pvf::next {

struct MediaExportSessionFrameSource::Impl
{
    // AppSettings and MediaExportSession are complete here only; the header
    // forward-declares AppSettings so callers need no settings include.
    Impl(model::Project project, const assets::AssetStore& assets,
         const AppSettings& settings, QSize exportPixelSize)
        : project(std::move(project))
        , assets(assets)
        , settings(settings)
        , exportPixelSize(exportPixelSize)
    {
    }

    // The export worker is the only thread that uses the session; the mutex
    // only serialises the lazy creation against a provider copied elsewhere.
    MediaExportSession& session()
    {
        std::lock_guard<std::mutex> lock(mutex);
        // MediaExportSession is neither copyable nor movable (it owns decoders
        // and a browser), so it is created directly into a stable allocation.
        if (!value)
        {
            value = std::make_unique<MediaExportSession>(
                project, assets, settings, exportPixelSize);
        }
        return *value;
    }

    model::Project project;
    assets::AssetStore assets;
    AppSettings settings;
    QSize exportPixelSize;
    std::mutex mutex;
    std::unique_ptr<MediaExportSession> value;
};

MediaExportSessionFrameSource::MediaExportSessionFrameSource(
    model::Project project, const assets::AssetStore& assets,
    const AppSettings& settings, QSize exportPixelSize)
    : m_impl(std::make_unique<Impl>(std::move(project), assets, settings,
                                    exportPixelSize))
{
}

MediaExportSessionFrameSource::~MediaExportSessionFrameSource()
{
    // Release the decoders/browser on the thread that created them (the export
    // worker) before the session object itself is destroyed.
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (m_impl->value)
        m_impl->value->finish();
}

QImage MediaExportSessionFrameSource::videoFrame(const Uuid& entityUuid,
                                                 double projectFrame)
{
    return m_impl->session().videoFrame(entityUuid, projectFrame);
}

QImage MediaExportSessionFrameSource::htmlFrame(const Uuid& entityUuid,
                                               double projectFrame)
{
    return m_impl->session().htmlFrame(entityUuid, projectFrame);
}

ExportFrameProviders exportFrameProviders(
    std::shared_ptr<MediaExportSessionFrameSource> source)
{
    ExportFrameProviders providers;
    providers.video = [source](const Uuid& entityUuid, double projectFrame) {
        return source->videoFrame(entityUuid, projectFrame);
    };
    providers.html = [source](const Uuid& entityUuid, double projectFrame) {
        return source->htmlFrame(entityUuid, projectFrame);
    };
    return providers;
}

} // namespace pvf::next