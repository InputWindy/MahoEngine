// Copyright (c) 2026 Maho Engine contributors.
// Headless IRHI contract probes. No render graph, shader compiler or native API.
#include <EntryPoint.h>
#include <Config/IConfig.h>
#include <RHI/IRHI.h>
#include <Runtime/EngineBase.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <span>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using FTimer = std::chrono::steady_clock;
#define REQUIRE(Expr) do { if (!(Expr)) { std::fprintf(stderr, "RHI lifetime %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

constexpr std::size_t KSlots = 3;
constexpr FRHIBufferDesc KBuffer{256, ERHIBufferUsage::TransferSrc | ERHIBufferUsage::TransferDst,
                                ERHIMemoryUsage::GpuOnly, "Lifetime"};

FRHIResourceInspectStats Snapshot(IRHI& R)
{
    FRHIResourceInspectStats Stats{};
    R.GetResourceInspectStats(Stats);
    return Stats;
}

std::size_t Backlog(const FRHIResourceInspectStats& S)
{
    return S.DeferredDestroyPending + S.DeferredDestroyQuarantine;
}

bool Initialize(IRHI& R)
{
    FRHIInitDesc Init{};
    Init.FramesInFlight = KSlots;
    Init.ParallelWorkerSlots = 2;
    return R.Initialize(std::move(Init));
}

bool SubmitGraphics(IRHI& R, std::size_t Slot, std::span<const FRHICommandListHandle> Lists)
{
    const std::array Batches{FRHISubmitBatch{ERHIQueueType::Graphics, Lists}};
    return R.SubmitBatches(Slot, Batches);
}

struct FProbes
{
    int Failures = 0;

    void Expect(bool Ok, const char* Label)
    {
        std::printf("probe=%s result=%s\n", Label, Ok ? "pass" : "FAIL");
        std::fflush(stdout);
        if (!Ok) { ++Failures; }
    }

    bool CheckAdmission(IRHI& R)
    {
        REQUIRE(!R.AcquireCommandList(0, 0) && !R.SubmitBatches(0, {}));
        Expect(!R.AcquireCommandList(0, 0, ERHIQueueType::AsyncCompute), "unopened-worker");
        REQUIRE(!R.BeginFrameSlot(KSlots) && !R.IsSlotComplete(KSlots));
        REQUIRE(R.BeginFrameSlot(0));
        REQUIRE(!R.AcquireCommandList(0, 2));
        auto* Compute = R.AcquireCommandList(0, 0, ERHIQueueType::AsyncCompute);
        REQUIRE((Compute != nullptr) == R.GetCapabilities().bSupportsAsyncComputeBatches);
        if (Compute)
        {
            Compute->Begin();
            Compute->End();
            REQUIRE(Compute->IsExecutable() && !R.DiscardAsyncComputeCommandList(Compute->GetHandle()));
        }
        auto* Cmd = R.AcquireCommandList(0, 0);
        REQUIRE(Cmd);
        Cmd->Begin();
        Cmd->End();
        const auto H = Cmd->GetHandle();
        REQUIRE(!R.DiscardAsyncComputeCommandList(H));
        const std::array Duplicate{H, H};
        REQUIRE(!SubmitGraphics(R, 0, Duplicate));
        REQUIRE(Cmd->IsExecutable() && R.GetCurrentFrameEpoch() == 0);
        REQUIRE(SubmitGraphics(R, 0, {&H, 1}));
        const bool ClosedGraphics = R.AcquireCommandList(0, 0) != nullptr;
        const bool ClosedCompute = R.AcquireCommandList(0, 0, ERHIQueueType::AsyncCompute) != nullptr;
        std::printf("closed frame graphicsAcquired=%d computeAcquired=%d\n", ClosedGraphics, ClosedCompute);
        Expect(!ClosedGraphics && !ClosedCompute, "closed-frame");
        REQUIRE(R.BeginFrameSlot(0));
        auto* Fresh = R.AcquireCommandList(0, 0);
        REQUIRE(Fresh);
        Fresh->Begin();
        Fresh->End();
        REQUIRE(!SubmitGraphics(R, 0, {&H, 1}));
        const auto NewH = Fresh->GetHandle();
        REQUIRE(NewH != H && SubmitGraphics(R, 0, {&NewH, 1}));
        return R.WaitIdle();
    }

    bool CheckRecordedLifetime(IRHI& R)
    {
        // Probe lifetime while recording, but discard the list before submission.
        // Never send a native command that could reference a retired resource.
        REQUIRE(R.BeginFrameSlot(0));
        const auto Original = R.CreateBuffer(KBuffer);
        REQUIRE(Original.IsValid());
        auto* Cmd = R.AcquireCommandList(0, 0);
        REQUIRE(Cmd);
        Cmd->Begin();
        Cmd->FillBuffer(Original, 0, KBuffer.SizeBytes, 17);
        REQUIRE(R.BeginFrameSlot(1));
        R.DestroyBuffer(Original);
        Cmd->End();
        const auto AfterDestroy = Snapshot(R);
        const auto Replacement = R.CreateBuffer(KBuffer);
        REQUIRE(Replacement.IsValid() && Replacement != Original);
        REQUIRE(R.BeginFrameSlot(1));
        const auto Once = Snapshot(R);
        REQUIRE(R.BeginFrameSlot(1));
        const auto Twice = Snapshot(R);
        std::printf("recorded pending=%zu once=%zu twice=%zu executable=%d sameIndex=%d\n",
            Backlog(AfterDestroy), Backlog(Once), Backlog(Twice), Cmd->IsExecutable(),
            Original.Index == Replacement.Index);
        Expect(!Cmd->IsExecutable() || Backlog(Twice) > 0, "recorded-resource-retained-or-invalidated");
        REQUIRE(R.BeginFrameSlot(0));
        auto* Stale = R.AcquireCommandList(0, 0);
        REQUIRE(Stale);
        Stale->Begin();
        Stale->FillBuffer(Original, 0, 4, 1);
        Stale->End();
        REQUIRE(!Stale->IsExecutable() && Stale->GetRecordingError() != ERHIRecordingError::None);
        const auto Bad = Stale->GetHandle();
        REQUIRE(!SubmitGraphics(R, 0, {&Bad, 1}));
        R.DestroyBuffer(Original);
        REQUIRE(Snapshot(R).LiveBufferCount == 1);
        R.DestroyBuffer(Replacement);
        return R.BeginFrameSlot(0) && R.BeginFrameSlot(0);
    }

    bool CheckLateSubmit(IRHI& R)
    {
        REQUIRE(R.BeginFrameSlot(0) && !Backlog(Snapshot(R)));
        const auto Src = R.CreateBuffer(KBuffer);
        const auto Dst = R.CreateBuffer(KBuffer);
        auto* Cmd = R.AcquireCommandList(0, 0);
        REQUIRE(Cmd && Src.IsValid() && Dst.IsValid());
        Cmd->Begin();
        Cmd->FillBuffer(Src, 0, KBuffer.SizeBytes, 0xaabbccddu);
        Cmd->BufferBarrier(Src, ERHIBufferState::TransferDst, ERHIBufferState::TransferSrc);
        Cmd->CopyBuffer(Src, Dst, KBuffer.SizeBytes);
        Cmd->BufferBarrier(Dst, ERHIBufferState::TransferDst, ERHIBufferState::TransferSrc);
        Cmd->End();
        REQUIRE(Cmd->IsExecutable() && R.BeginFrameSlot(1));
        const auto Handle = Cmd->GetHandle();
        R.DestroyBuffer(Src);
        REQUIRE(R.BeginFrameSlot(1) && R.BeginFrameSlot(1));
        // Never submit if the guard reports that the recorded resource was reclaimed.
        REQUIRE(R.WaitIdle() && Backlog(Snapshot(R)) == 1);
        REQUIRE(SubmitGraphics(R, 0, {&Handle, 1}) && R.WaitIdle());
        REQUIRE(!Backlog(Snapshot(R)));
        std::array<std::uint32_t, 64> Words{};
        REQUIRE(R.ReadbackBuffer(Dst, std::as_writable_bytes(std::span(Words))));
        R.DestroyBuffer(Dst);
        REQUIRE(std::all_of(Words.begin(), Words.end(), [](auto V) { return V == 0xaabbccddu; }));
        std::printf("lateSubmit readbackWords=%zu idlePending=%zu\n", Words.size(), Backlog(Snapshot(R)));
        return true;
    }

