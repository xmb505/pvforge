#pragma once

// Frame providers for export.video.  The editor wires providers backed by its
// MediaExportSession (private decoders + final-only HTML browser); the MCP
// service supplies plain render2 providers so pvf_mcp2 does not have to depend
// on pvf_next_services.

#include "render2/Render.h"

namespace pvf::mcp2 {

// Installs the video/HTML providers used by export.video.  Empty providers keep
// render2 placeholders, exactly like preview.render_frame without providers.
// The editor sets providers that share its media services; a standalone test
// server leaves them unset.
void setExportFrameProviders(const render2::FrameProvider& videoFrame,
                             const render2::FrameProvider& htmlFrame);

// Reads the providers installed by setExportFrameProviders().
render2::FrameProvider exportVideoFrameProvider();
render2::FrameProvider exportHtmlFrameProvider();

} // namespace pvf::mcp2