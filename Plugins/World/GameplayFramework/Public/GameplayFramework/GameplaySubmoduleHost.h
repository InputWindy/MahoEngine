// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief World-scoped lazy-initialized submodule host (`IGameplaySubmodule` + `FGameplaySubmoduleHost`)
///        owned by `TGameplayFramework`.
///
/// Architectural Model (Zero `static` Global Singletons):
///   - Match / World-scoped gameplay state (e.g., MapGrid, FogOfWar, FactionEconomy, AIDirector,
///     SimEventBus) must NEVER live in C++ `static` globals or application-wide `IModule` members,
///     which leak across matches and break multi-world isolation (e.g., live match + headless replay).
///   - Instead, projects split each cohesive state domain into an `IGameplaySubmodule` implementation
///     and register lazy factories via `RegisterLazy<TInterface>(Factory)` on `TGameplayFramework`
///     (or its `FGameplaySubmoduleHost`).
///   - Lazy materialization: unregistered or unrequested submodules incur ZERO heap allocation and
///     ZERO construction cost (e.g., an AI submodule is never constructed in replay/no-AI modes).
///   - Strict lifecycle coupling (R0-3 / R1-9):
///     `TGameplayFramework::Shutdown()` detaches all `IGameplayFeature`s in reverse order FIRST,
///     then shuts down and destroys all materialized submodules in exact reverse creation order,
///     and only afterwards destroys engine mechanism instances and releases `TServiceLease`s.
#pragma once

