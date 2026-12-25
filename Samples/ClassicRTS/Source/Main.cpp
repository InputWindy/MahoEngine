// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <cstdio>

namespace
{
class FClassicRTSApp final : public Maho::FEngineBase
{
    bool OnParseCommandLine(int Argc, const char* const*) override
    {
        HasArguments = Argc > 1;
        return true;
    }

    int OnRun() override
    {
        // Never report a successful match or frame run for an unsupported invocation.
        if (HasArguments)
        {
            std::fputs("ClassicRTS: unsupported arguments. Gameplay is unavailable.\n", stderr);
            return 2;
        }
        std::puts("ClassicRTS: file format baseline. Gameplay is unavailable.");
        return 0;
    }

    bool HasArguments = false;
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FClassicRTSApp)
