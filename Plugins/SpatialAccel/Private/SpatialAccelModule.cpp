// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>
#include <SpatialAccel/ISpatialAccel.h>

#include "DynamicBvh.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace
{

class FSpatialAccelModule final : public Maho::IModule, public Maho::ISpatialAccelService
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        bAccepting.store(true, std::memory_order_release);
        if (!Context.Services.Register<Maho::ISpatialAccelService>(static_cast<Maho::ISpatialAccelService*>(this)))
        {
            Maho::ReportError("SpatialAccel: failed to register ISpatialAccelService");
            return false;
        }
        return true;
    }

    void RequestStop(Maho::FModuleContext&) noexcept override
    {
        bAccepting.store(false, std::memory_order_release);
    }

    void Shutdown(Maho::FModuleContext& Context) override
    {
        Context.Services.Unregister<Maho::ISpatialAccelService>(static_cast<Maho::ISpatialAccelService*>(this));
        std::lock_guard Lock(Mutex);
        Trees.clear();
        NextId = 0;
    }

    [[nodiscard]] Maho::ISpatialTree* CreateTree(Maho::ESpaceDimType Dimension,
        const Maho::FSpatialFatAabbConfig& Config, std::string_view Name) override
    {
        if (!bAccepting.load(std::memory_order_acquire))
        {
            return nullptr;
        }
        std::lock_guard Lock(Mutex);
        if (!bAccepting.load(std::memory_order_acquire))
        {
            return nullptr;
        }
        std::string TreeName(Name);
        if (TreeName.empty())
        {
            TreeName = "SpatialTree#" + std::to_string(NextId++);
        }
        auto Tree = std::make_unique<Maho::SpatialDetail::CDynamicFatAabbTree>(Dimension, Config, std::move(TreeName));
        Maho::ISpatialTree* Handle = Tree.get();
        Trees.push_back(std::move(Tree));
        return Handle;
    }

    bool DestroyTree(Maho::ISpatialTree* Tree) override
    {
        if (Tree == nullptr) { return false; }
        std::lock_guard Lock(Mutex);
        for (auto It = Trees.begin(); It != Trees.end(); ++It)
        {
            if (It->get() == Tree)
            {
                Trees.erase(It);
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::size_t GetTreeCount() const noexcept override
    {
        std::lock_guard Lock(Mutex);
        return Trees.size();
    }

private:
    mutable std::mutex                                                  Mutex;
    std::atomic<bool>                                                   bAccepting{ false };
    std::vector<std::unique_ptr<Maho::SpatialDetail::CDynamicFatAabbTree>> Trees;
    std::size_t                                                         NextId = 0;
};

} // namespace

MAHO_IMPLEMENT_MODULE(FSpatialAccelModule, "SpatialAccel", nullptr)
