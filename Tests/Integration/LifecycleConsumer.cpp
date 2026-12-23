#include <LifecycleContracts.h>
#include <Core/Module/Module.h>
#include <memory>
#include <utility>

namespace
{
using namespace Maho;
using namespace Lifecycle;
using EStatus = EModuleOperationStatus;
using EStop = EModuleStopStatus;

struct FConsumer final : IModule
{
    TServiceLease<FProbe> Probe;
    FValue Value;
    FRetired Retired;
    std::weak_ptr<int> Capture;
    bool Stopping = false;

    bool Startup(FModuleContext& ctx) override
    {
        Probe = ctx.Services.Acquire<FProbe>();
        EXPECT(Probe && ctx.Services.Acquire<TMarker<'M'>>());
        EXPECT(ctx.Services.Register(&Value));
        if (Probe->Hold == EHold::Lease)
        {
            EXPECT(ctx.Services.Register(&Retired));
            Probe->OldLease = ctx.Services.Acquire<FRetired>();
            EXPECT(Probe->OldLease && ctx.Services.Unregister(&Retired));
            EXPECT(!ctx.Services.Acquire<FRetired>());
        }
        if (Probe->Hold == EHold::Work || Probe->Hold == EHold::Callback)
        {
            // The worker is already inside module code when Startup returns.
            // Only the host fence knows about the external callback case.
            std::promise<void> entered;
            auto started = entered.get_future();
            Probe->Worker = std::async(std::launch::async,
                [this, signal = std::move(entered), gate = Probe->Release.get_future()]() mutable {
                    signal.set_value();
                    gate.wait();
                    EXPECT(Value.Number == 42);
                });
            started.wait();
        }
        if (Probe->Hold == EHold::Capture)
        {
            auto token = std::make_shared<int>(42);
            Capture = token;
            Probe->Retained = [this, token] { EXPECT(Value.Number == *token); };
            Probe->Retained(); // Execution ended, but the closure is still alive.
            if (Probe->FailStartup)
                throw 1;
        }
        return !Probe->FailStartup;
    }

    void RequestStop(FModuleContext& ctx) noexcept override
    {
        if (Stopping)
            return;
        Stopping = true;
        ++Probe->Stops;
        EXPECT(!ctx.Services.Acquire<FValue>());
        EXPECT(ctx.Modules.BeginUninstallAll().Status == EStatus::Rejected);
        EXPECT(ctx.Modules.Poll().Status == EStatus::Rejected);
    }

    EStop PollStop(FModuleContext& ctx) noexcept override
    {
        EXPECT(Stopping && ctx.Services.Acquire<TMarker<'M'>>());
        if (Probe->Hold == EHold::StopFailure)
            return EStop::Failed;
        if (!Capture.expired() || (Probe->Hold == EHold::Work && Probe->InFlight()))
            return EStop::Pending;
        return EStop::Ready;
    }

    void Shutdown(FModuleContext& ctx) override
    {
        EXPECT(Stopping && ctx.Services.Acquire<TMarker<'M'>>());
        ++Probe->Shutdowns;
    }

    ~FConsumer() override { Probe->Destroyed += 'C'; }
};
constexpr const char* NeedsMiddle[] = {"Middle", nullptr};
} // namespace

MAHO_IMPLEMENT_MODULE(FConsumer, "LifecycleConsumer", NeedsMiddle)