    bool CheckBindings(IRHI& R)
    {
        // Self-contained fixture from #version 450, layout(local_size_x=1) in; void main(){}
        // glslc -fshader-stage=compute -mfmt=c -Os. No shader compiler plugin or graph.
        static constexpr std::uint32_t Shader[] = {
            0x07230203,0x00010000,0x000d000b,0x0000000a,0x00000000,0x00020011,0x00000001,0x0006000b,
            0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
            0x0005000f,0x00000005,0x00000004,0x6e69616d,0x00000000,0x00060010,0x00000004,0x00000011,
            0x00000001,0x00000001,0x00000001,0x00040047,0x00000009,0x0000000b,0x00000019,0x00020013,
            0x00000002,0x00030021,0x00000003,0x00000002,0x00040015,0x00000006,0x00000020,0x00000000,
            0x00040017,0x00000007,0x00000006,0x00000003,0x0004002b,0x00000006,0x00000008,0x00000001,
            0x0006002c,0x00000007,0x00000009,0x00000008,0x00000008,0x00000008,0x00050036,0x00000002,
            0x00000004,0x00000000,0x00000003,0x000200f8,0x00000005,0x000100fd,0x00010038
        };
        FRHIComputePipelineDesc Desc{};
        Desc.ComputeShader = FRHIShaderBytecode::FromSpirV(Shader);
        Desc.UniformBindingCount = Desc.SampledTextureBindingCount = 1;
        Desc.StorageBufferBindingCount = Desc.StorageImageBindingCount = 1;
        FRHITextureDesc Image{};
        Image.Usage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Storage | ERHITextureUsage::Sampled;
        auto Placed = KBuffer;
        Placed.Usage = ERHIBufferUsage::Uniform | ERHIBufferUsage::Storage;
        const auto Req = R.GetBufferMemoryRequirements(Placed);
        const auto TexReq = R.GetTextureMemoryRequirements(Image);
        REQUIRE(Req.SizeBytes && TexReq.SizeBytes);
        for (const bool Fail : {false, true})
        {
            const auto Pso = R.CreateComputePipeline(Desc);
            const auto Heap = R.CreateAliasingHeap(Req);
            const auto ImageHeap = R.CreateAliasingHeap(TexReq);
            const auto Buffer = R.CreateAliasedBuffer(Heap, 0, Placed);
            const auto Texture = R.CreateAliasedTexture(ImageHeap, 0, Image);
            REQUIRE(Pso.IsValid() && Buffer.IsValid() && Texture.IsValid());
            auto* Cmd = R.AcquireAsyncComputeCommandList();
            REQUIRE(Cmd);
            Cmd->Begin();
            Cmd->BindComputePipeline(Pso);
            Cmd->BindUniformBuffer(0, Buffer);
            Cmd->BindStorageBuffer(0, Buffer);
            Cmd->BindSampledTexture(0, Texture);
            Cmd->BindStorageTexture(0, Texture);
            REQUIRE(Cmd->GetRecordingError() == ERHIRecordingError::None);
            // Exercise pending bindings without dispatching work that reads uninitialized data.
            if (Fail) { Cmd->BindStorageBuffer(KMaxStorageBufferBindings, Buffer); }
            Cmd->End();
            REQUIRE(Cmd->IsExecutable() == !Fail);
            if (!Fail)
            {
                std::uint64_t Epoch = 0;
                REQUIRE(R.SubmitAsyncCompute(Cmd->GetHandle(), Epoch));
            }
            R.DestroyAliasingHeap(Heap);
            R.DestroyAliasingHeap(ImageHeap);
            R.DestroyTexture(Texture);
            R.DestroyBuffer(Buffer);
            R.DestroyComputePipeline(Pso);
            REQUIRE(R.WaitIdle());
            std::printf("pendingBindings failedRecording=%d idlePending=%zu\n", Fail, Backlog(Snapshot(R)));
            REQUIRE(!Backlog(Snapshot(R)));
        }
        return true;
    }

    bool CheckFrameRing(IRHI& R)
    {
        constexpr unsigned Frames = 192;
        constexpr unsigned PerFrame = 16;
        const auto First = R.GetCurrentFrameEpoch();
        const auto Uploads = R.GetBlockingUploadCount();
        const auto Reads = R.GetReadbackCount();
        std::size_t HighWater = 0;
        std::size_t Reuses = 0;
        std::size_t InFlight = 0;
        FRHIBufferHandle Previous{};
        const auto Start = FTimer::now();
        for (unsigned I = 0; I < Frames; ++I)
        {
            const auto Slot = I % KSlots;
            REQUIRE(R.BeginFrameSlot(Slot));
            auto* Cmd = R.AcquireCommandList(Slot, I % 2);
            REQUIRE(Cmd);
            Cmd->Begin();
            std::array<FRHIBufferHandle, PerFrame> Buffers;
            for (auto& B : Buffers)
            {
                B = R.CreateBuffer(KBuffer);
                REQUIRE(B.IsValid() && B != Previous);
                if (B.Index == Previous.Index && Previous.IsValid()) { ++Reuses; }
                Cmd->FillBuffer(B, 0, KBuffer.SizeBytes, I + 1);
            }
            Cmd->BufferBarrier(Buffers.front(), ERHIBufferState::TransferDst, ERHIBufferState::TransferSrc);
            Cmd->End();
            REQUIRE(Cmd->IsExecutable());
            const auto Handle = Cmd->GetHandle();
            REQUIRE(SubmitGraphics(R, Slot, {&Handle, 1}));
            REQUIRE(R.GetCurrentFrameEpoch() == First + I + 1);
            InFlight += !R.IsSlotComplete((Slot + KSlots - 1) % KSlots);
            if (I % 32 == 0)
            {
                std::array<std::uint32_t, 64> Words{};
                REQUIRE(R.ReadbackBuffer(Buffers.front(), std::as_writable_bytes(std::span(Words))));
                REQUIRE(std::all_of(Words.begin(), Words.end(), [I](auto V) { return V == I + 1; }));
            }
            for (const auto B : Buffers) { R.DestroyBuffer(B); }
            Previous = Buffers.back();
            const auto Stats = Snapshot(R);
            REQUIRE(!Stats.LiveBufferCount);
            HighWater = std::max(HighWater, Backlog(Stats));
        }
        REQUIRE(R.WaitIdle());
        const auto Idle = Snapshot(R);
        for (unsigned I = 0; I < 2 * KSlots; ++I) { REQUIRE(R.BeginFrameSlot(I % KSlots)); }
        std::printf("frames=%u buffers=%u reused=%zu crossSlotOutstanding=%zu pendingPeak=%zu idlePending=%zu "
                    "drained=%zu blockingUploads=%llu readbacks=%llu elapsedMs=%.3f\n",
            Frames, Frames * PerFrame, Reuses, InFlight, HighWater, Backlog(Idle), Backlog(Snapshot(R)),
            static_cast<unsigned long long>(R.GetBlockingUploadCount() - Uploads),
            static_cast<unsigned long long>(R.GetReadbackCount() - Reads),
            std::chrono::duration<double, std::milli>(FTimer::now() - Start).count());
        REQUIRE(R.GetCompletedFrameEpoch() == First + Frames && !Backlog(Idle));
        REQUIRE(R.GetBlockingUploadCount() == Uploads && !Backlog(Snapshot(R)));
        return true;
    }

