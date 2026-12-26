// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <RHI/IRHI.h>
#include <RDG/IRDG.h>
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
        if (Point == "UploadBuffer")
        {
            FRHIInitDesc Init{};
            Init.FramesInFlight = 1;
            Init.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
            CHECK_GPU(Device->Initialize(std::move(Init)));
            auto Graph = GetRDGService();
            CHECK_GPU(Graph && Graph->Initialize(WorkerPool()));
            const FRHIBufferDesc Desc{4, ERHIBufferUsage::TransferSrc, ERHIMemoryUsage::CpuToGpu, "Host"};
            for (unsigned Frame = 1; Frame <= 3; ++Frame)
            {
                (void)TaskSystem().Advance(Frame);
                auto Scope = Graph->BeginFrame(TaskSystem());
                CHECK_GPU(Scope);
                const auto Src = Scope->CreateTransientBuffer(Desc, std::as_bytes(std::span(&Frame, 1)));
                CHECK_GPU(Src.IsValid());
                // The first pass is pruned. The injected error must hit frame 2.
                CHECK_GPU(Scope->AddPass("Read", [Src](IRDGPassBuilder& P) -> FRDGExecuteFn
                {
                    if (!P.ReadBuffer(Src, ERHIBufferState::TransferSrc)) return {};
                    return [](const FRDGPassContext&) {};
                }, Frame == 1 ? ERDGPassFlags::None : ERDGPassFlags::NeverCull));
                CHECK_GPU(Scope.Submit());
                CHECK_GPU(Graph->WaitForSubmissions() == (Frame != 2));
                CHECK_GPU(Graph->LastSubmitSucceeded() == (Frame != 2));
                CHECK_GPU(Device->GetCurrentFrameEpoch() == (Frame == 3 ? 2u : 1u));
            }
            Graph->Shutdown();
            CHECK_GPU(Device->GetDeviceFault() == ERHIDeviceFault::None && !Device->GetValidationErrorCount());
            Device->ShutdownDevice();
            return 0;
        }
        CHECK_GPU(Device->Initialize({}));
        CHECK_GPU(Device->BeginFrameSlot(0));
        if (Point == "Partial")
        {
            if (!Device->GetCapabilities().bSupportsAsyncComputeBatches) { return 77; }
            std::array<FRHISubmitBatch, 2> Batches{};
            auto* First = Device->AcquireCommandList(0, 0);
            CHECK_GPU(First);
            First->Begin();
            First->End();
            const auto Handle = First->GetHandle();
            Batches[0].CommandLists = {&Handle, 1};
            Batches[1].Queue = ERHIQueueType::AsyncCompute;
            CHECK_GPU(!Device->SubmitBatches(0, Batches));
            CHECK_GPU(!Device->IsSlotComplete(0));
            CHECK_GPU(Device->GetCurrentFrameEpoch() == 0);
        }
        else if (Point == "Submit")
        {
            CHECK_GPU(!Device->SubmitBatches(0, {}));
            CHECK_GPU(Device->GetCurrentFrameEpoch() == 0);
        }
        else
        {
            CHECK_GPU(Device->SubmitBatches(0, {}));
            CHECK_GPU(Device->GetCurrentFrameEpoch() == 1);
            if (Point == "Fence") { CHECK_GPU(!Device->BeginFrameSlot(0)); }
            else { CHECK_GPU(Point == "Idle" && !Device->WaitIdle()); }
            CHECK_GPU(!Device->IsSlotComplete(0));
        }
        CHECK_GPU(Device->GetDeviceFault() == ((Point == "Fence" || Point == "Submit")
            ? ERHIDeviceFault::DeviceLost : ERHIDeviceFault::ExecutionFailed));
        CHECK_GPU(!Device->BeginFrameSlot(0) && !Device->AcquireCommandList(0, 0));
        CHECK_GPU(!Device->WaitIdle() && !Device->SubmitBatches(0, {}));
        CHECK_GPU(Device->GetCompletedFrameEpoch() == 0 && Device->GetValidationErrorCount() == 0);
        Device->ShutdownDevice();
        CHECK_GPU(!Device->IsInitialized() && Device->Initialize({}));
        CHECK_GPU(Device->GetDeviceFault() == ERHIDeviceFault::None && Device->BeginFrameSlot(0));
        CHECK_GPU(Device->SubmitBatches(0, {}) && Device->WaitIdle());
        CHECK_GPU(Device->GetCompletedFrameEpoch() == 1 && Device->GetValidationErrorCount() == 0);
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FRHIFailureTests)
