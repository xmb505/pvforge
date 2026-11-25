#pragma once

// Internal header for the video export tool family.  Kept separate from
// mcp2/Internal.h so the export job slot (which needs the media/export
// modules) does not leak into every tool translation unit.

#include "mcp2/Internal.h"

#include <QJsonObject>
#include <QSize>
#include <QString>

namespace pvf::mcp2::detail {

// export.video: validates the arguments, snapshots the project and runs
// export2::exportVideo() to completion.  Synchronous: tools/call is serialised,
// so the encode occupies the only call lane until it returns.
Result exportVideo(Tx& tx, const QJsonObject& args);

// export.status: reports the terminal state of the most recent export job.
// A running job is never observable: export.video publishes the record only
// once the encode returned.
Result exportStatus(Tx& tx, const QJsonObject& args);

} // namespace pvf::mcp2::detail