    bool CheckAsyncOnlyProgress(IRHI& R)
    {
        // A synchronous graphics transfer guarantees that the earlier graphics fence
        // has passed. From here on, drive only the standalone compute completion API.
        REQUIRE(R.BeginFrameSlot(0));
        const auto Marker = R.CreateBuffer(KBuffer);
        auto* Cmd = R.AcquireCommandList(0, 0);
        REQUIRE(Marker.IsValid() && Cmd);
        Cmd->Begin();
        Cmd->FillBuffer(Marker, 0, KBuffer.SizeBytes, 39);
        Cmd->BufferBarrier(Marker, ERHIBufferState::TransferDst, ERHIBufferState::TransferSrc);
        Cmd->End();
        const auto Frame = Cmd->GetHandle();
        REQUIRE(SubmitGraphics(R, 0, {&Frame, 1}));
        std::array<std::uint32_t, 64> Words{};
        REQUIRE(R.ReadbackBuffer(Marker, std::as_writable_bytes(std::span(Words))) && Words[0] == 39);
        R.DestroyBuffer(Marker);
        for (unsigned I = 0; I < 32; ++I)
        {
            auto* Standalone = R.AcquireAsyncComputeCommandList();
            const auto Work = R.CreateBuffer(KBuffer);
            REQUIRE(Standalone && Work.IsValid());
            Standalone->Begin();
            Standalone->FillBuffer(Work, 0, KBuffer.SizeBytes, I);
            Standalone->End();
            std::uint64_t Epoch = 0;
            REQUIRE(R.SubmitAsyncCompute(Standalone->GetHandle(), Epoch));
            R.DestroyBuffer(Work);
            const auto Deadline = FTimer::now() + std::chrono::seconds(5);
            while (!R.IsAsyncComputeComplete(Epoch))
            {
                REQUIRE(R.GetDeviceFault() == ERHIDeviceFault::None && FTimer::now() < Deadline);
            }
            REQUIRE(!Backlog(Snapshot(R)));
        }
        std::printf("asyncOnly rounds=32 pending=%zu\n", Backlog(Snapshot(R)));
        return true;
    }

    bool CheckAsyncPool(IRHI& R)
    {
        unsigned Lost = 0;
        unsigned Recycled = 0;
        constexpr int Rounds = 24;
        for (int I = 0; I < Rounds; ++I)
        {
            auto* First = R.AcquireAsyncComputeCommandList();
            auto* Held = R.AcquireAsyncComputeCommandList();
            REQUIRE(First && Held && First != Held);
            First->Begin();
            First->End();
            Held->Begin();
            Held->End();
            const auto A = First->GetHandle();
            const auto B = Held->GetHandle();
            std::uint64_t Epoch = 0;
            REQUIRE(R.SubmitAsyncCompute(A, Epoch) && Epoch > 0);
            REQUIRE(!R.DiscardAsyncComputeCommandList(A));
            REQUIRE(R.WaitIdle() && R.IsAsyncComputeComplete(Epoch));
            REQUIRE(!R.DiscardAsyncComputeCommandList(A));
            auto* Third = R.AcquireAsyncComputeCommandList();
            REQUIRE(Third);
            Third->Begin();
            Third->End();
            const auto C = Third->GetHandle();
            Recycled += C.Index == A.Index;
            REQUIRE(C != A);
            if (!I) { REQUIRE(!R.SubmitAsyncCompute(A, Epoch) && !Epoch); }
            // Use saved value handles, never stale command-list pointers.
            if (!R.SubmitAsyncCompute(B, Epoch))
            {
                REQUIRE(Epoch == 0 && R.GetDeviceFault() == ERHIDeviceFault::None);
                ++Lost;
            }
            REQUIRE(R.SubmitAsyncCompute(C, Epoch) && R.WaitIdle());
        }
        std::printf("standalone rounds=%d heldLost=%u poolReuses=%u\n", Rounds, Lost, Recycled);
        Expect(Lost == 0, "unsubmitted-standalone-preserved");
        return true;
    }

    bool CheckDiscard(IRHI& R)
    {
        REQUIRE(!R.DiscardAsyncComputeCommandList({}) && R.WaitIdle());
        REQUIRE(!Backlog(Snapshot(R)));
        // Destroy while recording and after End. The last pin must be returned
        // by discard itself, before another acquisition can reset the pool.
        for (const bool EndFirst : {false, true})
        {
            const auto B = R.CreateBuffer(KBuffer);
            auto* Cmd = R.AcquireAsyncComputeCommandList();
            REQUIRE(B.IsValid() && Cmd);
            const auto H = Cmd->GetHandle();
            Cmd->Begin();
            Cmd->FillBuffer(B, 0, KBuffer.SizeBytes, 11);
            if (EndFirst)
            {
                Cmd->End();
                REQUIRE(Cmd->IsExecutable());
            }
            R.DestroyBuffer(B);
            REQUIRE(R.WaitIdle() && Backlog(Snapshot(R)) == 1);
            REQUIRE(R.DiscardAsyncComputeCommandList(H));
            REQUIRE(!Backlog(Snapshot(R)) && !R.DiscardAsyncComputeCommandList(H));
            std::uint64_t Epoch = 0;
            REQUIRE(!R.SubmitAsyncCompute(H, Epoch) && !Epoch);
        }

        // A discarded failure must not be returned to the free list a second time
        // when the next acquisition observes the pending failed-recording scan.
        auto* Failed = R.AcquireAsyncComputeCommandList();
        REQUIRE(Failed);
        const auto FailedHandle = Failed->GetHandle();
        Failed->End();
        REQUIRE(!Failed->IsExecutable() && R.DiscardAsyncComputeCommandList(FailedHandle));
        auto* Held = R.AcquireAsyncComputeCommandList();
        REQUIRE(Held);
        Held->Begin();
        Held->End();
        const auto HeldHandle = Held->GetHandle();
        REQUIRE(HeldHandle != FailedHandle && !R.DiscardAsyncComputeCommandList(FailedHandle));

        constexpr unsigned Rounds = 4097;
        FRHICommandListHandle Previous{};
        const auto Start = FTimer::now();
        for (unsigned I = 0; I < Rounds; ++I)
        {
            auto* List = R.AcquireAsyncComputeCommandList();
            REQUIRE(List && List != Held);
            const auto Handle = List->GetHandle();
            REQUIRE(Handle != Previous && !R.DiscardAsyncComputeCommandList(Previous));
            // Alternate between an untouched list, open recording and executable list.
            if (I % 3 != 0) { List->Begin(); }
            if (I % 3 == 2)
            {
                List->End();
                REQUIRE(List->IsExecutable());
            }
            REQUIRE(R.DiscardAsyncComputeCommandList(Handle) && !R.DiscardAsyncComputeCommandList(Handle));
            Previous = Handle;
        }
        std::printf("discard rounds=%u elapsedMs=%.3f\n", Rounds,
            std::chrono::duration<double, std::milli>(FTimer::now() - Start).count());
        std::uint64_t Epoch = 0;
        REQUIRE(R.SubmitAsyncCompute(HeldHandle, Epoch) && Epoch);
        return R.WaitIdle() && !Backlog(Snapshot(R));
    }

    bool CheckFailedPool(IRHI& R)
    {
        // End without Begin must fail before native recording. No malformed list
        // is submitted. A long run of failed attempts should not exhaust the pool.
        constexpr unsigned Limit = 4097;
        unsigned Rejected = 0;
        const auto Start = FTimer::now();
        for (; Rejected < Limit; ++Rejected)
        {
            auto* Cmd = R.AcquireAsyncComputeCommandList();
            if (!Cmd) { break; }
            Cmd->End();
            REQUIRE(!Cmd->IsExecutable() && Cmd->GetRecordingError() == ERHIRecordingError::InvalidState);
        }
        REQUIRE(R.WaitIdle());
        auto* Fresh = R.AcquireAsyncComputeCommandList();
        std::printf("failedRecording attempts=%u afterWaitCanAcquire=%d elapsedMs=%.3f\n",
            Rejected, Fresh != nullptr, std::chrono::duration<double, std::milli>(FTimer::now() - Start).count());
        Expect(Rejected == Limit && Fresh, "failed-standalone-recycled");
        if (Fresh)
        {
            Fresh->Begin();
            Fresh->End();
            std::uint64_t Epoch = 0;
            REQUIRE(R.SubmitAsyncCompute(Fresh->GetHandle(), Epoch) && R.WaitIdle());
        }
        return true;
    }

