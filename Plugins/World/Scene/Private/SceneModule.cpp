// Copyright (c) 2026 Maho Engine contributors.
#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>
#include <Runtime/Async/AsyncHost.h>
#include <Scene/IScene.h>

#include "SceneWorld.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace
{

class FSceneModule final : public Maho::IModule, public Maho::ISceneService
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        bAccepting.store(true, std::memory_order_release);

        EcsLease       = Context.Services.Acquire<Maho::IECSService>();
        PartitionLease = Context.Services.Acquire<Maho::IWorldPartitionFactory>();
        SpatialLease   = Context.Services.Acquire<Maho::ISpatialAccelService>();
        AsyncLease     = Context.Services.Acquire<Maho::IAsyncRuntime>();

        if (!EcsLease || !PartitionLease || !SpatialLease)
        {
            Maho::ReportError("Scene: missing required ECS / WorldPartition / SpatialAccel service");
            ReleaseDependencyLeases();
            return false;
        }

        if (!Context.Services.Register<Maho::ISceneService>(static_cast<Maho::ISceneService*>(this)))
        {
            Maho::ReportError("Scene: failed to register ISceneService");
            ReleaseDependencyLeases();
            return false;
        }
        return true;
    }

    void RequestStop(Maho::FModuleContext&) noexcept override
    {
        bAccepting.store(false, std::memory_order_release);
        std::lock_guard Lock(Mutex);
        for (const auto& World : Worlds)
        {
            World->BeginStop();
        }
    }

    Maho::EModuleStopStatus PollStop(Maho::FModuleContext&) noexcept override
    {
        std::lock_guard Lock(Mutex);
        for (const auto& World : Worlds)
        {
            if (!World->IsStopReady())
            {
                return Maho::EModuleStopStatus::Pending;
            }
        }
        return Maho::EModuleStopStatus::Ready;
    }

    void Shutdown(Maho::FModuleContext& Context) override
    {
        Context.Services.Unregister<Maho::ISceneService>(static_cast<Maho::ISceneService*>(this));
        {
            std::lock_guard Lock(Mutex);
            for (auto& World : Worlds)
            {
                Maho::IECSRegistry* Reg             = World->RawRegistry();
                Maho::IWorldPartitionSession* Part  = World->RawPartition();
                Maho::ISpatialTree* Tree            = World->RawSpatialTree();
                World.reset();
                if (Tree != nullptr && SpatialLease)   { (void)SpatialLease->DestroyTree(Tree); }
                if (Part != nullptr && PartitionLease) { (void)PartitionLease->DestroySession(Part); }
                if (Reg != nullptr && EcsLease)        { (void)EcsLease->DestroyRegistry(Reg); }
            }
            Worlds.clear();
            NextWorldId = 0;
        }
        ReleaseDependencyLeases();
    }

    [[nodiscard]] Maho::ISceneWorld* CreateWorld(const Maho::FSceneWorldDesc& InDesc) override
    {
        if (!bAccepting.load(std::memory_order_acquire))
        {
            return nullptr;
        }
        std::lock_guard Lock(Mutex);
        if (!bAccepting.load(std::memory_order_acquire) || !EcsLease)
        {
            return nullptr;
        }

        Maho::FSceneWorldDesc Desc = InDesc;
        if (Desc.Name.empty())
        {
            Desc.Name = "SceneWorld#" + std::to_string(NextWorldId++);
        }

        Maho::IECSRegistry* Reg = EcsLease->CreateRegistry(Desc.Name + ".ECS");
        if (Reg == nullptr)
        {
            return nullptr;
        }

        Maho::IWorldPartitionSession* Part = nullptr;
        if (Desc.bEnablePartition && PartitionLease)
        {
            Part = PartitionLease->CreateSession(Desc.Name + ".Partition");
            if (Part == nullptr)
            {
                (void)EcsLease->DestroyRegistry(Reg);
                return nullptr;
            }
        }

        Maho::ISpatialTree* Tree = nullptr;
        if (Desc.bEnableSpatial && SpatialLease)
        {
            Tree = SpatialLease->CreateTree(Desc.Dimension, Desc.SpatialConfig, Desc.Name + ".Spatial");
            if (Tree == nullptr)
            {
                if (Part != nullptr) { (void)PartitionLease->DestroySession(Part); }
                (void)EcsLease->DestroyRegistry(Reg);
                return nullptr;
            }
        }

        const bool bUseAsync = static_cast<bool>(AsyncLease);
        auto World = std::make_unique<Maho::SceneDetail::CSceneWorld>(Desc, Reg, Part, Tree, bUseAsync);
        Maho::ISceneWorld* Handle = World.get();
        Worlds.push_back(std::move(World));
        return Handle;
    }

    bool DestroyWorld(Maho::ISceneWorld* World) override
    {
        if (World == nullptr) { return false; }
        std::lock_guard Lock(Mutex);
        for (auto It = Worlds.begin(); It != Worlds.end(); ++It)
        {
            if (It->get() == World)
            {
                Maho::IECSRegistry* Reg            = (*It)->RawRegistry();
                Maho::IWorldPartitionSession* Part = (*It)->RawPartition();
                Maho::ISpatialTree* Tree           = (*It)->RawSpatialTree();
                Worlds.erase(It);
                if (Tree != nullptr && SpatialLease)   { (void)SpatialLease->DestroyTree(Tree); }
                if (Part != nullptr && PartitionLease) { (void)PartitionLease->DestroySession(Part); }
                if (Reg != nullptr && EcsLease)        { (void)EcsLease->DestroyRegistry(Reg); }
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::size_t GetWorldCount() const noexcept override
    {
        std::lock_guard Lock(Mutex);
        return Worlds.size();
    }

private:
    void ReleaseDependencyLeases() noexcept
    {
        AsyncLease.Reset();
        SpatialLease.Reset();
        PartitionLease.Reset();
        EcsLease.Reset();
    }

    mutable std::mutex                                        Mutex;
    std::atomic<bool>                                         bAccepting{ false };
    Maho::TServiceLease<Maho::IECSService>                    EcsLease;
    Maho::TServiceLease<Maho::IWorldPartitionFactory>         PartitionLease;
    Maho::TServiceLease<Maho::ISpatialAccelService>           SpatialLease;
    Maho::TServiceLease<Maho::IAsyncRuntime>                  AsyncLease;
    std::vector<std::unique_ptr<Maho::SceneDetail::CSceneWorld>> Worlds;
    std::size_t                                               NextWorldId = 0;
};

} // namespace

static constexpr const char* KSceneDependencies[] = { "ECS", "WorldPartition", "SpatialAccel", nullptr };

MAHO_IMPLEMENT_MODULE(FSceneModule, "Scene", KSceneDependencies)
