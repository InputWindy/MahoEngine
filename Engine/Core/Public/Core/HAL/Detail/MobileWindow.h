#pragma once

// Entry-point wiring only. Not an application or plugin interface.
#include <Core/Base/Platform.h>
#include <memory>

#if MAHO_PLATFORM_ANDROID
struct ANativeActivity;
struct ANativeWindow;
struct AInputEvent;
struct AConfiguration;

namespace Maho::HAL::Detail
{
struct FAndroidWindowSource;
std::shared_ptr<FAndroidWindowSource> MakeAndroidWindowSource(ANativeActivity* activity) noexcept;
void BindAndroidWindowSource(FAndroidWindowSource* source) noexcept;
void UpdateAndroidWindow(FAndroidWindowSource* source, ANativeWindow* window, bool focused,
                         AConfiguration* configuration, bool replace = false,
                         bool background = false, bool active = true) noexcept;
bool ForwardAndroidInput(FAndroidWindowSource* source, const AInputEvent* event) noexcept;
void StopAndroidWindow(FAndroidWindowSource* source) noexcept;
}
#elif MAHO_PLATFORM_IOS
namespace Maho::HAL::Detail
{
void BindIOSWindowSource(bool bound) noexcept;
bool IOSPrefersPointerLocked() noexcept;
void UpdateIOSWindow(void* window, bool focused, bool background) noexcept;
void ForwardIOSInput(void* window, void* event) noexcept;
void StopIOSWindow() noexcept;
}
#endif
