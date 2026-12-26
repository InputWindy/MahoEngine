// Copyright (c) 2026 Maho Engine contributors.
#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>
#include <WorldPartition/IWorldPartition.h>

#include "WorldPartitionService.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace
{

class FWorldPartitionModule final : public Maho::IModule, public Maho::IWorldPartitionFactory
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        if (!Context.Services.Register<Maho::IWorldPartitionFactory>(static_cast<Maho::IWorldPartitionFactory*>(this)))
        {
            Maho::ReportError("WorldPartition: failed to register IWorldPartitionFactory");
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
            Context.Services.Unregister<Maho::IWorldPartitionFactory>(static_cast<Maho::IWorldPartitionFactory*>(this));
            std::lock_guard Lock(Mutex);
            Sessions.clear();
            SessionCount.store(0, std::memory_order_release);
            NextSessionId = 0;
        }
        catch (...)
        {
            Maho::ReportError("WorldPartition: unexpected exception during Shutdown");
        }
    }

    [[nodiscard]] Maho::IWorldPartitionSession* CreateSession(std::string_view Name) override
    {
        if (!bAccepting.load(std::memory_order_acquire)) { return nullptr; }
        std::lock_guard Lock(Mutex);
        if (!bAccepting.load(std::memory_order_acquire)) { return nullptr; }

        std::string SessionName(Name);
        if (SessionName.empty())
        {
            SessionName = "WorldPartition#" + std::to_string(NextSessionId++);
        }
        auto Session = std::make_unique<Maho::WorldPartitionDetail::CWorldPartitionSession>(std::move(SessionName));
        Maho::IWorldPartitionSession* Handle = Session.get();
        Sessions.push_back(std::move(Session));
        SessionCount.store(Sessions.size(), std::memory_order_release);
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
                SessionCount.store(Sessions.size(), std::memory_order_release);
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::size_t GetSessionCount() const noexcept override
    {
        return SessionCount.load(std::memory_order_acquire);
    }

private:
    mutable std::mutex                                                                Mutex;
    std::atomic<bool>                                                                 bAccepting{ false };
    std::atomic<std::size_t>                                                          SessionCount{ 0 };
    std::vector<std::unique_ptr<Maho::WorldPartitionDetail::CWorldPartitionSession>>  Sessions;
    std::size_t                                                                       NextSessionId = 0;
};

} // namespace

MAHO_IMPLEMENT_MODULE(FWorldPartitionModule, "WorldPartition", nullptr)
