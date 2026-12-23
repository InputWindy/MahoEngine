#pragma once

#include <Runtime/Async/WorkerPool.h>
#include <Runtime/Async/UniqueFunction.h>
#include <Core/HAL/Thread.h>
#include <Core/Diagnostics/Assertion.h>
#include <list>
#include <mutex>
#include <string>
#include <thread>

namespace Maho::Detail
{
// Host backend only. WorkerPool handles scheduling, ThreadedServer handles
// serialization. The engine owns all physical threads through this pool.
class FThreadPool
{
public:
    explicit FThreadPool(unsigned workers) : Workers(*this, workers) {}

    using FThread = std::list<std::thread>::iterator;

    FThread Start(std::string name, FTaskCallable run)
    {
        std::lock_guard lock(Mutex);
        return Threads.emplace(Threads.end(), [name = std::move(name), run = std::move(run)]() mutable noexcept {
            try
            {
                std::error_code ec;
                (void)HAL::SetCurrentThreadName(name, ec);
            }
            catch (...) {} // Naming is best effort.
            // Business exceptions are handled at the task boundary. Losing
            // a scheduler loop would otherwise leave admitted work stranded.
            try { run(); }
            catch (...) { ReportFatal("Unhandled engine scheduler exception"); }
        });
    }

    // Each lease is returned exactly once by its scheduler. A joining thread
    // must never hold the pool mutex while running a user callback to completion.
    void Join(FThread thread) noexcept
    {
        std::thread joining;
        {
            std::lock_guard lock(Mutex);
            joining = std::move(*thread);
            Threads.erase(thread);
        }
        MAHO_VERIFY(joining.get_id() != std::this_thread::get_id());
        joining.join();
    }

private:
    std::mutex Mutex;
    std::list<std::thread> Threads;

public:
    FWorkerPool Workers; // destroyed before the registry
};
} // namespace Maho::Detail
