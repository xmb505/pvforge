#pragma once

// Internal header for the video export tool family.  Kept separate from
// mcp2/Internal.h so the export job slot (which needs the media/export
// modules) does not leak into every tool translation unit.

#include "mcp2/Internal.h"

#include <QJsonObject>
#include <QSize>
#include <QString>

namespace pvf::mcp2::detail {

// True while a video export started by any MCP client is still running.
// Service::execute uses it to refuse a second export instead of letting two
// encodes write the same project at once.
bool exportJobRunning();

// Best-effort cancellation used when the service/process shuts down.  The
// export2 worker removes its .part.mp4 file on cancellation, so a shutdown
// does not leave a half-written video behind.
void cancelExportJob();

// export.video: validates the arguments, snapshots the project and runs
// export2::exportVideo() to completion.
Result exportVideo(Tx& tx, const QJsonObject& args);

// export.status: reports position/progress/eta of the current or last job.
Result exportStatus(Tx& tx, const QJsonObject& args);

} // namespace pvf::mcp2::detail
