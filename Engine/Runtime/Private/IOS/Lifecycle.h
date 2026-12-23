#pragma once

#include <Runtime/Platform/IOSLifecycle.h>
#include <array>
#include <condition_variable>
#include <memory>
#include <mutex>

namespace Maho::IOS::Detail
{
// One process, one C++ consumer, at most one connected UIWindowScene.
// Only UIKit produces scene transitions. No UIKit pointers cross this boundary.
class FLifecycle
{
public:
    using FBytes = std::shared_ptr<const std::vector<std::byte>>;

    bool Begin()
    {
        std::lock_guard lock(Mutex);
        if (Launched || State.ExitRequested)
            return false;
        Launched = true;
        return true;
    }

    FLifecycleState Snapshot() const
    {
        std::lock_guard lock(Mutex);
        return State;
    }

    void Connect(const FWindowMetrics& metrics, std::span<const std::byte> initial)
    {
        const auto incoming = Copy(initial);
        std::lock_guard lock(Mutex);
        if (State.ExitRequested)
            return;
        if (State.HasWindow)
            DisconnectLocked();
        State.HasWindow = true;
        ++State.WindowGeneration;
        State.Metrics = metrics;
        // A live process may have a newer value (or an explicit clear) than
        // the activity UIKit serialized when the scene went into the background.
        if (!AppPublished && incoming)
            Published = incoming;
        Restored = State.WindowGeneration == 1 ? incoming : Published;
        Enqueue(EEventType::WindowCreated);
        if (Restored)
            Enqueue(EEventType::StateRestored);
    }

    void Resize(const FWindowMetrics& metrics)
    {
        std::lock_guard lock(Mutex);
        if (!State.HasWindow || State.ExitRequested || State.Metrics == metrics)
            return;
        State.Metrics = metrics;
        Enqueue(EEventType::WindowResized);
    }

    void Notify(EEventType type)
    {
        using enum EEventType;
        std::lock_guard lock(Mutex);
        if (State.Terminating || (State.ExitRequested && type != Terminating))
            return;
        switch (type)
        {
        case Foreground:
            if (!State.HasWindow || State.Foreground) return;
            State.Foreground = true;
            break;
        case Active:
            if (!State.HasWindow || State.Active) return;
            State.Foreground = State.Active = true;
            break;
        case Inactive:
            if (!State.Active) return;
            State.Active = false;
            break;
        case Background:
            if (!State.Foreground) return;
            State.Foreground = State.Active = false;
            break;
        case WindowDestroyed:
            if (State.HasWindow) DisconnectLocked();
            return;
        case LowMemory: break;
        case ExitRequested:
            State.ExitRequested = true;
            break;
        case Terminating:
            State.ExitRequested = State.Terminating = true;
            State.Foreground = State.Active = State.HasWindow = false;
            State.Metrics = {};
            break;
        default: return;
        }
        Enqueue(type);
    }

    bool Wait(FEvent& event, std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(Mutex);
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

    // Encrypted scene data can become accessible only after the device unlocks.
    void RestoreLater(std::span<const std::byte> bytes)
    {
        auto incoming = Copy(bytes);
        std::lock_guard lock(Mutex);
        if (State.ExitRequested || !State.HasWindow || !incoming || Restored ||
            (AppPublished && (!Published || State.WindowGeneration > 1)))
            return;
        // Report delayed input independently from the app's next outgoing save.
        Restored = incoming;
        if (!AppPublished)
            Published = incoming;
        Enqueue(EEventType::StateRestored);
    }

    FBytes RestoredBytes() const
    {
        std::lock_guard lock(Mutex);
        return Restored;
    }

    bool Publish(std::span<const std::byte> bytes)
    {
        if (bytes.size() > MaxSavedStateSize)
            return false;
        auto copy = Copy(bytes);
        if (!bytes.empty() && !copy)
            return false;
        std::lock_guard lock(Mutex);
        if (State.ExitRequested)
            return false;
        AppPublished = true;
        Published.swap(copy);
        return true;
    }

    // Never ask the application thread to run synchronously during suspension.
    FBytes Capture()
    {
        std::lock_guard lock(Mutex);
        if (!State.ExitRequested)
            Enqueue(EEventType::SaveState);
        return Published;
    }

private:
    static FBytes Copy(std::span<const std::byte> data)
    {
        if (data.empty() || data.size() > MaxSavedStateSize)
            return {};
        try { return std::make_shared<const std::vector<std::byte>>(data.begin(), data.end()); }
        catch (const std::bad_alloc&) { return {}; }
    }

    void DisconnectLocked()
    {
        State.Foreground = State.Active = State.HasWindow = false;
        State.Metrics = {};
        Restored.reset();
        Enqueue(EEventType::WindowDestroyed);
    }

    void Enqueue(EEventType type)
    {
        if (Count == Events.size())
        {
            Head = 0;
            Count = 1;
            Events[0] = {EEventType::Resync, State};
        }
        Events[(Head + Count) % Events.size()] = {type, State};
        ++Count;
        Available.notify_one();
    }

    mutable std::mutex Mutex;
    std::condition_variable Available;
    FLifecycleState State;
    bool Launched = false;
    bool AppPublished = false;
    FBytes Published, Restored;
    std::array<FEvent, 128> Events{};
    std::size_t Head = 0, Count = 0;
};
} // namespace Maho::IOS::Detail
