#pragma once

// Export2 frame sources backed by next::MediaExportSession (private decoders
// and a final-only HTML browser).  This is the bridge export2 deliberately does
// not own: MediaExportSession.h names html2/video2/services, so the shell
// (which links pvf_next_services) includes this header alone and pvf_mcp2
// keeps no export2 -> services edge.

#include "common/Types.h"
#include "export2/Export.h"
#include "render2/Render.h"

#include <QImage>
#include <QSize>

#include <memory>

namespace pvf::model {
struct Project;
}

namespace pvf::assets {
class AssetStore;
}

namespace pvf::next {

struct AppSettings;
class MediaExportSession;

// One MediaExportSession captured from the project, its assets and the shell
// settings, with no dependency on the Document: dropping or editing the live
// project after capture does not change the frames (issue #126).  The session
// is created lazily on the first frame request (the export worker) and
// finish()ed when the last copy goes away.
//
// The caller decides which project the frames describe: the shell passes the
// same snapshot to export2::exportVideo(), so the session and the encoder never
// disagree about the project.
class MediaExportSessionFrameSource
{
public:
    MediaExportSessionFrameSource(model::Project project,
                                  const assets::AssetStore& assets,
                                  const AppSettings& settings,
                                  QSize exportPixelSize);
    ~MediaExportSessionFrameSource();

    MediaExportSessionFrameSource(const MediaExportSessionFrameSource&) = delete;
    MediaExportSessionFrameSource& operator=(
        const MediaExportSessionFrameSource&) = delete;

    // export2 frame providers.  A null image means "no frame right now" and is
    // never treated as valid content by render2/export2.
    QImage videoFrame(const Uuid& entityUuid, double projectFrame);
    QImage htmlFrame(const Uuid& entityUuid, double projectFrame);

private:
    struct Impl;

    std::unique_ptr<Impl> m_impl;
};

struct ExportFrameProviders
{
    render2::FrameProvider video;
    render2::FrameProvider html;
};

// Providers that render through `source`.  Each one keeps the shared_ptr, so
// the session lives exactly as long as something still holds a provider; the
// caller may therefore drop its own pointer once export2 returns.
ExportFrameProviders exportFrameProviders(
    std::shared_ptr<MediaExportSessionFrameSource> source);

} // namespace pvf::next