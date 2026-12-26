// Copyright (c) 2026 Maho Engine contributors.
#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>
#include <SpatialAccel/ISpatialAccel.h>

#include "DynamicBvh.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace
{

class FSpatialAccelModule final : public Maho::IModule, public Maho::ISpatialAccelService
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        if (!Context.Services.Register<Maho::ISpatialAccelService>(static_cast<Maho::ISpatialAccelService*>(this)))
        {
            Maho::ReportError("SpatialAccel: failed to register ISpatialAccelService");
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
            Context.Services.Unregister<Maho::ISpatialAccelService>(static_cast<Maho::ISpatialAccelService*>(this));
            std::lock_guard Lock(Mutex);
            Indices.clear();
            IndexCount.store(0, std::memory_order_release);
            NextId = 0;
        }
        catch (...)
        {
            Maho::ReportError("SpatialAccel: unexpected exception during Shutdown");
        }
    }

    [[nodiscard]] Maho::ISpatialIndex* CreateIndex(const Maho::FSpatialIndexDesc& Desc) override
    {
        if (!bAccepting.load(std::memory_order_acquire)) { return nullptr; }
        std::lock_guard Lock(Mutex);
        if (!bAccepting.load(std::memory_order_acquire)) { return nullptr; }

        std::string IdxName(Desc.Name);
        if (IdxName.empty())
        {
            IdxName = "SpatialIndex#" + std::to_string(NextId++);
        }

        auto Index = std::make_unique<Maho::SpatialDetail::CDynamicFatAabbTree>(Desc, std::move(IdxName));
        Maho::ISpatialIndex* Handle = Index.get();
        Indices.push_back(std::move(Index));
        IndexCount.store(Indices.size(), std::memory_order_release);
        return Handle;
    }

    bool DestroyIndex(Maho::ISpatialIndex* Index) override
    {
        if (Index == nullptr) { return false; }
        std::lock_guard Lock(Mutex);
        for (auto It = Indices.begin(); It != Indices.end(); ++It)
        {
            if (It->get() == Index)
            {
                Indices.erase(It);
                IndexCount.store(Indices.size(), std::memory_order_release);
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::size_t GetIndexCount() const noexcept override
    {
        return IndexCount.load(std::memory_order_acquire);
    }

private:
    mutable std::mutex                                                    Mutex;
    std::atomic<bool>                                                     bAccepting{ false };
    std::atomic<std::size_t>                                              IndexCount{ 0 };
    std::vector<std::unique_ptr<Maho::SpatialDetail::CDynamicFatAabbTree>> Indices;
    std::size_t                                                           NextId = 0;
};

} // namespace

MAHO_IMPLEMENT_MODULE(FSpatialAccelModule, "SpatialAccel", nullptr)
