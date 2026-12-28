// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <RHI/IRHI.h>
#include <RDG/IRDG.h>
#include <Runtime/EngineBase.h>
#include <Window/IWindow.h>
#include <chrono>
#include <thread>
#include <vector>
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
        const bool GraphFault = std::getenv("MAHO_TEST_RDG_FAULT") != nullptr;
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
        if (Point == "Present" || Point == "AttachSyncException" || Point == "AttachWatchException")
        {
            auto Window = GetWindow();
            CHECK_GPU(Window);
            std::error_code Error;
            FWindowDesc Desc{};
            Desc.Title = "RHI present fault";
            Desc.Width = 240;
            Desc.Height = 160;
            Desc.bVisible = true;
            const auto Id = Window->CreateWindow(Desc, Error);
            if (!Id) return 77; // No display in a headless test environment.
            FRHIInitDesc Init{};
            CHECK_GPU(Window->AcquireSurface(Id, Init.Surface, Error));
            std::vector<HAL::FWindowEvent> Events;
            const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!Init.Surface.GetState().CanPresent())
            {
                CHECK_GPU(Window->PollEvents(Events, Error) && std::chrono::steady_clock::now() < Deadline);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            CHECK_GPU(Device->Initialize(std::move(Init)) && Device->BeginFrameSlot(0));
            if (Point != "Present")
            {
                CHECK_GPU(Device->DetachSurface() == ERHISurfaceStatus::Detached);
                HAL::FWindowSurface Candidate;
                CHECK_GPU(Window->AcquireSurface(Id, Candidate, Error));
                CHECK_GPU(!Device->AttachSurface(std::move(Candidate)) && !Candidate);
                CHECK_GPU(Device->GetSwapchainInfo().Surface == ERHISurfaceStatus::Detached);
                CHECK_GPU(!Device->GetSwapchainExtent().Width && !Device->AcquireSwapchainTexture(0).IsValid());
                CHECK_GPU(Window->DestroyWindow(Id, Error) && !Error);

                // Rollback must leave the same device and watcher reusable.
                const auto Retry = Window->CreateWindow(Desc, Error);
                CHECK_GPU(Retry && Window->AcquireSurface(Retry, Candidate, Error));
                CHECK_GPU(Device->AttachSurface(std::move(Candidate)) && Device->HasPresentationSurface());
                CHECK_GPU(Device->DetachSurface() == ERHISurfaceStatus::Detached);
                CHECK_GPU(Window->DestroyWindow(Retry, Error) && !Error);
                CHECK_GPU(Device->BeginFrameSlot(0) && Device->SubmitBatches(0, {}) && Device->WaitIdle());
                Device->ShutdownDevice();
                CHECK_GPU(!Device->IsInitialized() && !Device->GetCounters().ValidationErrors);
                return 0;
            }
            const auto Image = Device->AcquireSwapchainTexture(0);
            auto* Cmd = Device->AcquireCommandList(0, 0);
            CHECK_GPU(Cmd && Image.IsValid());
            Cmd->Begin();
            Cmd->TransitionTexture(Image, ERHITextureState::Undefined, ERHITextureState::ColorAttachment);
            Cmd->TransitionTexture(Image, ERHITextureState::ColorAttachment, ERHITextureState::Present);
            const auto Recording = Cmd->End();
            CHECK_GPU(Recording.Executable);
            FRHISubmitBatch Batch{ERHIQueueType::Graphics, {&Recording.Handle, 1}};
            Batch.Present = {ERHIPresentMode::Direct, Image};
            Batch.bExportPoint = Device->GetCapabilities().bSupportsAsyncComputeBatches;
            FRHIQueuePoint Output{};
            const auto Failed = Device->SubmitBatches(0, {&Batch, 1}, {&Output, 1});
            CHECK_GPU(!Failed && Failed.Status == ERHISubmitStatus::PresentationFailed);
            CHECK_GPU(Failed.Presentation == ERHIPresentationResult::Failed && !Output.IsValid());
            CHECK_GPU(Failed.Frame.IsValid() && Failed.Frame.Epoch == 1 && Device->GetCurrentFrameEpoch() == 1);
            CHECK_GPU(Device->GetDeviceFault() == ERHIDeviceFault::ExecutionFailed);
            CHECK_GPU(!Device->BeginFrameSlot(0) && !Device->SubmitBatches(0, {}));
            Device->ShutdownDevice();
            CHECK_GPU(!Device->IsInitialized() && !Device->GetCounters().ValidationErrors);
            CHECK_GPU(Window->DestroyWindow(Id, Error));
            return 0;
        }
        if (Point == "TextureException")
        {
            CHECK_GPU(Device->Initialize({}));
            FRHITextureDesc Desc{16, 16, 3, ERHIFormat::D24_UNorm_S8_UInt,
                ERHITextureUsage::DepthStencilAttachment | ERHITextureUsage::Sampled};
            CHECK_GPU(!Device->CreateTexture(Desc).IsValid());
            FRHIResourceInspectStats Stats{};
            Device->GetResourceInspectStats(Stats);
            CHECK_GPU(!Stats.LiveTextureCount && !Stats.TextureCreates && !Stats.TextureDestroys);
            const auto Retry = Device->CreateTexture(Desc);
            CHECK_GPU(Retry.IsValid());
            Device->DestroyTexture(Retry);
            CHECK_GPU(Device->WaitIdle());
            Device->ShutdownDevice();
            CHECK_GPU(!Device->IsInitialized() && !Device->GetCounters().ValidationErrors);
            return 0;
        }
        if (Point == "InitResources" || Point == "InitException")
        {
            CHECK_GPU(!Device->Initialize({}));
            CHECK_GPU(!Device->IsInitialized() && Device->GetSwapchainInfo().Surface == ERHISurfaceStatus::Unsupported);
            CHECK_GPU(!Device->GetFramesInFlight() && !Device->GetParallelWorkerSlots() && !Device->IsSlotComplete(0));
            CHECK_GPU(Device->GetCounters().ValidationErrors == 0);
            CHECK_GPU(Device->Initialize({}) && Device->BeginFrameSlot(0));
            CHECK_GPU(Device->SubmitBatches(0, {}) && Device->WaitIdle());
            // Exercise device teardown with live objects and a retired heap.
            const FRHIBufferDesc Desc{256, ERHIBufferUsage::TransferSrc, ERHIMemoryUsage::GpuOnly};
            CHECK_GPU(Device->CreateBuffer(Desc).IsValid());
            CHECK_GPU(Device->CreateTexture({16, 16, 4}).IsValid());
            const auto Req = Device->GetBufferMemoryRequirements(Desc);
            if (Req.SizeBytes && Req.HeapClass != ERHIHeapClass::Standalone)
            {
                const auto Heap = Device->CreateAliasingHeap(Req);
                CHECK_GPU(Heap.IsValid() && Device->CreateAliasedBuffer(Heap, 0, Desc).IsValid());
                Device->DestroyAliasingHeap(Heap);
            }
            Device->ShutdownDevice();
            CHECK_GPU(!Device->IsInitialized() && !Device->GetCounters().ValidationErrors);
            CHECK_GPU(!Device->GetFramesInFlight() && !Device->GetParallelWorkerSlots() && !Device->IsSlotComplete(0));
            return 0;
        }
        if (GraphFault)
        {
            FRHIInitDesc Init{};
            Init.FramesInFlight = 2;
            Init.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
            CHECK_GPU(Device->Initialize(std::move(Init)));
            if (!Device->GetCapabilities().bSupportsAsyncComputeBatches)
            {
                Device->ShutdownDevice();
                return 77;
            }
            auto RDG = GetRDGService();
            CHECK_GPU(RDG && RDG->Initialize(WorkerPool()));
            auto& Tasks = TaskSystem();
            (void)Tasks.Advance(1);
            FRDGBuilder First(*RDG), Stale(*RDG);
            for (const auto Flags : {ERDGPassFlags::None, ERDGPassFlags::AsyncCompute})
            {
                CHECK_GPU(First.AddPass("Fault", [](IRDGPassBuilder&) -> FRDGExecuteFn
                {
                    return [](const FRDGPassContext&) {};
                }, Flags | ERDGPassFlags::NeverCull));
            }
            const auto Ticket = First.SubmissionTicket();
            const auto Issued = First.Execute(Tasks);
            CHECK_GPU(Issued);
            Tasks.Wait(Issued.Task);
            CHECK_GPU(Ticket.GetStatus() == ERDGSubmitStatus::Failed
                && Ticket.GetFailure().Stage == ERDGFailureStage::Submission
                && Ticket.GetSubmitResult().Status == ERHISubmitStatus::Partial);
            CHECK_GPU(!RDG->WaitForSubmissions());
            // Draining clears the diagnostic, never the uncertainty about GPU accesses.
            CHECK_GPU(!Stale.Execute(Tasks) && !FRDGBuilder(*RDG));
            RDG->Shutdown();
            Device->ShutdownDevice();
            CHECK_GPU(Device->Initialize({.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount()}));
            CHECK_GPU(RDG->Initialize(WorkerPool()));
            FRDGBuilder Next(*RDG);
            CHECK_GPU(Next && Next.Execute(Tasks) && RDG->WaitForSubmissions());
            RDG->Shutdown();
            Device->ShutdownDevice();
            return 0;
        }
        if (Point == "UploadBuffer")
        {
            FRHIInitDesc Init{};
            Init.FramesInFlight = 1;
            Init.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
            CHECK_GPU(Device->Initialize(std::move(Init)));
            auto RDG = GetRDGService();
            CHECK_GPU(RDG && RDG->Initialize(WorkerPool()));
            const FRHIBufferDesc Desc{4, ERHIBufferUsage::TransferSrc, ERHIMemoryUsage::CpuToGpu, "Host"};
            auto& Tasks = TaskSystem();
            CHECK_GPU(Tasks.Advance(1).Frame == 1);
            for (unsigned Frame = 1; Frame <= 3; ++Frame)
            {
                FRDGBuilder Graph(*RDG);
                CHECK_GPU(Graph);
                const auto Src = Graph.CreateTransientBuffer(Desc, std::as_bytes(std::span(&Frame, 1)));
                CHECK_GPU(Src.IsValid());
                // The first pass is pruned. The injected error must hit frame 2.
                CHECK_GPU(Graph.AddPass("Read", [Src](IRDGPassBuilder& P) -> FRDGExecuteFn
                {
                    if (!P.ReadBuffer(Src, ERHIBufferState::TransferSrc)) return {};
                    return [](const FRDGPassContext&) {};
                }, Frame == 1 ? ERDGPassFlags::None : ERDGPassFlags::NeverCull));
                const auto Execution = Graph.Execute(Tasks);
                CHECK_GPU(Execution && Execution.Task.IsValid() && Execution.Slot == 0);
                Tasks.Wait(Execution.Task);
                CHECK_GPU(RDG->WaitForSubmissions() == (Frame != 2));
                CHECK_GPU(Execution.GetStatus() == (Frame == 2 ? ERDGSubmitStatus::Failed : ERDGSubmitStatus::Accepted));
                CHECK_GPU(Execution.GetSubmitResult().Status == (Frame == 2
                    ? ERHISubmitStatus::NotSubmitted : ERHISubmitStatus::Accepted));
                CHECK_GPU(Execution.GetFailure().Stage == (Frame == 2 ? ERDGFailureStage::Upload : ERDGFailureStage::None));
                CHECK_GPU(Device->GetCurrentFrameEpoch() == (Frame == 3 ? 2u : 1u));
            }
            RDG->Shutdown();
            CHECK_GPU(Device->GetDeviceFault() == ERHIDeviceFault::None && !Device->GetCounters().ValidationErrors);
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
            const auto FirstResult = First->End();
            const auto Handle = FirstResult.Handle;
            Batches[0].CommandLists = {&Handle, 1};
            Batches[1].Queue = ERHIQueueType::AsyncCompute;
            std::array<FRHIQueuePoint, 2> Points{};
            Batches[0].bExportPoint = true;
            const auto Partial = Device->SubmitBatches(0, Batches, Points);
            CHECK_GPU(!Partial && Partial.Status == ERHISubmitStatus::Partial);
            CHECK_GPU(!Partial.Frame.IsValid() && !Points[0].IsValid());
            CHECK_GPU(!Device->IsSlotComplete(0));
            CHECK_GPU(Device->GetCurrentFrameEpoch() == 0);
        }
        else if (Point == "Submit")
        {
            const auto Failed = Device->SubmitBatches(0, {});
            CHECK_GPU(!Failed && Failed.Status == ERHISubmitStatus::Failed && !Failed.Frame.IsValid());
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
        CHECK_GPU(Device->GetCompletedFrameEpoch() == 0 && Device->GetCounters().ValidationErrors == 0);
        Device->ShutdownDevice();
        CHECK_GPU(!Device->IsInitialized() && Device->Initialize({}));
        CHECK_GPU(Device->GetDeviceFault() == ERHIDeviceFault::None && Device->BeginFrameSlot(0));
        CHECK_GPU(Device->SubmitBatches(0, {}) && Device->WaitIdle());
        CHECK_GPU(Device->GetCompletedFrameEpoch() == 1 && Device->GetCounters().ValidationErrors == 0);
        return 0;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FRHIFailureTests)
