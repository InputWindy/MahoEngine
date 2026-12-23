#pragma once

#include <Runtime/Platform/AndroidLifecycle.h>
#include <array>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace Maho::Android::Detail
{
// One producer (App Glue), one application thread. Exit can be requested by
// either side. No Activity, window or saved bytes are shared across instances.
class FLifecycle
{
public:
    // Called before processing any command. Glue frees its original on Resume.
    void Restore(std::span<const std::byte> initial)
    {
        if (!initial.empty() && initial.size() <= MaxSavedStateSize)
        {
            Original.assign(initial.begin(), initial.end());
            Published = Original;
        }
    }

    std::span<const std::byte> Restored() const noexcept { return Original; }

    bool Publish(std::span<const std::byte> bytes)
    {
        if (bytes.size() > MaxSavedStateSize)
            return false;
        std::vector<std::byte> copy;
        if (!bytes.empty())
            copy.assign(bytes.begin(), bytes.end());
        std::lock_guard lock(StateMutex);
        if (State.Destroyed)
            return false;
        Published.swap(copy);
        return true;
    }

    // NDK app glue transfers this malloc allocation to Android. Do not hand
    // out the application buffer or wait for the next tick of its main loop.
    void* CopyForAndroid(std::size_t& size)
    {
        std::lock_guard lock(StateMutex);
        size = 0;
        if (Published.empty())
            return nullptr;
        void* result = std::malloc(Published.size());
        if (result)
        {
            size = Published.size();
            std::memcpy(result, Published.data(), size);
        }
        return result;
    }

    FLifecycleState Snapshot() const
    {
        std::lock_guard lock(StateMutex);
        return State;
    }

    // Only the first Resume of this instance starts the application.
    bool Notify(EEventType type, ANativeWindow* window = nullptr)
    {
        using enum EEventType;
        bool launch = false;
        std::unique_lock lock(StateMutex);
        if (State.Destroyed || (type == ExitRequested && State.ExitRequested))
            return false;
        switch (type)
        {
        case Start: State.Started = true; break;
        case Resume:
            State.Started = State.Resumed = true;
            launch = !Launched && !State.ExitRequested;
            Launched |= launch;
            break;
        case Pause: State.Resumed = false; break;
        case Stop: State.Started = State.Resumed = State.Focused = false; break;
        case FocusGained: State.Focused = true; break;
        case FocusLost: State.Focused = false; break;
        case WindowCreated:
            if (!window)
                return false;
            Window = window;
            State.HasWindow = true;
            ++State.WindowGeneration;
            break;
        case WindowDestroyed:
            Window = nullptr;
            State.HasWindow = false;
            break;
        case ExitRequested:
            State.ExitRequested = true;
            break;
        case Destroy:
            Window = nullptr;
            State.Started = State.Resumed = State.Focused = State.HasWindow = false;
            State.ExitRequested = State.Destroyed = true;
            break;
        default: break;
        }
        Enqueue(type);
        lock.unlock();
        Available.notify_one();
        if (type == WindowDestroyed || type == Destroy)
        {
            // New borrows see null. Drain an in-flight borrow before glue
            // acknowledges TERM_WINDOW and the UI thread releases its surface.
            std::lock_guard drain(BorrowMutex);
        }
        return launch;
    }

    bool VisitWindow(const std::function<void(ANativeWindow*)>& visitor)
    {
        if (!visitor)
            return false;
        std::lock_guard borrow(BorrowMutex);
        ANativeWindow* current;
        {
            std::lock_guard lock(StateMutex);
            if (!Window || State.ExitRequested)
                return false;
            current = Window;
        }
        visitor(current);
        return true;
    }

    bool Wait(FEvent& event, std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(StateMutex);
        const auto ready = [&] { return Count || State.ExitRequested; };
        if (!ready())
        {
            if (timeout == (std::chrono::milliseconds::max)())
                Available.wait(lock, ready);
            else if (timeout.count() > 0)
                Available.wait_for(lock, timeout, ready);
        }
        if (!Count)
            return false;
        event = Events[Head];
        Head = (Head + 1) % Events.size();
        --Count;
        return true;
    }

private:
    void Enqueue(EEventType type)
    {
        // Keep glue bounded even when the application never polls. No allocations
        // in callbacks for window resizing or memory pressure.
        if (Count == Events.size())
        {
            Head = 0;
            Count = 1;
            Events[0] = {EEventType::Resync, State};
        }
        Events[(Head + Count) % Events.size()] = {type, State};
        ++Count;
    }

    mutable std::mutex StateMutex;
    std::mutex BorrowMutex;
    std::condition_variable Available;
    FLifecycleState State;
    bool Launched = false;
    ANativeWindow* Window = nullptr;
    std::array<FEvent, 128> Events{};
    std::size_t Head = 0;
    std::size_t Count = 0;
    std::vector<std::byte> Original;
    std::vector<std::byte> Published;
};
} // namespace Maho::Android::Detail
