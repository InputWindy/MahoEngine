// Copyright (c) 2026 Maho Engine contributors.
/// World-local submodules are constructed on first use. Shutdown detaches features before
/// stopping submodules, with the ECS registry still alive.
#pragma once

#include <Runtime/Async/TypeToken.h>

#include <concepts>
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

// A factory is reusable across world initializations. Enforce the registered interface
// before type erasure so that lookup by TypeToken can safely recover it without RTTI.
template <typename TInterface, typename TFactory>
concept CGameplaySubmoduleFactory = std::derived_from<TInterface, IGameplaySubmodule>
    && std::copy_constructible<std::decay_t<TFactory>>
    && std::is_invocable_r_v<std::unique_ptr<TInterface>, std::decay_t<TFactory>&>;

/// @brief World-scoped lazy submodule container owned by `TGameplayFramework`.
///
/// Ownership & Threading Contract:
///   - Owned exclusively by one `TGameplayFramework` instance; multiple frameworks are 100% isolated.
///   - Registration (`RegisterLazy`) may happen before or after `TGameplayFramework::Initialize()`.
///   - First `Require<T>()` materializes the submodule on the framework's driving thread, detects
///     cyclic `OnInit` dependencies cleanly (returning `nullptr`), and records exact creation order.
///   - `ShutdownMaterialized()` destroys initialized instances in reverse completion order.
///     Factories survive restarts. Their captures must outlive registration. Clear factories
///     while stopped before releasing any captured object or unloading its supplying module.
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
        requires CGameplaySubmoduleFactory<TInterface, TFactory>
    bool RegisterLazy(TFactory&& Factory)
    {
        if (bShuttingDown) { return false; }
        const void* Key = TypeToken<TInterface>();
        if (Slots.contains(Key)) { return false; }
        FSlot Slot{};
        Slot.Factory = std::forward<TFactory>(Factory);
        return Slot.Factory && Slots.try_emplace(Key, std::move(Slot)).second;
    }

    /// @brief Convenience overload registering a default- or args-constructible concrete `TImpl` for `TInterface`.
    template <typename TInterface, typename TImpl = TInterface, typename... TArgs>
        requires std::derived_from<TInterface, IGameplaySubmodule>
              && std::derived_from<TImpl, TInterface>
              && (std::copy_constructible<std::decay_t<TArgs>> && ...)
              && std::constructible_from<TImpl, std::decay_t<TArgs>&...>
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
    ///        and returns it. Returns null on invalid use, cycle, factory or initialization failure.
    ///        Failed attempts can retry. Successfully created dependencies remain world-owned.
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

        // Registration from a factory or OnInit may rehash Slots. Only the reference
        // to the node survives that operation. Erasure is disabled while attached.
        return Materialize<TInterface>(Key, Slot, ContextBuilder);
    }

    [[nodiscard]] bool IsInitializing() const noexcept { return InitializationDepth != 0; }
    [[nodiscard]] std::size_t GetRegisteredCount() const noexcept { return Slots.size(); }
    [[nodiscard]] std::size_t GetMaterializedCount() const noexcept { return CreationOrder.size(); }

    /// @brief Internal hook used by `TGameplayFramework` to bind live context construction.
    void BindContextBuilder(std::function<FGameplayContext()> InBuilder) noexcept
    {
        if (IsInitializing() || bShuttingDown || ContextBuilder) { return; }
        ContextBuilder = std::move(InBuilder);
    }

    /// @brief Tears down all materialized submodules in exact reverse creation order while keeping
    ///        registered lazy factories intact (or call `ClearFactories()` to remove registrations too).
    void ShutdownMaterialized(const FGameplayContext& Context) noexcept
    {
        if (IsInitializing() || bShuttingDown) { return; }
        bShuttingDown = true;
        for (auto It = CreationOrder.rbegin(); It != CreationOrder.rend(); ++It)
        {
            const auto SlotIt = Slots.find(*It);
            if (SlotIt != Slots.end() && SlotIt->second.Instance != nullptr)
            {
                SlotIt->second.Instance->OnShutdown(Context);
                SlotIt->second.Instance.reset();
            }
        }
        CreationOrder.clear();
        ContextBuilder = nullptr;
        bShuttingDown  = false;
    }

    /// @brief Removes all registered factories (only safe after `ShutdownMaterialized()`).
    bool ClearFactories() noexcept
    {
        if (ContextBuilder || IsInitializing() || bShuttingDown) { return false; }
        bShuttingDown = true;
        Slots.clear();
        bShuttingDown = false;
        return true;
    }

private:
    struct FSlot
    {
        FFactoryFn                          Factory;
        std::unique_ptr<IGameplaySubmodule> Instance;
        bool                                bInitializing = false;
    };

    template <typename TInterface, typename TBuilder>
    TInterface* Materialize(const void* Key, FSlot& Slot, const TBuilder& BuildContext)
    {
        struct FInitGuard
        {
            FSlot& Active;
            std::size_t& Depth;
            ~FInitGuard() { Active.bInitializing = false; --Depth; }
        };
        Slot.bInitializing = true;
        ++InitializationDepth;
        FInitGuard Guard{Slot, InitializationDepth};
        try
        {
            auto Created = Slot.Factory();
            if (!Created) { return nullptr; }
            const auto Context = BuildContext();
            if (!Created->OnInit(Context)) { return nullptr; }
            try { CreationOrder.push_back(Key); }
            catch (...)
            {
                // OnInit succeeded, so even failure to publish requires a matching stop.
                Created->OnShutdown(Context);
                return nullptr;
            }
            Slot.Instance = std::move(Created);
            return static_cast<TInterface*>(Slot.Instance.get());
        }
        catch (...) { return nullptr; }
    }

    std::unordered_map<const void*, FSlot> Slots;
    std::vector<const void*>               CreationOrder;
    std::function<FGameplayContext()>      ContextBuilder;
    std::size_t                            InitializationDepth = 0;
    bool                                   bShuttingDown = false;
};

} // namespace Maho
