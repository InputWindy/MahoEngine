#include <Runtime/Async/AsyncHost.h>
#include <Runtime/Async/ThreadPool.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>

namespace Maho
{
namespace
{
// One frame ledger and graph per owner. The physical threads are shared.
// All lifecycle calls and task-system submissions are serialized by the host.
class FContext final : public IAsyncContext
{
public:
    explicit FContext(Detail::FThreadPool& pool) : Pool(pool), System(pool.Workers) {}

    FTaskSystem& TaskSystem() noexcept override { return System; }
    const FWorkerPool& WorkerPool() noexcept override { return Pool.Workers; }
    bool IsAccepting() const noexcept override { return !(Posts.load() & Closed); }

    bool RegisterMailbox(std::weak_ptr<Detail::IMailbox> box) override
    {
        std::lock_guard lock(Mutex);
        if (!IsAccepting())
            return false;
        if (Mailboxes.size() >= NextPrune)
        {
            std::erase_if(Mailboxes, [](const auto& entry) { return entry.expired(); });
            NextPrune = 2 * Mailboxes.size() + 16;
        }
        Mailboxes.push_back(std::move(box));
        return true;
    }

    void Close() noexcept
    {
        Posts.fetch_or(Closed);
        System.Close();
    }

    EModuleStopStatus Poll() noexcept
    {
        Close();
        std::unique_lock lock(Mutex, std::try_to_lock);
        if (!lock)
            return EModuleStopStatus::Pending;
        if (!CleanupDone && !CleanupThread)
        {
            // First Push and close synchronize on Mutex. No new registration
            // can succeed while FinishWork traverses the list.
            if (Mailboxes.empty() && System.IsDrained())
                return Posts.load() == Closed ? EModuleStopStatus::Ready : EModuleStopStatus::Pending;

            // A provider may occupy the only worker until its consumers
            // stop. Help just this graph, then destroy its mail away from Poll.
            try { CleanupThread.emplace(Pool.Start("MahoDrain", [this] { FinishWork(); })); }
            catch (...) { return EModuleStopStatus::Failed; }
        }
        return CleanupDone ? EModuleStopStatus::Ready : EModuleStopStatus::Pending;
    }

    void Drain() noexcept
    {
        Close();
        std::unique_lock lock(Mutex);
        if (CleanupThread)
        {
            const auto thread = *CleanupThread;
            CleanupThread.reset();
            lock.unlock();
            Pool.Join(thread);
            return;
        }
        if (CleanupDone)
            return;
        lock.unlock();
        FinishWork();
    }

private:
    void FinishWork()
    {
        System.Wait();
        for (auto pending = Posts.load(); pending != Closed; pending = Posts.load())
            Posts.wait(pending);
        for (const auto& weak : Mailboxes)
            if (auto inbox = weak.lock())
                inbox->Close();
        // Release even weak references before the defining DLL can be unloaded.
        Mailboxes.clear();
        std::lock_guard lock(Mutex);
        CleanupDone = true;
    }

    Detail::FThreadPool& Threads() noexcept override { return Pool; }

    // Admission and the count share one atomic, so a concurrent Post cannot
    // slip between the final zero check and the closing of a module.
    bool BeginPost() noexcept override
    {
        auto current = Posts.load();
        while (!(current & Closed))
            if (Posts.compare_exchange_weak(current, current + 1))
                return true;
        return false;
    }

    void EndPost() noexcept override
    {
        if (Posts.fetch_sub(1) == Closed + 1)
            Posts.notify_all();
    }

    static constexpr std::uint64_t Closed = std::uint64_t{1} << 63;
    Detail::FThreadPool& Pool;
    FTaskSystem System;
    std::atomic<std::uint64_t> Posts{0};
    std::mutex Mutex;
    std::vector<std::weak_ptr<Detail::IMailbox>> Mailboxes;
    std::size_t NextPrune = 16;
    std::optional<Detail::FThreadPool::FThread> CleanupThread;
    bool CleanupDone = false;
};

class FAsyncHost final : public IAsyncHost
{
public:
    FAsyncHost(unsigned workers, std::span<const FModuleSource> modules)
        : Pool(workers), Application(Pool)
    {
        for (const auto& module : modules)
        {
            if (!module.ExpectedName || !*module.ExpectedName ||
                !Modules.try_emplace(module.ExpectedName, Pool).second)
                throw std::invalid_argument("Missing or duplicate async module name");
        }
    }

    ~FAsyncHost() override
    {
        Application.Close();
        for (auto& [name, owner] : Modules)
            owner.Close();
        Application.Drain();
        for (auto& [name, owner] : Modules)
            owner.Drain();
    }

    IAsyncContext& Project() noexcept override { return Application; }
    void DrainProject() noexcept override { Application.Drain(); }

    IAsyncContext* ForModule(std::string_view name) noexcept override
    {
        auto it = Modules.find(name);
        return it == Modules.end() ? nullptr : &it->second;
    }

    EModuleStopStatus PollStop(std::string_view name) noexcept override
    {
        auto it = Modules.find(name);
        return it == Modules.end() ? EModuleStopStatus::Failed : it->second.Poll();
    }

private:
    Detail::FThreadPool Pool;
    FContext Application;
    std::map<std::string, FContext, std::less<>> Modules;
};
} // namespace

std::unique_ptr<IAsyncHost> CreateAsyncHost(unsigned workers, std::span<const FModuleSource> modules)
{
    return std::make_unique<FAsyncHost>(workers, modules);
}
} // namespace Maho