    bool CheckTextureSupport(IRHI& R, FRHIAliasingHeapHandle Heap)
    {
        const auto Errors = R.GetValidationErrorCount();
        const auto Before = Snapshot(R);
        const auto Reject = [&](const FRHITextureDesc& D)
        {
            REQUIRE(!R.GetTextureMemoryRequirements(D).SizeBytes);
            REQUIRE(!R.CreateTexture(D).IsValid());
            REQUIRE(!R.CreateAliasedTexture(Heap, 0, D).IsValid());
            return true;
        };
        FRHITextureDesc D{};
        D.Dimension = ERHITextureDimension::Texture3D;
        D.Depth = 4;
        REQUIRE(Reject(D)); // No renderable volume slices.
        D.Usage = ERHITextureUsage::Sampled;
        D.Depth = UINT32_MAX;
        REQUIRE(Reject(D));
        D.Depth = 1;
        D.Width = UINT32_MAX;
        REQUIRE(Reject(D));
        D.Dimension = ERHITextureDimension::TextureCube;
        D.Height = UINT32_MAX;
        REQUIRE(Reject(D));
        D.Width = D.Height = 4;
        D.ArrayLayers = 5;
        REQUIRE(Reject(D));
        D.Dimension = ERHITextureDimension::Texture2DArray;
        D.ArrayLayers = UINT32_MAX;
        REQUIRE(Reject(D));
        D = {};
        D.Format = ERHIFormat::BC1_UNorm;
        REQUIRE(Reject(D));
        D.Format = ERHIFormat::D32_SFloat;
        D.Usage = ERHITextureUsage::Storage;
        REQUIRE(Reject(D));
        REQUIRE(Snapshot(R).LiveTextureCount == Before.LiveTextureCount);

        const auto Check = [&](const FRHITextureDesc& Desc, bool Required)
        {
            const bool Supported = R.GetTextureMemoryRequirements(Desc).SizeBytes != 0;
            const auto Texture = R.CreateTexture(Desc);
            if (Texture.IsValid()) { R.DestroyTexture(Texture); }
            REQUIRE(Supported == Texture.IsValid() && (Supported || !Required));
            return true;
        };
        D = {};
        D.Usage = ERHITextureUsage::Sampled;
        D.Width = D.Height = 4;
        D.Dimension = ERHITextureDimension::Texture3D;
        D.Depth = 4;
        REQUIRE(Check(D, true));
        D.Depth = 1;
        D.Dimension = ERHITextureDimension::TextureCube;
        REQUIRE(Check(D, true));
        D.ArrayLayers = 6;
        REQUIRE(Check(D, true));
        D.Dimension = ERHITextureDimension::Texture2DArray;
        REQUIRE(Check(D, true));
        D = {};
        D.Format = ERHIFormat::R8G8B8A8_SRGB;
        D.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::Storage;
        REQUIRE(Check(D, false)); // Combined usage support is device-dependent.
        REQUIRE(R.GetValidationErrorCount() == Errors);
        return true;
    }

    bool CheckBatchPlacement(IRHI& R, FRHIAliasingHeapHandle ImageHeap, FRHIAliasingHeapHandle BufferHeap)
    {
        const auto Before = Snapshot(R);
        const auto AtBaseline = [&]
        {
            const auto S = Snapshot(R);
            return S.LiveTextureCount == Before.LiveTextureCount && S.LiveBufferCount == Before.LiveBufferCount &&
                S.LiveTextureEstBytes == Before.LiveTextureEstBytes && S.LiveBufferBytes == Before.LiveBufferBytes &&
                S.LiveAliasingHeapCount == Before.LiveAliasingHeapCount &&
                S.LiveAliasingHeapBytes == Before.LiveAliasingHeapBytes;
        };
        constexpr std::size_t Count = 8;
        std::array<FRHITexturePlacement, Count> Images{};
        std::array<FRHIBufferPlacement, Count> Data{};
        for (auto& Entry : Data) Entry.Desc = KBuffer;
        const auto Empty = [](const auto& Entry) { return Entry.Handle == decltype(Entry.Handle){}; };
        const auto RolledBack = [&]
        {
            return std::all_of(Images.begin(), Images.end(), Empty) &&
                std::all_of(Data.begin(), Data.end(), Empty) && AtBaseline();
        };

        // A valid prefix followed by an out-of-bounds placement must leave no published handles.
        Images.back().Offset = R.GetTextureMemoryRequirements(Images.back().Desc).SizeBytes;
        REQUIRE(!R.CreateAliasedResources(ImageHeap, Images, {}) && RolledBack());
        Images.back().Offset = 0;
        Data.back().Offset = R.GetBufferMemoryRequirements(KBuffer).SizeBytes;
        REQUIRE(!R.CreateAliasedResources(BufferHeap, {}, Data) && RolledBack());
        Data.back().Offset = 0;
        // The second span is incompatible with this heap, even though the entire first span fits.
        REQUIRE(!R.CreateAliasedResources(ImageHeap, Images, Data) && RolledBack());

        // Retry on the same heaps. Overlapping placements still require distinct object handles.
        REQUIRE(R.CreateAliasedResources(ImageHeap, Images, {}));
        REQUIRE(R.CreateAliasedResources(BufferHeap, {}, Data));
        std::array<FRHITextureHandle, Count> Textures{};
        std::array<FRHIBufferHandle, Count> Buffers{};
        for (std::size_t I = 0; I < Count; ++I)
        {
            Textures[I] = Images[I].Handle;
            Buffers[I] = Data[I].Handle;
            REQUIRE(Textures[I].IsValid() && Buffers[I].IsValid());
            for (std::size_t J = 0; J < I; ++J)
                REQUIRE(Textures[I] != Textures[J] && Buffers[I] != Buffers[J]);
        }

        // Reject a populated tail before touching any empty output or an existing resource.
        Images = {};
        Data = {};
        for (auto& Entry : Data) Entry.Desc = KBuffer;
        Images.back().Handle = Textures.back();
        REQUIRE(!R.CreateAliasedResources(ImageHeap, Images, {}));
        REQUIRE(Images.back().Handle == Textures.back() && std::all_of(Images.begin(), Images.end() - 1, Empty));
        Data.back().Handle = Buffers.back();
        REQUIRE(!R.CreateAliasedResources(BufferHeap, {}, Data));
        REQUIRE(Data.back().Handle == Buffers.back() && std::all_of(Data.begin(), Data.end() - 1, Empty));
        const auto Live = Snapshot(R);
        REQUIRE(Live.LiveTextureCount == Before.LiveTextureCount + Count &&
            Live.LiveBufferCount == Before.LiveBufferCount + Count);
        R.DestroyResources(Textures, Buffers);
        REQUIRE(AtBaseline());
        std::printf("alias batch textures=%zu buffers=%zu rollback=3 populated_tail=2\n", Count, Count);
        return true;
    }

