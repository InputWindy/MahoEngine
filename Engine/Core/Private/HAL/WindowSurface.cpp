#include "WindowSurface.h"
#include <algorithm>
#include <climits>

namespace Maho::HAL
{
FWindowSurface::~FWindowSurface() { Reset(); }
FWindowSurface::FWindowSurface(FWindowSurface&& other) noexcept = default;

FWindowSurface& FWindowSurface::operator=(FWindowSurface&& other) noexcept
{
    if (this != &other)
    {
        Reset();
        Control = std::move(other.Control);
    }
    return *this;
}

void FWindowSurface::Reset() noexcept
{
    if (auto target = std::move(Control))
    {
        std::lock_guard lock(target->Mutex);
        target->Native = {};
        target->Held = false;
        target->Changed.notify_all();
    }
}

FWindowSurfaceState FWindowSurface::GetState() const noexcept
{
    if (!Control) return {};
    std::lock_guard lock(Control->Mutex);
    return Control->State;
}

bool FWindowSurface::TryGetNative(FNativeWindow& out) const noexcept
{
    out = {};
    if (!Control) return false;
    std::lock_guard lock(Control->Mutex);
    if (!Control->State.CanPresent()) return false;
    out = Control->Native;
    return true;
}

bool FWindowSurface::WaitForChange(std::uint64_t revision, std::chrono::milliseconds timeout) const noexcept
{
    if (!Control || timeout.count() < 0) return false;
    std::unique_lock lock(Control->Mutex);
    return Control->Changed.wait_for(lock, std::min(timeout, std::chrono::milliseconds(INT_MAX)), [&] {
        return Control->State.Revoking || Control->State.Revision != revision;
    });
}
} // namespace Maho::HAL
