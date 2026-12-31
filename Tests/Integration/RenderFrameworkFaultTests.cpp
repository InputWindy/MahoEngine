// Copyright (c) 2026 Maho Engine contributors.
// Each CTest process links the fault fixture and injects exactly one failed idle wait.
#include <EntryPoint.h>
#include <RenderFramework/RenderFramework.h>
#include "RenderTestPolicies.h"
#include <Runtime/EngineBase.h>

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace
{
using namespace Maho;
using FRenderer = TRenderFramework<RenderTests::FCompute>;
#define CHECK(Expr) do { if (!(Expr)) { \
    std::fprintf(stderr, "RenderFrameworkFaultTests FAILED at line %d: %s\n", __LINE__, #Expr); \
    return false; } } while (false)

struct FTrace
{
    std::string Attached, Detached, Faulted;
    std::weak_ptr<int> Payload;
    bool Clean = true;
};

class FProbe final : public IRenderFeature
{
public:
    FProbe(FTrace& Trace, std::string_view Name, int Order) : Events(Trace), Id(Name), Priority(Order) {}
    std::string_view GetName() const noexcept override { return Id; }
    std::int32_t GetOrder() const noexcept override { return Priority; }

    bool OnAttach(const FRenderContext&) override
    {
        Events.Attached += Id;
        return !Fail;
    }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        if (Id != "B") return;
        Events.Payload = Ctx.Blackboard->Emplace<std::shared_ptr<int>>(std::make_shared<int>(7));
        if (!Ctx.Builder.AddPass("FaultProbe", [](IRDGPassBuilder&) -> FRDGExecuteFn
            { return [](const FRDGPassContext&) {}; }, ERDGPassFlags::NeverCull)) Ctx.RequestAbort();
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        Events.Clean &= Events.Payload.expired() && Ctx.RHI && Ctx.RHI->IsInitialized()
            && Ctx.RHI->GetDeviceFault() == ERHIDeviceFault::None;
        Events.Detached += Id;
    }
    void OnDeviceFault() noexcept override
    {
        Events.Clean &= Events.Payload.expired();
        Events.Faulted += Id;
    }

    bool Fail = false;

private:
    FTrace& Events;
    std::string_view Id;
    int Priority;
};

bool Run(FTaskSystem& Tasks, const FWorkerPool& Pool)
{
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable: 4996)
#endif
    const char* Mode = std::getenv("MAHO_TEST_BORROW_RHI");
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
    CHECK(Mode && (std::string_view(Mode) == "1" || std::string_view(Mode) == "0"));
    const bool Borrow = *Mode == '1';
    auto RHI = GetRHI();
    auto RDG = GetRDGService();
    CHECK(RHI && RDG && !RHI->IsInitialized() && !RDG->IsInitialized());
    auto StartDevice = [&]
    {
        FRHIInitDesc Desc{};
        Desc.FramesInFlight = 1;
        Desc.ParallelWorkerSlots = Pool.GetParallelSlotCount();
        return RHI->Initialize(std::move(Desc));
    };

    FTrace Events;
    Events.Detached.reserve(16);
    Events.Faulted.reserve(16);
    FProbe A(Events, "A", 10), B(Events, "B", 20), C(Events, "C", 30);
    FProbe Late(Events, "L", 5), Deferred(Events, "D", 50);
    FRenderer Renderer;
    CHECK(Renderer.AttachExternalFeature(&B) && Renderer.AttachExternalFeature(&A));
    CHECK(Renderer.AttachExternalFeature(&C) && Renderer.AttachExternalFeature(&Deferred));
    CHECK(Renderer.SetFeatureEnabled("D", false));

    const auto Start = [&]
    {
        FRenderFrameworkDesc Desc{};
        Desc.FramesInFlight = 1;
        Desc.bBorrowInitializedRHI = Borrow;
        return Renderer.Initialize(Pool, std::move(Desc));
    };
    const auto Released = [&]
    {
        return !Renderer.IsInitialized() && !Renderer.GetRHI() && !Renderer.GetRDG()
            && !Renderer.GetActiveFeatureCount() && !Renderer.GetBlackboard().GetTypedEntryCount()
            && !RDG->IsInitialized() && Events.Clean && Events.Payload.expired();
    };

    if (Borrow)
    {
        // The owner has a real pending submission before the failed attachment.
        // Rollback cannot prove device idle, so only A and B get fault cleanup.
        CHECK(StartDevice() && RHI->BeginFrameSlot(0) && RHI->SubmitBatches(0, {}));
        C.Fail = true;
        CHECK(!Start() && Released() && !Renderer.GetLastError().empty());
        CHECK(Events.Attached == "ABC" && Events.Faulted == "BA" && Events.Detached.empty());
        CHECK(Renderer.GetFeatureCount() == 4 && RHI->IsInitialized());
        CHECK(RHI->GetDeviceFault() == ERHIDeviceFault::ExecutionFailed && !RHI->IsSlotComplete(0));
        C.Fail = false;
        CHECK(!Start() && Released() && Events.Attached == "ABC");
        CHECK(RHI->IsInitialized() && !Renderer.GetLastError().empty());

        // Only the owner can replace the device. The original feature list is
        // retryable, and diagnostics for the failed device must clear on success.
        RHI->ShutdownDevice();
        CHECK(StartDevice() && Start() && Renderer.GetLastError().empty());
        CHECK(Events.Attached == "ABCABC" && Renderer.GetActiveFeatureCount() == 3);
        Renderer.Shutdown();
        CHECK(Released() && RHI->IsInitialized() && Events.Detached == "CBA" && Events.Faulted == "BA");
        RHI->ShutdownDevice();
    }
    else
    {
        CHECK(Start() && Renderer.AttachExternalFeature(&Late));
        CHECK(Events.Attached == "ABCL");
        Tasks.Advance(1);
        CHECK(Renderer.RenderFrame(Tasks) && Renderer.WaitForSubmissions());
        CHECK(RHI->GetCurrentFrameEpoch() == 1 && !Events.Payload.expired());

        // Failed manual detach must keep the attachment live until final fault
        // cleanup. CPU checkpoints cannot erase or repair a failed GPU drain.
        CHECK(!Renderer.DetachExternalFeature(&B));
        const std::string Error(Renderer.GetLastError());
        CHECK(!Error.empty() && RHI->GetDeviceFault() == ERHIDeviceFault::ExecutionFailed);
        CHECK(Events.Detached.empty() && Events.Faulted.empty() && Renderer.GetActiveFeatureCount() == 4);
        (void)Renderer.WaitForSubmissions();
        CHECK(Renderer.GetLastError() == Error && !Renderer.RenderFrame(Tasks));
        CHECK(!Renderer.SetFeatureEnabled("D", true) && Events.Attached == "ABCL");
        CHECK(!Renderer.NotifyResize({32, 32}) && !Renderer.DetachExternalFeature(&A));

        Renderer.Shutdown();
        Renderer.Shutdown();
        CHECK(Released() && !RHI->IsInitialized() && !Renderer.GetFeatureCount());
        CHECK(Events.Detached.empty() && Events.Faulted == "LCBA");
        CHECK(Renderer.GetLastError() == Error);
    }

    CHECK(!RHI->IsInitialized() && !RHI->GetCounters().ValidationErrors);
    std::printf("RenderFramework fault cleanup passed (%s device)\n", Borrow ? "borrowed" : "owned");
    return true;
}

class FRenderFrameworkFaultTests final : public FEngineBase
{
    int OnRun() override { return Run(TaskSystem(), WorkerPool()) ? 0 : 1; }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FRenderFrameworkFaultTests)
