#pragma once

#include <Runtime/Platform/AndroidLifecycle.h>
#include <android/asset_manager.h>

namespace Maho
{
// Borrowed from NativeActivity, valid on the entry thread during MahoMain only.
[[nodiscard]] AAssetManager* GetAndroidAssetManager() noexcept;
}
