#include <EntryPoint.h>
#include <Core/HAL/Paths.h>
#include <android/log.h>
#include <android/native_window.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace
{
using namespace Maho::Android;
constexpr char Tag[] = "MahoLifecycle";

const char* Name(EEventType type)
{
    switch (type)
    {
    case EEventType::Start: return "Start";
    case EEventType::Resume: return "Resume";
    case EEventType::Pause: return "Pause";
    case EEventType::Stop: return "Stop";
    case EEventType::WindowCreated: return "WindowCreated";
    case EEventType::WindowDestroyed: return "WindowDestroyed";
    case EEventType::WindowResized: return "WindowResized";
    case EEventType::RedrawNeeded: return "RedrawNeeded";
    case EEventType::FocusGained: return "FocusGained";
    case EEventType::FocusLost: return "FocusLost";
    case EEventType::ConfigurationChanged: return "ConfigurationChanged";
    case EEventType::LowMemory: return "LowMemory";
    case EEventType::SaveState: return "SaveState";
    case EEventType::ExitRequested: return "ExitRequested";
    case EEventType::Destroy: return "Destroy";
    case EEventType::Resync: return "Resync";
    }
    return "Unknown";
}

// Post one solid frame per creation/redraw, never retain a native window.
void DrawFrame()
{
    bool posted = false;
    const bool borrowed = WithWindow([&](ANativeWindow* window) {
        ANativeWindow_Buffer buffer{};
        if (ANativeWindow_lock(window, &buffer, nullptr) != 0)
            return;
        for (int y = 0; y < buffer.height; ++y)
        {
            const auto row = static_cast<std::size_t>(y) * buffer.stride;
            if (buffer.format == AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM ||
                buffer.format == AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM)
                std::fill_n(static_cast<std::uint32_t*>(buffer.bits) + row, buffer.width, 0xff795124u);
            else if (buffer.format == AHARDWAREBUFFER_FORMAT_R5G6B5_UNORM)
                std::fill_n(static_cast<std::uint16_t*>(buffer.bits) + row, buffer.width, 0x228fu);
        }
        posted = ANativeWindow_unlockAndPost(window) == 0;
    });
    __android_log_print(ANDROID_LOG_INFO, Tag, "WINDOW borrowed=%d posted=%d", borrowed, posted);
}
} // namespace

class FAndroidLifecycleTest final : public Maho::FEngineBase
{
    std::string ApplicationId;

    bool OnParseCommandLine(int argc, const char* const* argv) override
    {
        if (argc != 1)
            return false;
        ApplicationId = argv[0];
        return true;
    }

    int OnRun() override;
};

MAHO_IMPLEMENT_ENGINE(FAndroidLifecycleTest)

int FAndroidLifecycleTest::OnRun()
{
    using namespace Maho::Android;
    using namespace std::chrono_literals;
    constexpr std::byte Version{1};
    const auto restored = GetRestoredState();
    const bool valid = restored.size() == 2 && restored.front() == Version;
    const unsigned count = valid ? (std::to_integer<unsigned>(restored[1]) + 1) % 256 : 1;
    const bool assets = Maho::GetAndroidAssetManager() != nullptr;
    __android_log_print(ANDROID_LOG_INFO, Tag, "ENTER restored=%d count=%u assets=%d", valid, count, assets);
    if (!assets || (!restored.empty() && !valid))
        return 1;
    const std::array snapshot{Version, static_cast<std::byte>(count)};
    if (!SetSavedState(snapshot))
        return 2;

    // Android Data is files/<application id>/Data. The adb marker lives in files/.
    std::error_code ec;
    const auto data = Maho::HAL::GetApplicationDirectory(Maho::HAL::EApplicationDirectory::Data, ApplicationId, ec);
    if (ec)
        return 3;
    const auto marker = data.parent_path().parent_path() / "exit.request";
    for (;;)
    {
        FEvent event{};
        if (WaitEvent(event, 250ms))
        {
            const auto& state = event.State;
            __android_log_print(ANDROID_LOG_INFO, Tag,
                "%s started=%d resumed=%d focused=%d window=%d generation=%llu exit=%d destroyed=%d",
                Name(event.Type), state.Started, state.Resumed, state.Focused, state.HasWindow,
                static_cast<unsigned long long>(state.WindowGeneration), state.ExitRequested, state.Destroyed);
            if (event.Type == EEventType::WindowCreated || event.Type == EEventType::RedrawNeeded)
                DrawFrame();
        }
        if (IsExitRequested())
            break;
        if (std::filesystem::remove(marker, ec))
        {
            __android_log_print(ANDROID_LOG_INFO, Tag, "REQUEST_EXIT");
            RequestExit();
        }
    }
    const auto final = GetState();
    __android_log_print(ANDROID_LOG_INFO, Tag, "LEAVE exit=%d destroyed=%d", final.ExitRequested, final.Destroyed);
    return 0;
}