    bool CheckAliasing(IRHI& R)
    {
        REQUIRE(R.BeginFrameSlot(2));
        const auto Before = Snapshot(R);
        const auto ImplicitBuffer = R.CreateAliasedBuffer({}, 64, KBuffer);
        const auto ImplicitTexture = R.CreateAliasedTexture({}, 64, {});
        const auto After = Snapshot(R);
        std::printf("invalidHeap returnedBuffer=%d returnedTexture=%d liveBufferDelta=%zu liveTextureDelta=%zu\n",
            ImplicitBuffer.IsValid(), ImplicitTexture.IsValid(), After.LiveBufferCount - Before.LiveBufferCount,
            After.LiveTextureCount - Before.LiveTextureCount);
        Expect(!ImplicitBuffer.IsValid() && !ImplicitTexture.IsValid(), "invalid-heap-does-not-allocate");
        if (ImplicitBuffer.IsValid()) { R.DestroyBuffer(ImplicitBuffer); }
        if (ImplicitTexture.IsValid()) { R.DestroyTexture(ImplicitTexture); }
        const auto Requirements = R.GetBufferMemoryRequirements(KBuffer);
        REQUIRE(Requirements.SizeBytes && Requirements.HeapClass != ERHIHeapClass::Standalone);
        auto Invalid = Requirements;
        Invalid.Alignment = 3;
        REQUIRE(!R.CreateAliasingHeap(Invalid).IsValid());
        Invalid = Requirements;
        Invalid.HeapClass = ERHIHeapClass::Standalone;
        REQUIRE(!R.CreateAliasingHeap(Invalid).IsValid());
        auto Mapped = KBuffer;
        Mapped.Memory = ERHIMemoryUsage::CpuToGpu;
        REQUIRE(R.GetBufferMemoryRequirements(Mapped).HeapClass == ERHIHeapClass::Standalone);
        const auto Heap = R.CreateAliasingHeap(Requirements);
        REQUIRE(Heap.IsValid());
        const auto Child = R.CreateAliasedBuffer(Heap, 0, KBuffer);
        REQUIRE(Child.IsValid());
        REQUIRE(!R.CreateAliasedBuffer(Heap, Requirements.SizeBytes, KBuffer).IsValid());
        REQUIRE(!R.CreateAliasedBuffer(Heap, UINT64_MAX - Requirements.Alignment + 1, KBuffer).IsValid());
        REQUIRE(!R.CreateAliasedBuffer(Heap, 0, Mapped).IsValid());
        const auto TexReq = R.GetTextureMemoryRequirements({});
        REQUIRE(TexReq.SizeBytes && TexReq.HeapClass != Requirements.HeapClass);
        const auto ImageHeap = R.CreateAliasingHeap(TexReq);
        REQUIRE(ImageHeap.IsValid() && !R.CreateAliasedBuffer(ImageHeap, 0, KBuffer).IsValid());
        REQUIRE(CheckBatchPlacement(R, ImageHeap, Heap));
        REQUIRE(CheckTextureSupport(R, ImageHeap));
        R.DestroyAliasingHeap(ImageHeap);
        R.DestroyBuffer(Child);
        R.DestroyAliasingHeap(Heap);
        REQUIRE(!R.CreateAliasedBuffer(Heap, 0, KBuffer).IsValid());
        const auto Reverse = R.CreateAliasingHeap(Requirements);
        const auto Pinned = R.CreateAliasedBuffer(Reverse, 0, KBuffer);
        REQUIRE(Pinned.IsValid());
        R.DestroyAliasingHeap(Reverse);
        REQUIRE(R.WaitIdle() && Backlog(Snapshot(R)) == 1);
        R.DestroyBuffer(Pinned);
        REQUIRE(R.WaitIdle() && !Backlog(Snapshot(R)));
        REQUIRE(R.BeginFrameSlot(2) && R.BeginFrameSlot(2));
        return true;
    }

    bool CheckTransfers(IRHI& R)
    {
        constexpr unsigned Samples = 32;
        std::array<std::byte, 256> Bytes{};
        auto HostDesc = KBuffer;
        HostDesc.Memory = ERHIMemoryUsage::CpuToGpu;
        const auto Mapped = R.CreateBuffer(HostDesc);
        const auto GPU = R.CreateBuffer(KBuffer);
        REQUIRE(Mapped.IsValid() && GPU.IsValid());
        FRHITextureDesc Desc{};
        Desc.Width = Desc.Height = 8;
        Desc.Usage = ERHITextureUsage::TransferDst | ERHITextureUsage::Sampled;
        const auto Before = R.GetBlockingUploadCount();
        auto Wrong = KBuffer;
        Wrong.Usage = ERHIBufferUsage::Storage;
        const auto NoTransfer = R.CreateBuffer(Wrong);
        REQUIRE(NoTransfer.IsValid() && !R.WriteHostBuffer(Mapped, Bytes, KBuffer.SizeBytes));
        REQUIRE(R.WriteHostBuffer(Mapped, {}, KBuffer.SizeBytes));
        REQUIRE(!R.WriteHostBuffer(Mapped, {}, UINT64_MAX));
        REQUIRE(!R.WriteHostBuffer(NoTransfer, Bytes) && !R.ReadbackBuffer(NoTransfer, Bytes));
        R.DestroyBuffer(NoTransfer);
        REQUIRE(R.GetBlockingUploadCount() == Before);
        if (R.GetCapabilities().bBindless)
        {
            const auto Tex = R.CreateTexture(Desc);
            REQUIRE(Tex.IsValid());
            const auto Limit = R.GetCapabilities().MaxBindlessTextures;
            REQUIRE(Limit > 0 && Limit < KInvalidBindlessIndex);
            for (std::uint32_t I = 0; I <= Limit; ++I)
            {
                const auto Slot = R.RegisterBindlessTexture(Tex);
                REQUIRE(Slot != KInvalidBindlessIndex);
                R.UnregisterBindlessTexture(Slot);
            }
            std::printf("idleBindless cycles=%u\n", Limit + 1);
            const auto Index = R.RegisterBindlessTexture(Tex);
            REQUIRE(Index != KInvalidBindlessIndex);
            R.DestroyTexture(Tex);
            REQUIRE(R.WaitIdle() && Backlog(Snapshot(R)) == 1);
            R.UnregisterBindlessTexture(Index);
            REQUIRE(R.WaitIdle() && !Backlog(Snapshot(R)));
        }
        for (unsigned I = 0; I < Samples; ++I) { REQUIRE(R.WriteHostBuffer(Mapped, Bytes)); }
        const auto AfterHost = R.GetBlockingUploadCount();
        for (unsigned I = 0; I < Samples; ++I) { REQUIRE(!R.WriteHostBuffer(GPU, Bytes)); }
        const auto AfterGPU = R.GetBlockingUploadCount();
        for (unsigned I = 0; I < Samples; ++I)
        {
            const auto Texture = R.CreateTexture(Desc);
            REQUIRE(Texture.IsValid() && R.UploadTextureBlocking(Texture, Bytes));
            R.DestroyTexture(Texture);
        }
        const auto AfterTexture = R.GetBlockingUploadCount();
        std::printf("upload samples=%u blockingMapped=%llu blockingGpuBuffer=%llu blockingTexture=%llu\n",
            Samples, static_cast<unsigned long long>(AfterHost - Before),
            static_cast<unsigned long long>(AfterGPU - AfterHost),
            static_cast<unsigned long long>(AfterTexture - AfterGPU));
        Expect(AfterHost == Before && AfterGPU == AfterHost &&
               AfterTexture - AfterGPU == Samples, "blocking-staging-counters");
        R.DestroyBuffer(Mapped);
        R.DestroyBuffer(GPU);
        return R.WaitIdle();
    }

    using FHandles = std::array<FRHICommandListHandle, 3>;

    bool RecordForRestart(IRHI& R, FHandles& Handles)
    {
        REQUIRE(R.BeginFrameSlot(0));
        const std::array Lists{R.AcquireCommandList(0, 0), R.AcquireAsyncComputeCommandList(),
                               R.AcquireCommandList(0, 0, ERHIQueueType::AsyncCompute)};
        for (std::size_t I = 0; I < Lists.size(); ++I)
        {
            if (I == 2 && !R.GetCapabilities().bSupportsAsyncComputeBatches)
            {
                REQUIRE(!Lists[I]);
                continue;
            }
            REQUIRE(Lists[I]);
            Lists[I]->Begin();
            Lists[I]->End();
            REQUIRE(Lists[I]->IsExecutable());
            Handles[I] = Lists[I]->GetHandle();
        }
        return true;
    }

