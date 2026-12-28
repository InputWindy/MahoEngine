// Copyright (c) 2026 Maho Engine contributors.
#include "PhysicsWorld.h"
#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>

namespace
{
using namespace Maho;

class FPhysicsModule final : public IModule, public IPhysicsService
{
public:
    bool Startup(FModuleContext& Context) override
    {
        Accepting.store(true, std::memory_order_release);
        return Context.Services.Register<IPhysicsService>(this);
    }

    void RequestStop(FModuleContext&) noexcept override
    {
        Accepting.store(false, std::memory_order_release);
    }

    void Shutdown(FModuleContext& Context) noexcept override
    {
        try
        {
            Context.Services.Unregister<IPhysicsService>(this);
        }
        catch (...)
        {
            ReportError("Physics service unregister failed");
        }
        // The module manager only calls Shutdown after every lease has drained.
        Worlds.clear();
        Count.store(0, std::memory_order_release);
    }

    IPhysicsWorld* CreateWorld(const FPhysicsWorldDesc& Desc) noexcept override
    {
        if (Desc.Dimension > ESpaceDimType::Space3D || !Desc.Gravity.IsFinite()
            || (Desc.Dimension == ESpaceDimType::Space2D && Desc.Gravity.Z != 0)
            || !(Desc.FixedDeltaTime > 0 && Desc.FixedDeltaTime <= 1)
            || Desc.SubSteps == 0 || Desc.SubSteps > 32 || !Desc.OverlapEventCapacity || Desc.SolverIterations == 0
            || Desc.SolverIterations > 64 || static_cast<float>(Desc.FixedDeltaTime / Desc.SubSteps) <= 0)
        {
            return nullptr;
        }
        try
        {
            std::lock_guard Lock(Mutex);
            if (!Accepting.load(std::memory_order_acquire) || NextWorld == 0) return nullptr;
            auto World = std::make_unique<PhysicsDetail::FWorld>(Desc, NextWorld++);
            auto* Result = World.get();
            Worlds.emplace_back(std::move(World));
            Count.store(Worlds.size(), std::memory_order_release);
            return Result;
        }
        catch (...) { return nullptr; }
    }

    bool DestroyWorld(IPhysicsWorld* World) noexcept override
    {
        try
        {
            std::lock_guard Lock(Mutex);
            const auto It = std::find_if(Worlds.begin(), Worlds.end(),
                [World](const auto& Entry) { return Entry.get() == World; });
            if (It == Worlds.end()) return false;
            Worlds.erase(It);
            Count.store(Worlds.size(), std::memory_order_release);
            return true;
        }
        catch (...) { return false; }
    }

    std::size_t GetWorldCount() const noexcept override { return Count.load(std::memory_order_acquire); }

private:
    std::mutex Mutex;
    std::vector<std::unique_ptr<PhysicsDetail::FWorld>> Worlds;
    std::atomic<bool> Accepting{ false };
    std::atomic<std::size_t> Count{ 0 };
    std::uint64_t NextWorld = 1;
};
}

MAHO_IMPLEMENT_MODULE(FPhysicsModule, "Physics", nullptr)
