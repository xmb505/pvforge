#pragma once

// Frame providers for export.video.
//
// Two ways in, both without a pvf_mcp2 -> pvf_next_services edge:
//   - the editor registers an installer and installs providers backed by its
//     MediaExportSession (private decoders + final-only HTML browser) for the
//     exact project snapshot it is exporting;
//   - a standalone server/test installs plain providers that are applied to the
//     project the tool is already working on (no snapshot replacement).

#include "common/Types.h"
#include "model/Project.h"
#include "render2/Render.h"

#include <QSize>

#include <functional>

namespace pvf::mcp2 {

// Asks the editor to install providers covering the project it would export
// now: startFrame/endFrame are the half-open range, outputSize the size the
// tool decided on (empty = project canvas).  Returns true when an editor tried
// to install (it may still have installed nothing while its own export runs).
using ExportFrameProviderInstaller =
    std::function<bool(int startFrame, int endFrame, QSize outputSize)>;

void setExportFrameProviderInstaller(ExportFrameProviderInstaller installer);

// Empty when no editor is attached (standalone MCP server, tests).
ExportFrameProviderInstaller exportFrameProviderInstaller();

// Editor side: runs when export.video returns from the encode (success or
// failure), so the editor can drop the snapshot it installed and release its
// decoders and Chrome instead of holding them until the next export or a
// project close.  ExportTools calls notifyExportFinished() on every return
// after the installer ran; the separate function also lets tests assert the
// editor side without encoding a video.
using ExportFinishedCallback = std::function<void()>;

void setExportFinishedCallback(ExportFinishedCallback callback);

// Runs the registered callback once (outside the provider lock).  A no-op when
// no editor is attached.
void notifyExportFinished();

// Empty when no editor is attached.  Mirrors exportFrameProviderInstaller() so
// callers (and tests) can tell whether a finished hook is still installed.
ExportFinishedCallback exportFinishedCallback();

// Editor-side ownership of the installer and finished-callback slots.  They
// are process-wide, but a project switch constructs the next session (which
// installs its own callbacks) before the old window closes; without an owner
// the old session's late teardown would silently wipe the new registration.
// Records `owner`, its installer and its finished callback in one critical
// section: a half-registered session (new owner, old session's lambdas) would
// let the old session's teardown leave dangling captures in the slots.  Taking
// over from a different owner also drops that project's installed snapshot, so
// an export for this project can never encode the previous one's frames.
void registerExportSlots(const void* owner,
                         ExportFrameProviderInstaller installer,
                         ExportFinishedCallback finished);

// Clears the installer, the finished callback and the editor-installed export
// snapshot (standalone/test providers are left alone, like
// clearInstalledExport()) only while `owner` still owns the slots, and then
// drops ownership.  Returns true when it cleared them; a second call from the
// same session is a harmless no-op, as is a call from a session that no longer
// owns the slots.  Doing the check and the clear under one lock keeps a stale
// session from racing a new one.
bool releaseExportSlotsIfOwner(const void* owner);

// Editor side: installs the providers together with the project copy they
// decode against, so export.video renders exactly this snapshot and never the
// live document.  An empty provider leaves render2 placeholders for that layer.
// export.video drops the installation as soon as it has copied the providers
// (they keep the snapshot alive themselves), so a stale snapshot is never
// reused by the next export.
void setInstalledExport(const model::Project& project,
                        const render2::FrameProvider& videoFrame,
                        const render2::FrameProvider& htmlFrame);

// Drops an editor-installed snapshot; providers installed through
// setExportFrameProviders() (standalone/test path) are left untouched.
void clearInstalledExport();

// Drops everything, including the standalone/test providers.
void resetExportFrameProviders();

// Test/standalone side: providers applied to the tool's own project copy.  No
// editor is involved, so export.video will not ask for a snapshot.
void setExportFrameProviders(const render2::FrameProvider& videoFrame,
                             const render2::FrameProvider& htmlFrame);

// Copies the active providers (and, for the editor path, the project snapshot
// they belong to) into the given outputs.  Returns false when nothing usable is
// installed; `snapshot` is then left untouched and the caller keeps its own
// project copy.  The copy is taken under the lock and providers are only ever
// invoked after it is released.
bool takeExportFrameProviders(model::Project* snapshot,
                              render2::FrameProvider* videoFrame,
                              render2::FrameProvider* htmlFrame);

} // namespace pvf::mcp2