#include <Runtime/Async/TypeToken.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Maho
{

struct FGameplayContext;

/// @brief Base contract for a World-scoped, lazily materialized gameplay submodule hosted inside
///        `TGameplayFramework`.
class IGameplaySubmodule
{
public:
    virtual ~IGameplaySubmodule() = default;

    /// @brief Diagnostic name for this submodule.
    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

    /// @brief Called once immediately after lazy construction. Return `false` to abort activation
    ///        (the partially initialized instance will be destroyed immediately without invoking
    ///        `OnShutdown`, matching R0-3 partial initialization semantics).
    virtual bool OnInit(const FGameplayContext& Context)
    {
        (void)Context;
        return true;
    }

    /// @brief Called once during `TGameplayFramework::Shutdown()` in exact reverse creation order,
    ///        after all `IGameplayFeature::OnDetach()` calls and while engine services are still live.
    virtual void OnShutdown(const FGameplayContext& Context) noexcept
    {
        (void)Context;
    }
};

/// @brief World-scoped lazy submodule container owned by `TGameplayFramework`.
///
/// Ownership & Threading Contract:
///   - Owned exclusively by one `TGameplayFramework` instance; multiple frameworks are 100% isolated.
///   - Registration (`RegisterLazy`) may happen before or after `TGameplayFramework::Initialize()`.
///   - First `Require<T>()` materializes the submodule on the framework's driving thread, detects
///     cyclic `OnInit` dependencies cleanly (returning `nullptr`), and records exact creation order.
///   - `ShutdownAll()` tears down materialized submodules in exact reverse creation order while
///     clearing active instances (factories may optionally be retained or cleared by `ResetAll()`).
class FGameplaySubmoduleHost
{
public:
    using FFactoryFn = std::function<std::unique_ptr<IGameplaySubmodule>()>;

    FGameplaySubmoduleHost() = default;
    ~FGameplaySubmoduleHost() = default;

    FGameplaySubmoduleHost(const FGameplaySubmoduleHost&) = delete;
    FGameplaySubmoduleHost& operator=(const FGameplaySubmoduleHost&) = delete;

    /// @brief Registers a lazy factory for interface type `TInterface` (must derive from `IGameplaySubmodule`).
    ///        Returns `false` if `Factory` is empty or `TInterface` is already registered.
    template <typename TInterface, typename TFactory>
        requires std::derived_from<TInterface, IGameplaySubmodule>
              && std::invocable<TFactory&>
    bool RegisterLazy(TFactory&& Factory)
    {
        const void* Key = TypeToken<TInterface>();
        if (Slots.find(Key) != Slots.end())
        {
            return false;
        }
        FSlot Slot{};
        Slot.Factory = [Fn = std::forward<TFactory>(Factory)]() mutable -> std::unique_ptr<IGameplaySubmodule>
        {
            return std::unique_ptr<IGameplaySubmodule>(Fn());
        };
        if (!Slot.Factory)
        {
            return false;
        }
        Slots.emplace(Key, std::move(Slot));
        return true;
    }

    /// @brief Convenience overload registering a default- or args-constructible concrete `TImpl` for `TInterface`.
    template <typename TInterface, typename TImpl = TInterface, typename... TArgs>
        requires std::derived_from<TInterface, IGameplaySubmodule>
              && std::derived_from<TImpl, TInterface>
              && std::constructible_from<TImpl, std::decay_t<TArgs>...>
    bool RegisterLazyType(TArgs&&... Args)
    {
        return RegisterLazy<TInterface>(
            [Captured = std::make_tuple(std::forward<TArgs>(Args)...)]() mutable -> std::unique_ptr<TInterface>
            {
                return std::apply(
                    [](auto&... Unpacked) -> std::unique_ptr<TInterface>
                    {
                        return std::make_unique<TImpl>(Unpacked...);
                    },
                    Captured);
            });
    }

    /// @brief Returns `true` if a factory has been registered for `TInterface`.
    template <typename TInterface>
        requires std::derived_from<TInterface, IGameplaySubmodule>
    [[nodiscard]] bool IsRegistered() const noexcept
    {
        return Slots.find(TypeToken<TInterface>()) != Slots.end();
    }

    /// @brief Returns `true` if `TInterface` has already been lazily constructed and initialized.
    template <typename TInterface>
        requires std::derived_from<TInterface, IGameplaySubmodule>
    [[nodiscard]] bool IsMaterialized() const noexcept
    {
        const auto It = Slots.find(TypeToken<TInterface>());
        return (It != Slots.end()) && (It->second.Instance != nullptr);
    }

    /// @brief Non-triggering lookup: returns the live instance if already materialized, else `nullptr`.
    template <typename TInterface>
        requires std::derived_from<TInterface, IGameplaySubmodule>
    [[nodiscard]] TInterface* TryGet() noexcept
    {
        const auto It = Slots.find(TypeToken<TInterface>());
        if (It == Slots.end() || It->second.Instance == nullptr)
        {
            return nullptr;
        }
        return static_cast<TInterface*>(It->second.Instance.get());
    }

    template <typename TInterface>
        requires std::derived_from<TInterface, IGameplaySubmodule>
    [[nodiscard]] const TInterface* TryGet() const noexcept
    {
        const auto It = Slots.find(TypeToken<TInterface>());
        if (It == Slots.end() || It->second.Instance == nullptr)
        {
            return nullptr;
        }
        return static_cast<const TInterface*>(It->second.Instance.get());
    }

    /// @brief Lazy-materializing lookup: if `TInterface` is already live, returns it; otherwise
    ///        constructs it via its registered factory, calls `OnInit(Context)`, records creation order,
    ///        and returns it. Returns `nullptr` if unregistered, shutting down, cyclic, or `OnInit` fails.
    template <typename TInterface>
        requires std::derived_from<TInterface, IGameplaySubmodule>
    [[nodiscard]] TInterface* Require()
    {
        if (bShuttingDown || !ContextBuilder)
        {
            return nullptr;
        }

        const void* Key = TypeToken<TInterface>();
        auto It = Slots.find(Key);
        if (It == Slots.end())
        {
            return nullptr;
        }

        FSlot& Slot = It->second;
        if (Slot.Instance != nullptr)
        {
            return static_cast<TInterface*>(Slot.Instance.get());
        }
        if (Slot.bInitializing || !Slot.Factory)
        {
            // Reject cyclic OnInit dependency cleanly.
            return nullptr;
        }

        Slot.bInitializing = true;
        std::unique_ptr<IGameplaySubmodule> Created = Slot.Factory();
        if (!Created)
        {
            Slot.bInitializing = false;
            return nullptr;
        }

        const FGameplayContext Ctx = ContextBuilder();
        bool bInitOk = false;
        try
        {
            bInitOk = Created->OnInit(Ctx);
        }
        catch (...)
        {
            bInitOk = false;
        }
        Slot.bInitializing = false;

        if (!bInitOk)
        {
            // Partial init failed: destroy without invoking OnShutdown (R0-3).
            Created.reset();
            return nullptr;
        }

        IGameplaySubmodule* Raw = Created.get();
        Slot.Instance           = std::move(Created);
        CreationOrder.push_back(Key);
        return static_cast<TInterface*>(Raw);
    }

    [[nodiscard]] std::size_t GetRegisteredCount() const noexcept { return Slots.size(); }
    [[nodiscard]] std::size_t GetMaterializedCount() const noexcept { return CreationOrder.size(); }

    /// @brief Internal hook used by `TGameplayFramework` to bind live context construction.
    void BindContextBuilder(std::function<FGameplayContext()> InBuilder) noexcept
    {
        ContextBuilder = std::move(InBuilder);
        bShuttingDown  = false;
    }

    /// @brief Tears down all materialized submodules in exact reverse creation order while keeping
    ///        registered lazy factories intact (or call `ClearFactories()` to remove registrations too).
    void ShutdownMaterialized(const FGameplayContext& Context) noexcept
    {
        bShuttingDown = true;
        for (auto It = CreationOrder.rbegin(); It != CreationOrder.rend(); ++It)
        {
            const auto SlotIt = Slots.find(*It);
            if (SlotIt != Slots.end() && SlotIt->second.Instance != nullptr)
            {
                try
                {
                    SlotIt->second.Instance->OnShutdown(Context);
                }
                catch (...)
                {
                }
                SlotIt->second.Instance.reset();
            }
        }
        CreationOrder.clear();
        ContextBuilder = nullptr;
        bShuttingDown  = false;
    }

    /// @brief Removes all registered factories (only safe after `ShutdownMaterialized()`).
    void ClearFactories() noexcept
    {
        Slots.clear();
        CreationOrder.clear();
    }

private:
    struct FSlot
    {
        FFactoryFn                          Factory;
        std::unique_ptr<IGameplaySubmodule> Instance;
        bool                                bInitializing = false;
    };

    std::unordered_map<const void*, FSlot> Slots;
    std::vector<const void*>               CreationOrder;
    std::function<FGameplayContext()>      ContextBuilder;
    bool                                   bShuttingDown = false;
};

} // namespace Maho