    bool CheckIntervals(IRHI& R)
    {
        REQUIRE(R.BeginFrameSlot(1));
        auto* Scope = R.AcquireCommandList(1, 0);
        const auto Target = R.CreateTexture({});
        REQUIRE(Scope && Target.IsValid());
        const std::array Colors{FRHIRenderingColorAttachment{Target, ERHILoadOp::Clear}};
        Scope->Begin();
        Scope->TransitionTexture(Target, ERHITextureState::Undefined, ERHITextureState::ColorAttachment);
        Scope->BeginRendering({{1, 1}, Colors});
        REQUIRE(Scope->GetRecordingError() == ERHIRecordingError::None);
        Scope->End();
        REQUIRE(!Scope->IsExecutable() && Scope->GetRecordingError() == ERHIRecordingError::InvalidState);
        R.DestroyTexture(Target);
        REQUIRE(R.BeginFrameSlot(1));
        auto* Compute = R.AcquireAsyncComputeCommandList();
        REQUIRE(Compute);
        Compute->Begin();
        Compute->SetViewport(0, 0, 1, 1);
        Compute->End();
        REQUIRE(!Compute->IsExecutable());
        std::array<FRHIGpuInterval, 3> Results{};
        REQUIRE(!R.ReadGpuIntervals(KSlots, Results));
        if (R.GetMaxGpuIntervalsPerSlot() < 2) { return true; }
        const auto Write = [](IRHICommandList& List, std::uint32_t Id)
        {
            List.WriteGpuTimestamp(Id, ERHITimestampPoint::Begin);
            List.WriteGpuTimestamp(Id, ERHITimestampPoint::End);
        };
        auto* A = R.AcquireCommandList(1, 0);
        auto* B = R.AcquireCommandList(1, 1);
        REQUIRE(A && B);
        A->Begin();
        A->ResetGpuIntervals(2);
        Write(*A, 0);
        A->End();
        B->Begin();
        Write(*B, 1);
        B->End();
        std::array Handles{A->GetHandle(), B->GetHandle()};
        REQUIRE(!SubmitGraphics(R, 1, {&Handles[0], 1}));
        REQUIRE(!SubmitGraphics(R, 1, {&Handles[1], 1}));
        REQUIRE(!SubmitGraphics(R, 1, std::array{Handles[1], Handles[0]}));
        REQUIRE(A->IsExecutable() && B->IsExecutable());
        REQUIRE(SubmitGraphics(R, 1, Handles) && R.BeginFrameSlot(1));
        REQUIRE(R.ReadGpuIntervals(1, Results) == 2 && Results[0].bAvailable && Results[1].bAvailable);
        REQUIRE(Results[0].Nanoseconds >= 0 && Results[1].Nanoseconds >= 0);
        for (int Trial = 0; Trial < 5; ++Trial)
        {
            auto* Bad = R.AcquireCommandList(1, 0);
            REQUIRE(Bad);
            Bad->Begin();
            Bad->ResetGpuIntervals(Trial == 0 ? UINT32_MAX : 1);
            if (Trial == 1) { Bad->WriteGpuTimestamp(0, ERHITimestampPoint::Begin); }
            if (Trial == 2) { Write(*Bad, UINT32_MAX); }
            if (Trial == 3) { Bad->WriteGpuTimestamp(0, ERHITimestampPoint::End); }
            if (Trial == 4) { Write(*Bad, 0); } // Discard a valid recording, too.
            Bad->End();
            REQUIRE(Bad->IsExecutable() == (Trial == 4));
            REQUIRE(R.BeginFrameSlot(1) && !R.ReadGpuIntervals(1, Results));
        }
        std::printf("GPU intervals ordered=2 discard=5 stale=0\n");
        return true;
    }

    bool CheckQueuePoints(IRHI& R, FRHIQueuePoint& PreviousDevice)
    {
        using Queue = ERHIQueueType;
        using Buffer = ERHIBufferState;
        using Texture = ERHITextureState;
        FRHIQueuePoint First{};
        FRHISubmitBatch Seed{};
        Seed.Signal = &First;
        REQUIRE(!First.IsValid() && R.BeginFrameSlot(0));
        const auto& Caps = R.GetCapabilities();
        std::printf("queue-points fine=%d async=%d\n", Caps.bFineGrainedBarriers, Caps.bSupportsAsyncComputeBatches);
        if (!Caps.bSupportsAsyncComputeBatches)
        {
            REQUIRE(!R.SubmitBatches(0, {&Seed, 1}) && !First.IsValid());
            Seed.Signal = nullptr;
            Seed.WaitFor = {Queue::Graphics, 2, 1};
            REQUIRE(!R.SubmitBatches(0, {&Seed, 1}));
            REQUIRE(R.SubmitBatches(0, {}) && R.BeginFrameSlot(0));
            return !R.GetValidationErrorCount() && R.GetDeviceFault() == ERHIDeviceFault::None;
        }
        REQUIRE(R.SubmitBatches(0, {&Seed, 1}) && First.IsValid() && First.Queue == Queue::Graphics);
        REQUIRE(R.BeginFrameSlot(1));
        const auto Attachment = R.CreateTexture({});
        auto* Invalid = R.AcquireCommandList(1, 0, Queue::AsyncCompute);
        REQUIRE(Attachment.IsValid() && Invalid);
        Invalid->Begin();
        Invalid->TransitionTexture(Attachment, Texture::Undefined, Texture::ColorAttachment);
        Invalid->End();
        REQUIRE(!Invalid->IsExecutable() && Invalid->GetRecordingError() == ERHIRecordingError::InvalidState);
        R.DestroyTexture(Attachment);
        REQUIRE(R.BeginFrameSlot(1));
        auto* Probe = R.AcquireCommandList(1, 0, Queue::AsyncCompute);
        REQUIRE(Probe);
        Probe->Begin();
        Probe->End();
        REQUIRE(Probe->IsExecutable());
        const auto H = Probe->GetHandle();
        auto Output = First;
        FRHISubmitBatch Batch{Queue::AsyncCompute, {&H, 1}};
        Batch.Signal = &Output;
        const auto Before = R.GetCurrentFrameEpoch();
        auto Reject = [&](FRHIQueuePoint Point)
        {
            Batch.WaitFor = Point;
            return !R.SubmitBatches(1, {&Batch, 1}) && Probe->IsExecutable()
                && R.GetCurrentFrameEpoch() == Before && Output.Value == First.Value
                && Output.DeviceId == First.DeviceId && Output.Queue == First.Queue;
        };
        REQUIRE(Reject({Queue::Graphics, 0, First.DeviceId}));
        REQUIRE(Reject({Queue::AsyncCompute, 0, 0}));
        REQUIRE(Reject({Queue::Graphics, First.Value, 0}));
        REQUIRE(Reject({Queue::Graphics, First.Value, First.DeviceId + 1}));
        REQUIRE(Reject({Queue::Graphics, UINT64_MAX, First.DeviceId}));
        REQUIRE(Reject({Queue::Graphics, First.Value + 2, First.DeviceId}));
        REQUIRE(Reject({Queue::AsyncCompute, First.Value, First.DeviceId}));
        REQUIRE(Reject({static_cast<Queue>(255), First.Value, First.DeviceId}));
        if (PreviousDevice.IsValid())
        {
            REQUIRE(PreviousDevice.DeviceId != First.DeviceId && Reject(PreviousDevice));
        }
        PreviousDevice = First;
        Batch.WaitFor = First;
        auto Duplicate = std::array{Seed, Batch};
        Duplicate[0].Signal = &Output;
        REQUIRE(!R.SubmitBatches(1, Duplicate) && Probe->IsExecutable() && Output.Value == First.Value);
        REQUIRE(R.SubmitBatches(1, {&Batch, 1}) && Output.IsValid() && Output.Queue == Queue::AsyncCompute);

        // Three separate submissions per round. No CPU handoff at the image or buffer edge.
        constexpr std::uint32_t Edge = 256, Rounds = 32;
        constexpr std::size_t Bytes = Edge * Edge * sizeof(std::uint32_t);
        FRHITextureDesc Desc{};
        Desc.Width = Desc.Height = Edge;
        Desc.Usage = ERHITextureUsage::TransferSrc | ERHITextureUsage::TransferDst
            | ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled;
        const auto Image = R.CreateTexture(Desc);
        auto Data = KBuffer;
        Data.SizeBytes = Bytes;
        const auto Src = R.CreateBuffer(Data);
        const auto Tmp = R.CreateBuffer(Data);
        const auto Dst = R.CreateBuffer({Bytes * Rounds, ERHIBufferUsage::TransferDst,
            ERHIMemoryUsage::GpuToCpu, "Point readback"});
        REQUIRE(Image.IsValid() && Src.IsValid() && Tmp.IsValid() && Dst.IsValid());
        const auto Started = FTimer::now();
        const auto Epoch = R.GetCurrentFrameEpoch();
        FRHIQueuePoint Last = First;
        for (std::uint32_t I = 0; I < Rounds; ++I)
        {
            REQUIRE(R.BeginFrameSlot(0));
            auto* G = R.AcquireCommandList(0, 0);
            REQUIRE(G);
            G->Begin();
            if (I) G->BufferBarrier(Src, Buffer::TransferSrc, Buffer::TransferDst);
            G->FillBuffer(Src, 0, Bytes, 0x8c000000u + I);
            G->BufferBarrier(Src, Buffer::TransferDst, Buffer::TransferSrc);
            G->TransitionTexture(Image, I ? Texture::TransferSrc : Texture::Undefined, Texture::TransferDst);
            G->CopyBufferToTexture(Src, Image);
            const bool ThroughAttachment = I % 2 == 0;
            if (ThroughAttachment)
            {
                G->TransitionTexture(Image, Texture::TransferDst, Texture::ColorAttachment);
                FRHIRenderingColorAttachment AttachmentInfo{};
                AttachmentInfo.Texture = Image;
                AttachmentInfo.LoadOp = ERHILoadOp::Load;
                AttachmentInfo.StoreOp = ERHIStoreOp::Store;
                FRHIRenderingInfo Info{};
                Info.RenderArea = {Edge, Edge};
                Info.ColorAttachments = {&AttachmentInfo, 1};
                G->BeginRendering(Info);
                G->EndRendering();
            }
            G->End();
            const auto GH = G->GetHandle();
            FRHIQueuePoint Written{};
            FRHISubmitBatch Write{Queue::Graphics, {&GH, 1}};
            Write.WaitFor = Last;
            Write.Signal = &Written;
            REQUIRE(R.SubmitBatches(0, {&Write, 1}) && Written.IsValid() && Written.Value > Last.Value);

            REQUIRE(R.BeginFrameSlot(1));
            auto* C = R.AcquireCommandList(1, 0, Queue::AsyncCompute);
            REQUIRE(C);
            C->Begin();
            if (ThroughAttachment)
            {
                C->TransitionTexture(Image, Texture::ColorAttachment, Texture::ShaderRead);
                C->TransitionTexture(Image, Texture::ShaderRead, Texture::TransferSrc);
            }
            else C->TransitionTexture(Image, Texture::TransferDst, Texture::TransferSrc);
            if (I) C->BufferBarrier(Tmp, Buffer::TransferSrc, Buffer::TransferDst);
            C->CopyTextureToBuffer(Image, Tmp);
            C->End();
            const auto CH = C->GetHandle();
            FRHIQueuePoint Bridge{}, Copied{};
            std::array<FRHISubmitBatch, 2> Copy{};
            Copy[1].Queue = Queue::AsyncCompute;
            Copy[1].CommandLists = {&CH, 1};
            Copy[1].WaitFor = Written;
            Copy[1].Signal = &Copied;
            // Check both a local-only signal and an exported signal that subsume the older wait.
            if (I % 2) Copy[1].WaitBatchIndex = 0;
            if (I % 4 == 3) Copy[0].Signal = &Bridge;
            REQUIRE(R.SubmitBatches(1, std::span{Copy}.subspan(I % 2 ? 0 : 1)));
            REQUIRE(Copied.IsValid() && Copied.Queue == Queue::AsyncCompute && Copied.DeviceId == Written.DeviceId);
            REQUIRE(Bridge.IsValid() == (I % 4 == 3));
            if (Bridge.IsValid()) REQUIRE(Bridge.Value > Written.Value);

            REQUIRE(R.BeginFrameSlot(2));
            auto* Read = R.AcquireCommandList(2, 0);
            REQUIRE(Read);
            Read->Begin();
            Read->BufferBarrier(Tmp, Buffer::TransferDst, Buffer::TransferSrc);
            Read->CopyBuffer(Tmp, Dst, Bytes, 0, I * Bytes);
            Read->End();
            const auto RH = Read->GetHandle();
            FRHISubmitBatch Finish{Queue::Graphics, {&RH, 1}};
            Finish.WaitFor = Copied;
            Finish.Signal = &Last;
            REQUIRE(R.SubmitBatches(2, {&Finish, 1}) && Last.Queue == Queue::Graphics && Last.Value > Written.Value);
        }
        REQUIRE(R.GetCurrentFrameEpoch() == Epoch + 3 * Rounds && R.BeginFrameSlot(2));
        std::vector<std::uint32_t> Words(Edge * Edge);
        for (std::uint32_t I = 0; I < Rounds; ++I)
        {
            REQUIRE(R.ReadbackBuffer(Dst, std::as_writable_bytes(std::span(Words)), I * Bytes));
            REQUIRE(std::all_of(Words.begin(), Words.end(), [I](auto V) { return V == 0x8c000000u + I; }));
        }
        std::printf("queue-point submits=%u checkedBytes=%zu elapsed_ms=%.3f\n", 3 * Rounds, Bytes * Rounds,
            std::chrono::duration<double, std::milli>(FTimer::now() - Started).count());
        R.DestroyBuffer(Src);
        R.DestroyBuffer(Tmp);
        R.DestroyBuffer(Dst);
        R.DestroyTexture(Image);
        return !R.GetValidationErrorCount() && R.GetDeviceFault() == ERHIDeviceFault::None;
    }

