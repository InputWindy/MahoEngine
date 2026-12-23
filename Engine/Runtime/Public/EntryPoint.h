#pragma once

#include <Core/Base/Platform.h>
#include <Runtime/EngineBase.h>

#if MAHO_PLATFORM_ANDROID
#  include <Runtime/Platform/AndroidEntryPoint.h>
#elif MAHO_PLATFORM_IOS
#  include <Runtime/Platform/IOSLifecycle.h>
#endif

// Bind exactly one engine at global scope per application. Each invocation owns its instance.
#define MAHO_IMPLEMENT_ENGINE(EngineType)                                     \
    int Maho::Detail::RunEngine(int argc, const char* const* argv)             \
    {                                                                         \
        EngineType engine;                                                    \
        ::Maho::FEngineBase& base = engine;                                   \
        return base.Execute(argc, argv);                                      \
    }
