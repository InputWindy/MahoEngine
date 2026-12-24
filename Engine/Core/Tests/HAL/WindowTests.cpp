#include <Core/Base/Platform.h>
#include <Core/HAL/Window.h>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <thread>

using namespace Maho::HAL;
using namespace std::chrono_literals;

#define EXPECT(test) do { if (!(test)) { \
    std::fprintf(stderr, "Window test failed at %d: %s (%s)\n", __LINE__, #test, ec.message().c_str()); \
    return 1; } } while (false)

int main()
{
    std::error_code ec;
    FWindowSystem windows;
    FWindowEvent event;
    EXPECT(!windows.IsOpen() && !windows.Poll(event));
    EXPECT(!windows.Pump(0ms, ec) && ec == std::errc::bad_file_descriptor);
    EXPECT(!windows.Wake(ec) && ec == std::errc::bad_file_descriptor);
#if MAHO_PLATFORM_LINUX
    const auto* display = std::getenv("DISPLAY");
    if (!display || !*display)
    {
        EXPECT(!windows.Open(ec) && ec == std::errc::no_such_device);
        EXPECT(!windows.Open(ec) && ec == std::errc::no_such_device);
        std::puts("No DISPLAY. Verified explicit native failure only.");
        return 0;
    }
#endif
    EXPECT(windows.Open(ec) && !ec);
    std::vector<FDisplayInfo> displays;
    EXPECT(windows.GetDisplays(displays, ec) && !ec && !displays.empty());
    for (const auto& display : displays)
        EXPECT(display.Bounds.Width > 0 && display.Bounds.Height > 0 && display.Scale > 0);
    FWindowSystem other;
    EXPECT(!other.Open(ec) && ec == std::errc::device_or_resource_busy);
    EXPECT(!windows.Pump(-1ms, ec) && ec == std::errc::invalid_argument);
    EXPECT(!windows.Create({"bad", -1, 320, true, false}, ec) && ec == std::errc::invalid_argument);
    FWindowDesc desc{"Maho \xe4\xb8\xad\xf0\x9f\x9a\x80", 480, 300, true, false};
    auto first = windows.Create(desc, ec);
    EXPECT(first && !ec);
    EXPECT(windows.SetPosition(first, displays.front().Bounds.X + 30, displays.front().Bounds.Y + 30, ec));
    EXPECT(windows.SetVisible(first, false, ec));
    EXPECT(!windows.SetFullscreen(0, true, ec) && ec == std::errc::invalid_argument);
    FTextInputState edit;
    EXPECT(!windows.SetTextInput(first, &edit, ec) && ec == std::errc::invalid_argument);
    edit.Session = 1;
    edit.Text = u"\U0001F680";
    edit.SelectionEnd = 1;
    EXPECT(!windows.SetTextInput(first, &edit, ec) && ec == std::errc::invalid_argument);
    edit.SelectionEnd = 2;
    edit.MarkedStart = 1;
    edit.MarkedEnd = 2;
    EXPECT(!windows.SetTextInput(first, &edit, ec) && ec == std::errc::invalid_argument);
    edit.MarkedStart = edit.MarkedEnd = -1;
    edit.Text = {u'x', 0xd800};
    EXPECT(!windows.SetTextInput(first, &edit, ec) && ec == std::errc::invalid_argument);
    desc.Resizable = false;
    const auto second = windows.Create(desc, ec);
    EXPECT(second && second != first && !ec);
    FWindowMetrics size;
    EXPECT(windows.GetMetrics(first, size, ec) && size.Width == desc.Width && size.Height == desc.Height);
    EXPECT(size.PixelWidth > 0 && size.PixelHeight > 0 && size.Scale > 0);
    EXPECT(!windows.SetTitle(first, std::string_view("x\0y", 3), ec) && ec == std::errc::invalid_argument);
    EXPECT(!windows.SetTitle(first, "\xed\xa0\x80", ec) && ec == std::errc::invalid_argument);
    EXPECT(!windows.SetTitle(first, "\xf0\x80\x80\x80", ec) && ec == std::errc::invalid_argument);
    EXPECT(!windows.SetTitle(first, "\xe2\xa0", ec) && ec == std::errc::invalid_argument);
    EXPECT(windows.SetTitle(first, desc.Title, ec) && !ec);
    EXPECT(!windows.SetSize(first, 0, 1, ec) && ec == std::errc::invalid_argument);
    EXPECT(windows.SetSize(first, 530, 340, ec) && !ec);
    EXPECT(windows.SetCursorOptions(first, {}, ec));
    EXPECT(!windows.WithWindow(first, {}, ec) && ec == std::errc::invalid_argument);
    bool borrowed = false;
    EXPECT(windows.WithWindow(first, [&](const FNativeWindow& handle) {
        std::error_code inner;
        borrowed = handle.Window && handle.Generation == size.Generation &&
                   !windows.Destroy(first, inner) && inner == std::errc::operation_in_progress;
    }, ec) && borrowed && !ec);
    EXPECT(windows.Pump(0ms, ec));
    EXPECT(windows.GetMetrics(first, size, ec) && size.Width == 530 && size.Height == 340);
    bool seenFirst = false, seenSecond = false;
    while (windows.Poll(event))
    {
        if (event.Type != EWindowEvent::Created) continue;
        seenFirst |= event.Window == first;
        seenSecond |= event.Window == second;
    }
    EXPECT(seenFirst && seenSecond);
    EXPECT(windows.Destroy(first, ec));
    EXPECT(!windows.GetMetrics(first, size, ec) && ec);
    EXPECT(!windows.WithWindow(first, [](auto&) {}, ec) && ec);
    EXPECT(!windows.Destroy(first, ec) && ec);
    EXPECT(windows.GetMetrics(second, size, ec) && size.Width == desc.Width);
    EXPECT(windows.Destroy(second, ec));
    EXPECT(windows.Pump(0ms, ec));
    seenFirst = seenSecond = false;
    while (windows.Poll(event))
    {
        if (event.Type != EWindowEvent::Destroyed) continue;
        seenFirst |= event.Window == first;
        seenSecond |= event.Window == second;
    }
    EXPECT(seenFirst && seenSecond);

    const auto start = std::chrono::steady_clock::now();
    auto wake = std::async(std::launch::async, [&] {
        std::error_code result;
        const bool rejected = !windows.Pump(0ms, result) && result == std::errc::operation_not_permitted;
        std::this_thread::sleep_for(30ms);
        return windows.Wake(result) && !result && rejected;
    });
    EXPECT(windows.Pump(4s, ec) && !ec);
    EXPECT(wake.get() && std::chrono::steady_clock::now() - start < 3s);
    windows.Close();
    windows.Close();
    EXPECT(!windows.IsOpen() && other.Open(ec));
    EXPECT(!other.Destroy(first, ec));
    EXPECT(other.Create(desc, ec) > second);
    // Destructor must close a remaining live window without an explicit Destroy.
    std::puts("HAL native window tests passed");
    return 0;
}
