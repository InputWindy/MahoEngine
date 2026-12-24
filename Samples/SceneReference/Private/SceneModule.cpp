// Copyright (c) 2026 Maho Engine contributors.
#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>
#include <Scene/IScene.h>

#include "SceneGraph.h"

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
        if (!Context.Services.Register<Maho::ISceneService>(static_cast<Maho::ISceneService*>(this)))
        {
            Maho::ReportError("Scene: failed to register ISceneService");
            return false;
        }
        bAccepting.store(true, std::memory_order_release);
        return true;
    }

    void RequestStop(Maho::FModuleContext&) noexcept override
    {
        bAccepting.store(false, std::memory_order_release);
    }

    void Shutdown(Maho::FModuleContext& Context) override
    {
        try
        {
            bAccepting.store(false, std::memory_order_release);
            Context.Services.Unregister<Maho::ISceneService>(static_cast<Maho::ISceneService*>(this));
            std::lock_guard Lock(Mutex);
            Graphs.clear();
            GraphCount.store(0, std::memory_order_release);
            NextId = 0;
        }
        catch (...)
        {
            Maho::ReportError("Scene: unexpected exception during Shutdown");
        }
    }

    [[nodiscard]] Maho::ISceneGraph* CreateGraph(Maho::IECSRegistry& Registry,
        const Maho::FSceneGraphDesc& InDesc) override
    {
        if (!bAccepting.load(std::memory_order_acquire)) { return nullptr; }
        std::lock_guard Lock(Mutex);
        if (!bAccepting.load(std::memory_order_acquire)) { return nullptr; }

        Maho::FSceneGraphDesc Desc = InDesc;
        if (Desc.Name.empty())
        {
            Desc.Name = "SceneGraph#" + std::to_string(NextId++);
        }

        auto Graph = std::make_unique<Maho::SceneDetail::CSceneGraph>(Registry, Desc);
        Maho::ISceneGraph* Handle = Graph.get();
        Graphs.push_back(std::move(Graph));
        GraphCount.store(Graphs.size(), std::memory_order_release);
        return Handle;
    }

    bool DestroyGraph(Maho::ISceneGraph* Graph) override
    {
        if (Graph == nullptr) { return false; }
        std::lock_guard Lock(Mutex);
        for (auto It = Graphs.begin(); It != Graphs.end(); ++It)
        {
            if (It->get() == Graph)
            {
                Graphs.erase(It);
                GraphCount.store(Graphs.size(), std::memory_order_release);
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::size_t GetGraphCount() const noexcept override
    {
        return GraphCount.load(std::memory_order_acquire);
    }

private:
    mutable std::mutex                                           Mutex;
    std::atomic<bool>                                            bAccepting{ false };
    std::atomic<std::size_t>                                     GraphCount{ 0 };
    std::vector<std::unique_ptr<Maho::SceneDetail::CSceneGraph>> Graphs;
    std::size_t                                                  NextId = 0;
};

} // namespace

// Scene ONLY depends on ECS — zero WorldPartition or SpatialAccel hard dependency.
static constexpr const char* KSceneDependencies[] = { "ECS", nullptr };

MAHO_IMPLEMENT_MODULE(FSceneModule, "Scene", KSceneDependencies)
