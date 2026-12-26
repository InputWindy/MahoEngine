// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <RHI/IRHI.h>
#include <Runtime/EngineBase.h>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace
{
using namespace Maho;
#define CHECK_GPU(X) do { if (!(X)) { std::printf("RHI failure check %d %s\n", __LINE__, #X); return 1; } } while (false)

class FRHIFailureTests final : public FEngineBase
{
    int OnRun() override
    {
        // CTest sets this value once, before launching the process.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable: 4996)
#endif
        const char* Mode = std::getenv("MAHO_TEST_RHI_FAILURE");
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
        CHECK_GPU(Mode);
        const std::string_view Point(Mode);
        auto Device = GetRHI();
        CHECK_GPU(Device);
        FRHIInitDesc Bad{};
        Bad.ParallelWorkerSlots = 4097;
        CHECK_GPU(!Device->Initialize(std::move(Bad)));
        CHECK_GPU(Device->Initialize({}));
        CHECK_GPU(Device->BeginFrameSlot(0));
        if (Point == "Partial")
        {
            if (!Device->GetCapabilities().bTimelineSemaphore) { return 77; }
            std::array<FRHISubmitBatch, 2> Batches{};
            auto* First = Device->AcquireCommandList(0, 0);
            CHECK_GPU(First);
            First->Begin();
            First->End();
            const auto Handle = First->GetHandle();
            Batches[0].CommandLists = {&Handle, 1};
            Batches[1].Queue = ERHIQueueType::AsyncCompute;
            CHECK_GPU(!Device->SubmitGraphBatches(0, Batches, {}));
            CHECK_GPU(!Device->IsSlotComplete(0));
            CHECK_GPU(Device->GetCurrentFrameEpoch() == 0);
        }
        else if (Point == "Submit")
        {
            CHECK_GPU(!Device->SubmitFrameAndPresent(0, {}, {}));
            CHECK_GPU(Device->GetCurrentFrameEpoch() == 0);
        }
        else
        {
            CHECK_GPU(Device->SubmitFrameAndPresent(0, {}, {}));
            CHECK_GPU(Device->GetCurrentFrameEpoch() == 1);
            if (Point == "Fence") { CHECK_GPU(!Device->BeginFrameSlot(0)); }
            else { CHECK_GPU(Point == "Idle" && !Device->WaitIdle()); }
            CHECK_GPU(!Device->IsSlotComplete(0));
        }
        CHECK_GPU(Device->GetDeviceFault() == ((Point == "Fence" || Point == "Submit")
            ? ERHIDeviceFault::DeviceLost : ERHIDeviceFault::ExecutionFailed));
        CHECK_GPU(!Device->BeginFrameSlot(0) && !Device->AcquireCommandList(0, 0));
        CHECK_GPU(!Device->WaitIdle() && !Device->SubmitFrameAndPresent(0, {}, {}));
        CHECK_GPU(Device->GetCompletedFrameEpoch() == 0 && Device->GetValidationErrorCount() == 0);
        Device->ShutdownDevice();
        CHECK_GPU(!Device->IsInitialized() && Device->Initialize({}));
        CHECK_GPU(Device->GetDeviceFault() == ERHIDeviceFault::None && Device->BeginFrameSlot(0));
        CHECK_GPU(Device->SubmitFrameAndPresent(0, {}, {}) && Device->WaitIdle());
        CHECK_GPU(Device->GetCompletedFrameEpoch() == 1 && Device->GetValidationErrorCount() == 0);
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FRHIFailureTests)
