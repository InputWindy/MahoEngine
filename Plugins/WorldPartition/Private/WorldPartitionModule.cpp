// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>
#include <WorldPartition/ISpatialLease.h>
#include <WorldPartition/IWorldPartition.h>

#include "SpatialLeaseManager.h"
#include "WorldPartitionService.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace
{

class FWorldPartitionModule final : public Maho::IModule, public Maho::IWorldPartitionFactory
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        bAccepting.store(true, std::memory_order_release);
        if (!Context.Services.Register<Maho::IWorldPartitionFactory>(static_cast<Maho::IWorldPartitionFactory*>(this)))
        {
            Maho::ReportError("WorldPartition: failed to register IWorldPartitionFactory");
            return false;
        }
        if (!Context.Services.Register<Maho::ISpatialLeaseService>(static_cast<Maho::ISpatialLeaseService*>(&LeaseManager)))
        {
            Context.Services.Unregister<Maho::IWorldPartitionFactory>(static_cast<Maho::IWorldPartitionFactory*>(this));
            Maho::ReportError("WorldPartition: failed to register ISpatialLeaseService");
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
        Context.Services.Unregister<Maho::ISpatialLeaseService>(static_cast<Maho::ISpatialLeaseService*>(&LeaseManager));
        Context.Services.Unregister<Maho::IWorldPartitionFactory>(static_cast<Maho::IWorldPartitionFactory*>(this));
        std::lock_guard Lock(Mutex);
        Sessions.clear();
        LeaseManager.Reset();
        NextSessionId = 0;
    }

    [[nodiscard]] Maho::IWorldPartitionSession* CreateSession(std::string_view Name) override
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
        std::string SessionName(Name);
        if (SessionName.empty())
        {
            SessionName = "WorldPartition#" + std::to_string(NextSessionId++);
        }
        auto Session = std::make_unique<Maho::WorldPartitionDetail::CWorldPartitionSession>(std::move(SessionName));
        Maho::IWorldPartitionSession* Handle = Session.get();
        Sessions.push_back(std::move(Session));
        return Handle;
    }

    bool DestroySession(Maho::IWorldPartitionSession* Session) override
    {
        if (Session == nullptr) { return false; }
        std::lock_guard Lock(Mutex);
        for (auto It = Sessions.begin(); It != Sessions.end(); ++It)
        {
            if (It->get() == Session)
            {
                Sessions.erase(It);
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::size_t GetSessionCount() const noexcept override
    {
        std::lock_guard Lock(Mutex);
        return Sessions.size();
    }

private:
    mutable std::mutex                                                      Mutex;
    std::atomic<bool>                                                       bAccepting{ false };
    std::vector<std::unique_ptr<Maho::WorldPartitionDetail::CWorldPartitionSession>> Sessions;
    Maho::WorldPartitionDetail::CSpatialLeaseManager                        LeaseManager;
    std::size_t                                                             NextSessionId = 0;
};

} // namespace

MAHO_IMPLEMENT_MODULE(FWorldPartitionModule, "WorldPartition", nullptr)
