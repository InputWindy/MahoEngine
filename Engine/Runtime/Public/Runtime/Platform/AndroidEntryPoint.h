#pragma once

#include <Runtime/Platform/AndroidLifecycle.h>
#include <android/asset_manager.h>

namespace Maho
{
// Borrowed from NativeActivity, valid only on the application entry thread during this invocation.
[[nodiscard]] AAssetManager* GetAndroidAssetManager() noexcept;
}
