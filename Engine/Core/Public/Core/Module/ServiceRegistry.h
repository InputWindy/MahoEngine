#pragma once

#include <Core/Base/Export.h>

#include <atomic>
#include <cstddef>
#include <memory>
#include <string_view>
#include <utility>

namespace Maho
{
// A move-only borrow, not an owning pointer to the service. Never retain the
// pointer/reference obtained through it beyond the lease. No weak re-acquisition.
template<class T>
class TServiceLease
{
public:
    TServiceLease() = default;
    TServiceLease(TServiceLease&&) noexcept = default;
    TServiceLease& operator=(TServiceLease&&) noexcept = default;
    explicit operator bool() const noexcept { return bool(Token); }
    T* operator->() const noexcept { return static_cast<T*>(Token.get()); }
    T& operator*() const noexcept { return *operator->(); }
    void Reset() noexcept { Token.reset(); }

private:
    friend class FServiceRegistry;
    explicit TServiceLease(std::shared_ptr<void> token) : Token(std::move(token)) {}
    std::shared_ptr<void> Token;
};

// A registry owns its index, never the service objects. Each module receives a
// view of the same index that can revoke only its own registrations.
class FServiceRegistry
{
public:
    CORE_API FServiceRegistry();
    CORE_API ~FServiceRegistry();
    FServiceRegistry(const FServiceRegistry&) = delete;
    FServiceRegistry& operator=(const FServiceRegistry&) = delete;

    CORE_API bool RegisterRaw(std::string_view Name, void* Instance);
    CORE_API bool UnregisterRaw(std::string_view Name, void* Expected = nullptr);
    [[nodiscard]] CORE_API std::size_t Count() const;
    CORE_API void Clear();

    template<class T>
    bool Register(T* Instance) { return RegisterRaw(Key<T>(), Instance); }
    template<class T>
    bool Unregister(T* Expected = nullptr) { return UnregisterRaw(Key<T>(), Expected); }
    template<class T>
    [[nodiscard]] TServiceLease<T> Acquire() const { return TServiceLease<T>(AcquireRaw(Key<T>())); }

private:
    friend struct FModuleContext;
    friend class FModuleManager;
    struct FImpl;
    explicit CORE_API FServiceRegistry(FImpl* Shared);
    [[nodiscard]] CORE_API std::shared_ptr<void> AcquireRaw(std::string_view Name) const;
    void CloseAdmission();
    bool IsDrained() const noexcept { return Drained.load(std::memory_order_acquire); }

    std::atomic<bool> Drained{false};
    std::shared_ptr<void> Admission;
    FImpl* Index;
    bool OwnsIndex;

    // Like Maho2's TypeToken, the key is a compiler spelling, local to the build.
    // The index copies the spelling so no key refers to an unloaded image.
    template<class T>
    static constexpr std::string_view Key() noexcept
    {
#if defined(_MSC_VER)
        return __FUNCSIG__;
#else
        return __PRETTY_FUNCTION__;
#endif
    }
};

// Register plugin services only on the view supplied by FModuleContext.
// Direct registration on the root is reserved for host-owned services.
[[nodiscard]] CORE_API FServiceRegistry& GetServiceRegistry();

template<class T>
[[nodiscard]] TServiceLease<T> GetService() { return GetServiceRegistry().Acquire<T>(); }
} // namespace Maho
