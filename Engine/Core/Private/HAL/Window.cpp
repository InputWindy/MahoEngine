#include "WindowInternal.h"
#include <Core/Diagnostics/Fatal.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <thread>
#include <utility>

namespace Maho::HAL
{
namespace
{
std::atomic_flag InUse = ATOMIC_FLAG_INIT;
FWindowId NextId = 0; // serialized by InUse, never recycle a stale desktop ID

bool ValidSize(int width, int height)
{
    return width > 0 && height > 0 && width <= 32767 && height <= 32767;
}

bool ValidEditor(const FTextInputState& state)
{
    const auto& text = state.Text;
    if (!state.Session || text.size() > INT_MAX || state.Caret.Width < 0 || state.Caret.Height < 0 ||
        state.Keyboard > EKeyboardType::Multiline || state.Keyboard < EKeyboardType::Normal)
        return false;
    auto low = [](char16_t c) { return c >= 0xdc00 && c <= 0xdfff; };
    auto boundary = [&](int i) {
        return i >= 0 && (static_cast<std::size_t>(i) == text.size() ||
               (static_cast<std::size_t>(i) < text.size() && !low(text[i])));
    };
    if (!boundary(state.SelectionStart) || !boundary(state.SelectionEnd) ||
        state.SelectionStart > state.SelectionEnd)
        return false;
    if ((state.MarkedStart != -1 || state.MarkedEnd != -1) &&
        (!boundary(state.MarkedStart) || !boundary(state.MarkedEnd) || state.MarkedStart > state.MarkedEnd))
        return false;
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        if (low(text[i])) return false;
        if (text[i] >= 0xd800 && text[i] <= 0xdbff && (++i == text.size() || !low(text[i])))
            return false;
    }
    return true;
}

bool ValidTitle(std::string_view text)
{
    if (text.size() > INT_MAX)
        return false;
    while (!text.empty())
    {
        const unsigned char first = text.front();
        text.remove_prefix(1);
        if (!first)
            return false;
        if (first < 0x80)
            continue;
        if (first < 0xc2 || first > 0xf4)
            return false;
        const unsigned count = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
        if (text.size() < count)
            return false;
        char32_t value = first & (0x3f >> count);
        for (unsigned i = 0; i < count; ++i)
        {
            const unsigned char next = text[i];
            if ((next & 0xc0) != 0x80)
                return false;
            value = (value << 6) | (next & 0x3f);
        }
        if ((count == 2 && value < 0x800) || (count == 3 && value < 0x10000) ||
            (value >= 0xd800 && value <= 0xdfff) || value > 0x10ffff)
            return false;
        text.remove_prefix(count);
    }
    return true;
}

template<class F>
bool Try(std::error_code& ec, F&& action) noexcept
{
    ec.clear();
    try
    {
        if (action())
        {
            ec.clear();
            return true;
        }
        return ec ? false : Detail::Fail(ec, std::errc::io_error);
    }
    catch (const std::bad_alloc&) { return Detail::Fail(ec, std::errc::not_enough_memory); }
    catch (const std::system_error& e) { ec = e.code(); return false; }
    catch (...) { return Detail::Fail(ec, std::errc::io_error); }
}
} // namespace

struct FWindowSystem::FImpl
{
    const std::thread::id Owner = std::this_thread::get_id();
    bool Busy = false;
    Detail::FWindowEvents Events;
    std::unique_ptr<Detail::FWindowDriver> Driver;

    template<class F>
    static bool Call(FImpl* self, std::error_code& ec, F&& action)
    {
        if (!self)
            return Detail::Fail(ec, std::errc::bad_file_descriptor);
        if (self->Owner != std::this_thread::get_id())
            return Detail::Fail(ec, std::errc::operation_not_permitted);
        if (self->Busy)
            return Detail::Fail(ec, std::errc::operation_in_progress);
        self->Busy = true;
        const bool ok = Try(ec, [&] { return action(*self->Driver); });
        self->Busy = false;
        return ok;
    }
};

FWindowSystem::~FWindowSystem() { Close(); }

bool FWindowSystem::Open(std::error_code& ec)
{
    if (Impl || InUse.test_and_set())
        return Detail::Fail(ec, std::errc::device_or_resource_busy);
    const bool ok = Try(ec, [&] {
        auto impl = std::make_unique<FImpl>();
        impl->Driver = Detail::OpenWindowDriver(impl->Events, ec);
        if (!impl->Driver)
            return false;
        Impl = impl.release();
        return true;
    });
    if (!ok)
        InUse.clear();
    return ok;
}

bool FWindowSystem::RequestSurfaceStop() noexcept
{
    return !Impl || Impl->Events.Surfaces.Stop();
}

void FWindowSystem::Close() noexcept
{
    if (!Impl)
        return;
    if (Impl->Owner != std::this_thread::get_id() || Impl->Busy)
        ReportFatal("FWindowSystem must close outside native dispatch on its owner thread");
    if (!RequestSurfaceStop())
        ReportFatal("Window surfaces must be returned before closing the event source");
    delete std::exchange(Impl, nullptr);
    InUse.clear();
}