    bool CheckQueueRetirement(IRHI& R)
    {
        using Queue = ERHIQueueType;
        if (!R.GetCapabilities().bSupportsAsyncComputeBatches) return true;
        REQUIRE(R.WaitIdle());
        constexpr std::size_t Bytes = 256 * 1024;
        constexpr unsigned Rounds = 32;
        std::array<FRHIBufferHandle, 4> Results{};
        for (auto& B : Results)
        {
            B = R.CreateBuffer({Bytes, ERHIBufferUsage::TransferDst, ERHIMemoryUsage::GpuToCpu, "Queue tails"});
            REQUIRE(B.IsValid());
        }
        std::vector<std::uint32_t> Data(Bytes / sizeof(std::uint32_t));
        const auto Start = FTimer::now();
        const auto InitialEpoch = R.GetCurrentFrameEpoch();
        for (unsigned N = 0; N < Rounds; ++N)
        {
            // Independent compute, graphics, and mixed work. Reverse the mixed
            // queue order each round and recycle slots out of submission order.
            for (std::size_t Slot = 0; Slot < KSlots; ++Slot)
            {
                REQUIRE(R.BeginFrameSlot(Slot));
                std::array<FRHICommandListHandle, 2> Lists{};
                std::array<FRHISubmitBatch, 2> Batches{};
                const unsigned Count = Slot == 2 ? 2u : 1u;
                for (unsigned I = 0; I < Count; ++I)
                {
                    const auto Q = (Slot == 0 || (Slot == 2 && I == N % 2))
                        ? Queue::AsyncCompute : Queue::Graphics;
                    auto* Cmd = R.AcquireCommandList(Slot, I, Q);
                    REQUIRE(Cmd);
                    Cmd->Begin();
                    Cmd->FillBuffer(Results[Slot + I], 0, Bytes,
                        1u + N * 4u + static_cast<unsigned>(Slot) + I);
                    Cmd->End();
                    REQUIRE(Cmd->IsExecutable());
                    Lists[I] = Cmd->GetHandle();
                    Batches[I] = {Q, {&Lists[I], 1}};
                }
                REQUIRE(R.SubmitBatches(Slot, std::span{Batches}.first(Count)));
            }
            const auto End = InitialEpoch + (N + 1) * KSlots;
            REQUIRE(R.GetCurrentFrameEpoch() == End);
            for (const unsigned Slot : {1u, 2u, 0u})
            {
                REQUIRE(R.BeginFrameSlot(Slot) && R.IsSlotComplete(Slot));
                auto Through = End;
                for (unsigned I = 0; I < KSlots; ++I)
                {
                    if (!R.IsSlotComplete(I)) { Through = End - KSlots + I; break; }
                }
                REQUIRE(R.GetCompletedFrameEpoch() == Through);
                REQUIRE(Through == End || !R.IsFrameEpochComplete(Through + 1));
            }
            REQUIRE(R.IsFrameEpochComplete(End));
            for (unsigned I = 0; I < Results.size(); ++I)
            {
                REQUIRE(R.ReadbackBuffer(Results[I], std::as_writable_bytes(std::span(Data))));
                REQUIRE(std::all_of(Data.begin(), Data.end(), [=](auto V) { return V == 1u + N * 4u + I; }));
            }
        }
        for (const auto B : Results) R.DestroyBuffer(B);
        std::printf("independent-queues submits=%zu checkedBytes=%zu elapsed_ms=%.3f\n",
            KSlots * Rounds, Results.size() * Bytes * Rounds,
            std::chrono::duration<double, std::milli>(FTimer::now() - Start).count());
        return R.WaitIdle() && !R.GetValidationErrorCount() && !Backlog(Snapshot(R));
    }

