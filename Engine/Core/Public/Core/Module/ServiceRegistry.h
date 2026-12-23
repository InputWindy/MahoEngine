#pragma once

#include <Core/Base/Export.h>

#include <cstddef>
#include <string_view>

namespace Maho
{
// A registry owns its index, never the service objects. Each module receives a
// view of the same index that can revoke only its own registrations.
class CORE_API FServiceRegistry
{
public:
    FServiceRegistry();
    ~FServiceRegistry();
    FServiceRegistry(const FServiceRegistry&) = delete;
    FServiceRegistry& operator=(const FServiceRegistry&) = delete;

    bool RegisterRaw(std::string_view Name, void* Instance);
    bool UnregisterRaw(std::string_view Name, void* Expected = nullptr);
    [[nodiscard]] void* FindRaw(std::string_view Name) const;
    [[nodiscard]] std::size_t Count() const;
    void Clear();

    template<class T>
    bool Register(T* Instance) { return RegisterRaw(Key<T>(), Instance); }
    template<class T>
    bool Unregister(T* Expected = nullptr) { return UnregisterRaw(Key<T>(), Expected); }
    template<class T>
    [[nodiscard]] T* Find() const { return static_cast<T*>(FindRaw(Key<T>())); }

private:
    friend struct FModuleContext;
    struct FImpl;
    explicit FServiceRegistry(FImpl* Shared);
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

[[nodiscard]] CORE_API FServiceRegistry& GetServiceRegistry();

template<class T>
[[nodiscard]] T* GetService() { return GetServiceRegistry().Find<T>(); }
} // namespace Maho
