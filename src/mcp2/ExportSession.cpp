#include "mcp2/ExportSession.h"

#include <mutex>
#include <utility>

namespace pvf::mcp2 {

namespace {

struct ProviderSet
{
    // Editor path: the project copy the providers decode against.
    model::Project snapshot;
    bool replacesProject = false;
    render2::FrameProvider video;
    render2::FrameProvider html;
};

std::mutex& providerMutex()
{
    static std::mutex mutex;
    return mutex;
}

ProviderSet& providerSlot()
{
    static ProviderSet providers;
    return providers;
}

ExportFrameProviderInstaller& installerSlot()
{
    static ExportFrameProviderInstaller installer;
    return installer;
}

ExportFinishedCallback& finishedSlot()
{
    static ExportFinishedCallback callback;
    return callback;
}

// EditorSession that currently owns the installer/finished slots.  A project
// switch builds the next session before the old window closes, so cleanup has
// to know whether the slots still belong to it.  Guarded by providerMutex().
const void*& ownerSlot()
{
    static const void* owner = nullptr;
    return owner;
}

// Drops an editor's registration when a standalone caller takes the slots
// over.  The editor's lambdas capture its `this` and, once it is no longer the
// owner, it cannot clear them itself, so leaving either callback or its
// installed snapshot behind would hand a later export a dangling session.
// Caller must hold providerMutex().
void takeSlotsFromEditor()
{
    if (!ownerSlot())
        return;
    ownerSlot() = nullptr;
    installerSlot() = ExportFrameProviderInstaller();
    finishedSlot() = ExportFinishedCallback();
    if (providerSlot().replacesProject)
        providerSlot() = ProviderSet();
}

} // namespace

void setInstalledExport(const model::Project& project,
                        const render2::FrameProvider& videoFrame,
                        const render2::FrameProvider& htmlFrame)
{
    std::lock_guard<std::mutex> lock(providerMutex());
    providerSlot() = ProviderSet{project, true, videoFrame, htmlFrame};
}

void clearInstalledExport()
{
    std::lock_guard<std::mutex> lock(providerMutex());
    if (providerSlot().replacesProject)
        providerSlot() = ProviderSet();
}

void resetExportFrameProviders()
{
    std::lock_guard<std::mutex> lock(providerMutex());
    providerSlot() = ProviderSet();
}

void setExportFrameProviders(const render2::FrameProvider& videoFrame,
                             const render2::FrameProvider& htmlFrame)
{
    std::lock_guard<std::mutex> lock(providerMutex());
    providerSlot() = ProviderSet{model::Project(), false, videoFrame, htmlFrame};
}

bool takeExportFrameProviders(model::Project* snapshot,
                              render2::FrameProvider* videoFrame,
                              render2::FrameProvider* htmlFrame)
{
    std::lock_guard<std::mutex> lock(providerMutex());
    const ProviderSet& providers = providerSlot();
    if (!providers.video && !providers.html)
        return false;
    if (providers.replacesProject)
        *snapshot = providers.snapshot;
    *videoFrame = providers.video;
    *htmlFrame = providers.html;
    return true;
}

void setExportFrameProviderInstaller(ExportFrameProviderInstaller installer)
{
    std::lock_guard<std::mutex> lock(providerMutex());
    takeSlotsFromEditor();
    installerSlot() = std::move(installer);
}

ExportFrameProviderInstaller exportFrameProviderInstaller()
{
    std::lock_guard<std::mutex> lock(providerMutex());
    return installerSlot();
}

void setExportFinishedCallback(ExportFinishedCallback callback)
{
    std::lock_guard<std::mutex> lock(providerMutex());
    takeSlotsFromEditor();
    finishedSlot() = std::move(callback);
}

ExportFinishedCallback exportFinishedCallback()
{
    std::lock_guard<std::mutex> lock(providerMutex());
    return finishedSlot();
}

void notifyExportFinished()
{
    ExportFinishedCallback callback;
    {
        std::lock_guard<std::mutex> lock(providerMutex());
        callback = finishedSlot();
    }
    // Run outside the lock: the editor releases its frame source here, whose
    // destructor finishes decoders/Chrome and must not re-enter this mutex.
    if (callback)
        callback();
}

void registerExportSlots(const void* owner,
                         ExportFrameProviderInstaller installer,
                         ExportFinishedCallback finished)
{
    std::lock_guard<std::mutex> lock(providerMutex());
    // Taking over from another editor drops that project's installed snapshot:
    // it decodes the previous project's assets and must never be consumed by an
    // export started for this one.  A re-registration by the same owner keeps
    // the snapshot it just installed.
    if (ownerSlot() != owner && providerSlot().replacesProject)
        providerSlot() = ProviderSet();
    ownerSlot() = owner;
    installerSlot() = std::move(installer);
    finishedSlot() = std::move(finished);
}

bool releaseExportSlotsIfOwner(const void* owner)
{
    std::lock_guard<std::mutex> lock(providerMutex());
    // A null owner never owns anything: unregistered sessions/standalone
    // tests must not be able to clear an editor's slots.
    if (!owner || ownerSlot() != owner)
        return false;
    installerSlot() = ExportFrameProviderInstaller();
    finishedSlot() = ExportFinishedCallback();
    // Same scope as clearInstalledExport(): only the editor's snapshot goes,
    // providers installed by a standalone server/test stay in place.
    if (providerSlot().replacesProject)
        providerSlot() = ProviderSet();
    ownerSlot() = nullptr;
    return true;
}

} // namespace pvf::mcp2