    bool CheckQueueModes(IRHI& R)
    {
        auto CVars = GetCVarRegistry();
        REQUIRE(CVars);
        auto* Legacy = CVars->Find("r.RHI.ForceLegacySync");
        auto* Disabled = CVars->Find("r.RHI.DisableAsyncCompute");
        REQUIRE(Legacy && Disabled);
        const auto OldLegacy = Legacy->GetInt(), OldDisabled = Disabled->GetInt();
        FRHIQueuePoint Previous{};
        for (unsigned Mode = 0; Mode < 3; ++Mode)
        {
            REQUIRE(!R.GetValidationErrorCount());
            R.ShutdownDevice();
            REQUIRE(Legacy->SetInt(Mode == 1) && Disabled->SetInt(Mode == 2));
            REQUIRE(Initialize(R));
            if (Mode == 1) REQUIRE(!R.GetCapabilities().bFineGrainedBarriers);
            if (Mode == 2) REQUIRE(!R.GetCapabilities().bSupportsAsyncComputeBatches);
            REQUIRE(CheckQueuePoints(R, Previous));
            REQUIRE(CheckQueueRetirement(R));
        }
        return Legacy->SetInt(OldLegacy) && Disabled->SetInt(OldDisabled);
    }

    bool CheckPoolLimits(IRHI& R)
    {
        REQUIRE(R.WaitIdle() && !R.GetValidationErrorCount());
        R.ShutdownDevice();
        FRHIInitDesc Init{};
        Init.FramesInFlight = 16;
        Init.ParallelWorkerSlots = 4096;
        REQUIRE(R.Initialize(std::move(Init)));
        const auto Start = FTimer::now();
        for (unsigned I = 0; I < 128; ++I) { REQUIRE(R.BeginFrameSlot(I % 16)); }
        const double EmptyMs = std::chrono::duration<double, std::milli>(FTimer::now() - Start).count();
        REQUIRE(!R.BeginFrameSlot(16) && !R.AcquireCommandList(15, 4096));
        auto* Graphics = R.AcquireCommandList(15, 4095);
        auto* Compute = R.AcquireCommandList(15, 4095, ERHIQueueType::AsyncCompute);
        REQUIRE(Graphics && (Compute != nullptr) == R.GetCapabilities().bSupportsAsyncComputeBatches);
        if (Compute)
        {
            Compute->Begin();
            Compute->End();
            REQUIRE(Compute->IsExecutable() && Compute->GetHandle() != Graphics->GetHandle());
        }
        Graphics->Begin();
        Graphics->End();
        const auto Handle = Graphics->GetHandle();
        REQUIRE(SubmitGraphics(R, 15, {&Handle, 1}) && R.BeginFrameSlot(15));
        REQUIRE(!SubmitGraphics(R, 15, {&Handle, 1}));
        std::printf("sparse slots=16 workers=4096 empty=128 empty_ms=%.3f\n", EmptyMs);
        return R.WaitIdle() && !R.GetValidationErrorCount();
    }

    bool CheckRestart(IRHI& R)
    {
        REQUIRE(R.WaitIdle() && !R.GetValidationErrorCount());
        R.ShutdownDevice();
        REQUIRE(Initialize(R));
        const auto Old = R.CreateBuffer(KBuffer);
        const auto Tex = R.CreateTexture({});
        REQUIRE(Old.IsValid() && Tex.IsValid());
        FHandles Previous{}, Current{};
        const auto OldPlacement = R.GetBufferMemoryRequirements(KBuffer);
        REQUIRE(RecordForRestart(R, Previous));
        R.DestroyBuffer(Old);
        R.DestroyTexture(Tex);
        REQUIRE(R.WaitIdle() && !R.GetValidationErrorCount());
        R.ShutdownDevice();
        REQUIRE(Initialize(R));
        const auto Fresh = R.CreateBuffer(KBuffer);
        const auto Tex2 = R.CreateTexture({});
        REQUIRE(Fresh.IsValid() && Tex2.IsValid());
        std::printf("restart oldBuffer=(%u,%u) newBuffer=(%u,%u) oldTexture=(%u,%u) newTexture=(%u,%u)\n",
            Old.Index, Old.Generation, Fresh.Index, Fresh.Generation,
            Tex.Index, Tex.Generation, Tex2.Index, Tex2.Generation);
        Expect(Old != Fresh && Tex != Tex2, "device-restart-generations");
        REQUIRE(!R.CreateAliasingHeap(OldPlacement).IsValid());
        REQUIRE(RecordForRestart(R, Current));
        REQUIRE(Previous[0] != Current[0] && Previous[1] != Current[1]);
        if (R.GetCapabilities().bSupportsAsyncComputeBatches) { REQUIRE(Previous[2] != Current[2]); }
        REQUIRE(!R.DiscardAsyncComputeCommandList(Previous[1]));
        std::uint64_t Epoch = 0;
        REQUIRE(!SubmitGraphics(R, 0, {&Previous[0], 1}));
        REQUIRE(!R.SubmitAsyncCompute(Previous[1], Epoch) && !Epoch);
        if (R.GetCapabilities().bSupportsAsyncComputeBatches)
        {
            REQUIRE(!R.SubmitAsyncCompute(Current[2], Epoch) && !Epoch);
        }
        REQUIRE(SubmitGraphics(R, 0, {&Current[0], 1}));
        REQUIRE(R.SubmitAsyncCompute(Current[1], Epoch) && Epoch);
        std::printf("restart generations graphics=%u/%u standalone=%u/%u worker=%u/%u\n",
            Previous[0].Generation, Current[0].Generation, Previous[1].Generation, Current[1].Generation,
            Previous[2].Generation, Current[2].Generation);
        R.DestroyBuffer(Fresh);
        R.DestroyTexture(Tex2);
        return R.WaitIdle();
    }
};

class FRHILifetimeStress final : public FEngineBase
{
    int OnRun() override
    {
        auto Device = GetRHI();
        if (!Device) { return 1; }
        auto& R = *Device;
        if (!Initialize(R)) { std::printf("No headless Vulkan device\n"); return 77; }
        const auto Caps = R.GetCapabilities();
        std::printf("headless=%d API=%u asyncBatches=%d slots=%zu\n",
            R.IsHeadless(), Caps.ApiVersion, Caps.bSupportsAsyncComputeBatches, R.GetFramesInFlight());
        FProbes Test;
        const bool Ok = Test.CheckAdmission(R) && Test.CheckRecordedLifetime(R) &&
            Test.CheckLateSubmit(R) && Test.CheckBindings(R) && Test.CheckFrameRing(R) &&
            Test.CheckAliasing(R) && Test.CheckTransfers(R) && Test.CheckAsyncOnlyProgress(R) &&
            Test.CheckAsyncPool(R) && Test.CheckDiscard(R) && Test.CheckFailedPool(R) &&
            Test.CheckIntervals(R);
        const auto Errors = R.GetValidationErrorCount();
        const auto Warnings = R.GetValidationWarningCount();
        const bool Restarted = Ok && !Errors && Test.CheckRestart(R) && Test.CheckQueueModes(R) && Test.CheckPoolLimits(R);
        std::printf("validationErrors=%llu validationWarnings=%llu failures=%d completed=%d\n",
            static_cast<unsigned long long>(Errors + (Restarted ? R.GetValidationErrorCount() : 0)),
            static_cast<unsigned long long>(Warnings + (Restarted ? R.GetValidationWarningCount() : 0)),
            Test.Failures, Restarted);
        return Restarted && !Test.Failures && !R.GetValidationErrorCount() ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FRHILifetimeStress)