FWindowId FWindowSystem::Create(const FWindowDesc& desc, std::error_code& ec)
{
    FWindowId id = 0;
    const bool ok = FImpl::Call(Impl, ec, [&](auto& driver) {
        if (!ValidSize(desc.Width, desc.Height) || !ValidTitle(desc.Title))
            return Detail::Fail(ec, std::errc::invalid_argument);
        if (NextId == UINT64_MAX)
            return Detail::Fail(ec, std::errc::value_too_large);
        id = ++NextId;
        return driver.Create(id, desc, ec);
    });
    return ok ? id : 0;
}

bool FWindowSystem::Destroy(FWindowId id, std::error_code& ec)
{
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        if (!id) return Detail::Fail(ec, std::errc::invalid_argument);
#if !MAHO_PLATFORM_ANDROID && !MAHO_PLATFORM_IOS
        if (!Impl->Events.Surfaces.Retire(id))
            return Detail::Fail(ec, std::errc::operation_in_progress);
#endif
        if (!driver.Destroy(id, ec)) return false;
        Impl->Events.Surfaces.Lost(id);
        return true;
    });
}

bool FWindowSystem::SetTitle(FWindowId id, std::string_view title, std::error_code& ec)
{
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        return id && ValidTitle(title) ? driver.SetTitle(id, title, ec)
                                      : Detail::Fail(ec, std::errc::invalid_argument);
    });
}

bool FWindowSystem::SetSize(FWindowId id, int width, int height, std::error_code& ec)
{
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        return id && ValidSize(width, height) ? driver.SetSize(id, width, height, ec)
                                               : Detail::Fail(ec, std::errc::invalid_argument);
    });
}

bool FWindowSystem::SetCursorOptions(FWindowId id, FCursorOptions options, std::error_code& ec)
{
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        return id ? driver.SetCursorOptions(id, options, ec) : Detail::Fail(ec, std::errc::invalid_argument);
    });
}

bool FWindowSystem::GetDisplays(std::vector<FDisplayInfo>& out, std::error_code& ec)
{
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        std::vector<FDisplayInfo> current;
        if (!driver.GetDisplays(current, ec)) return false;
        out.swap(current);
        return true;
    });
}

bool FWindowSystem::SetPosition(FWindowId id, int x, int y, std::error_code& ec)
{
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        return id ? driver.SetPosition(id, x, y, ec) : Detail::Fail(ec, std::errc::invalid_argument);
    });
}

bool FWindowSystem::SetVisible(FWindowId id, bool visible, std::error_code& ec)
{
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        return id ? driver.SetVisible(id, visible, ec) : Detail::Fail(ec, std::errc::invalid_argument);
    });
}

bool FWindowSystem::SetFullscreen(FWindowId id, bool fullscreen, std::error_code& ec)
{
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        return id ? driver.SetFullscreen(id, fullscreen, ec) : Detail::Fail(ec, std::errc::invalid_argument);
    });
}

bool FWindowSystem::SetTextInput(FWindowId id, const FTextInputState* state, std::error_code& ec)
{
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        return id && (!state || ValidEditor(*state)) ? driver.SetTextInput(id, state, ec)
                                                     : Detail::Fail(ec, std::errc::invalid_argument);
    });
}

bool FWindowSystem::GetMetrics(FWindowId id, FWindowMetrics& out, std::error_code& ec)
{
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        return id ? driver.GetMetrics(id, out, ec) : Detail::Fail(ec, std::errc::invalid_argument);
    });
}

bool FWindowSystem::AcquireSurface(FWindowId id, FWindowSurface& out, std::error_code& ec)
{
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        if (!id) return Detail::Fail(ec, std::errc::invalid_argument);
        if (out) return Detail::Fail(ec, std::errc::device_or_resource_busy);
        return driver.AcquireSurface(id, out, ec);
    });
}

bool FWindowSystem::WithWindow(FWindowId id, const FWindowVisitor& visitor, std::error_code& ec)
{
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        return id && visitor ? driver.WithWindow(id, visitor, ec) : Detail::Fail(ec, std::errc::invalid_argument);
    });
}

bool FWindowSystem::Pump(std::chrono::milliseconds timeout, std::error_code& ec)
{
    using namespace std::chrono;
    return FImpl::Call(Impl, ec, [&](auto& driver) {
        if (timeout < milliseconds::zero())
            return Detail::Fail(ec, std::errc::invalid_argument);
        return driver.Pump(Impl->Events.Pending() ? milliseconds::zero() :
                           std::min(timeout, milliseconds(INT_MAX)), ec);
    });
}

bool FWindowSystem::Wake(std::error_code& ec) noexcept
{
    ec.clear();
    return Impl ? Impl->Driver->Wake(ec) : Detail::Fail(ec, std::errc::bad_file_descriptor);
}

bool FWindowSystem::Poll(FWindowEvent& out) noexcept
{
    return Impl && Impl->Events.Poll(out);
}
} // namespace Maho::HAL
