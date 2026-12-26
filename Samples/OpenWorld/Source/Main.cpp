// Copyright (c) 2026 Maho Engine contributors.
#include "OpenWorldGameplay.h"
#include "OpenWorldRenderer.h"

#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <cstdio>
#include <utility>

namespace
{
using namespace Maho;
using namespace Maho::OpenWorld;

class FOpenWorldEngine final : public FEngineBase
{
    // Reverse destruction order also covers exceptions during startup.
    FOpenWorldGameplay Gameplay;
    FOpenWorldRenderer Renderer;

    bool OnParseCommandLine(int Argc, const char* const*) override
    {
        if (Argc <= 1) return true;
        std::fputs("OpenWorld accepts no arguments.\n", stderr);
        return false;
    }

    bool OnStartup() override
    {
        FGameplayFrameworkDesc World;
        World.WorldName = "OpenWorld";
        if (!Gameplay.Initialize(World))
        {
            std::fputs("OpenWorld gameplay initialization failed\n", stderr);
            return false;
        }

        FRenderFrameworkDesc Desc;
        Desc.DebugName = "OpenWorld";
        if (!Renderer.Initialize(WorkerPool(), std::move(Desc)))
        {
            const auto Reason = Renderer.GetLastError();
            std::fprintf(stderr, "OpenWorld GPUDriven initialization failed (%.*s)\n",
                static_cast<int>(Reason.size()), Reason.data());
            Gameplay.Shutdown();
            return false;
        }
        return true;
    }

    int OnRun() override
    {
        auto& Tasks = TaskSystem();
        Tasks.Advance(1);
        FGameplayFrameParams Step;
        Step.FrameNumber = Tasks.Frame();
        Step.Tasks = &Tasks;
        Step.bWaitTasksAtFrameEnd = false;
        if (Gameplay.Tick(Step) != EGameplayTickResult::Success) return 1;

        const auto Graph = Renderer.RenderFrame(Tasks);
        // This one-shot template checks its last submission before exiting.
        if (!Graph || !Renderer.WaitForSubmissions() || Graph.GetStatus() != ERDGSubmitStatus::Accepted)
        {
            std::fputs("OpenWorld GPUDriven graph submission failed\n", stderr);
            return 1;
        }
        std::puts("OpenWorld Space3D + GPUDriven ready");
        return 0;
    }

    void OnShutdown() override
    {
        Renderer.Shutdown();
        Gameplay.Shutdown();
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FOpenWorldEngine)
