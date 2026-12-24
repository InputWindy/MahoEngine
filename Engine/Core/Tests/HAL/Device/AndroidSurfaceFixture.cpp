#include <Core/HAL/Window.h>
#include <android/native_window.h>
#include <algorithm>

// Test-only producer. Android gives an undrawn surface an empty touch region.
// Exercise the short borrow, without adding a renderer to the engine.
bool PostTestFrame(const Maho::HAL::FNativeWindow& native) noexcept
{
    auto* surface = static_cast<ANativeWindow*>(native.Window);
    ANativeWindow_Buffer buffer{};
    if (ANativeWindow_lock(surface, &buffer, nullptr) != 0)
        return false;
    for (int y = 0; y < buffer.height; ++y)
    {
        const auto offset = static_cast<std::size_t>(y) * buffer.stride;
        if (buffer.format == AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM ||
            buffer.format == AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM)
            std::fill_n(static_cast<std::uint32_t*>(buffer.bits) + offset, buffer.width, 0xff665134u);
        else if (buffer.format == AHARDWAREBUFFER_FORMAT_R5G6B5_UNORM)
            std::fill_n(static_cast<std::uint16_t*>(buffer.bits) + offset, buffer.width, 0x32acu);
    }
    return ANativeWindow_unlockAndPost(surface) == 0;
}
