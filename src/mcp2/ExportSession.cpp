#include "mcp2/ExportSession.h"

#include <mutex>
#include <utility>

namespace pvf::mcp2 {

namespace {

std::mutex& providerMutex()
{
    static std::mutex mutex;
    return mutex;
}

render2::FrameProvider& videoSlot()
{
    static render2::FrameProvider provider;
    return provider;
}

render2::FrameProvider& htmlSlot()
{
    static render2::FrameProvider provider;
    return provider;
}

} // namespace

void setExportFrameProviders(const render2::FrameProvider& videoFrame,
                             const render2::FrameProvider& htmlFrame)
{
    std::lock_guard<std::mutex> lock(providerMutex());
    videoSlot() = videoFrame;
    htmlSlot() = htmlFrame;
}

render2::FrameProvider exportVideoFrameProvider()
{
    std::lock_guard<std::mutex> lock(providerMutex());
    return videoSlot();
}

render2::FrameProvider exportHtmlFrameProvider()
{
    std::lock_guard<std::mutex> lock(providerMutex());
    return htmlSlot();
}

} // namespace pvf::mcp2