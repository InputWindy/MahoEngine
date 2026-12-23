#pragma once

// Include in the host's Main.cpp only, never in Maho.h or a precompiled header.
#include <Core/Base/Platform.h>
extern int MahoMain(int argc, char* argv[]);

#if MAHO_PLATFORM_WINDOWS
#  include <Runtime/Platform/WindowsEntryPoint.h>
#elif MAHO_PLATFORM_LINUX
#  include <Runtime/Platform/LinuxEntryPoint.h>
#elif MAHO_PLATFORM_ANDROID
#  include <Runtime/Platform/AndroidEntryPoint.h>
#elif MAHO_PLATFORM_IOS
#  include <Runtime/Platform/IOSLifecycle.h>
#endif
// Apple host sources are attached to the application by CMake.
