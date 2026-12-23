// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace Maho
{
// IDs are meaningful only within one pool instance. Do not persist them.
struct FName
{
    std::uint32_t Id = 0;

    [[nodiscard]] constexpr bool IsNone() const noexcept { return Id == 0; }
    [[nodiscard]] constexpr bool operator==(const FName&) const noexcept = default;
    [[nodiscard]] constexpr bool operator<(const FName& Other) const noexcept { return Id < Other.Id; }
};

inline constexpr FName KNameNone{};

// Synchronous and thread-safe, including on existing leases during stop.
// Standard allocation and synchronization exceptions may propagate.
class INamePool
{
protected:
    virtual ~INamePool() = default;

public:
    // Exact byte equality. Empty input and exhausted IDs yield KNameNone.
    [[nodiscard]] virtual FName Intern(std::string_view Text) = 0;
    // Unknown IDs yield an empty view. Views survive insertion, but must
    // never be used beyond the lease through which they were obtained.
    [[nodiscard]] virtual std::string_view Resolve(FName Name) const = 0;
    [[nodiscard]] virtual std::size_t Count() const = 0; // excludes KNameNone
};

[[nodiscard]] inline TServiceLease<INamePool> GetNamePool(const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<INamePool>();
}

[[nodiscard]] inline FName MakeName(std::string_view Text, const FServiceRegistry& Services = GetServiceRegistry())
{
    auto Pool = GetNamePool(Services);
    return Pool ? Pool->Intern(Text) : KNameNone;
}

// The helper releases its lease before returning, so the result owns its bytes.
[[nodiscard]] inline std::string NameToString(FName Name, const FServiceRegistry& Services = GetServiceRegistry())
{
    auto Pool = GetNamePool(Services);
    return Pool ? std::string(Pool->Resolve(Name)) : std::string{};
}
} // namespace Maho

template <>
struct std::hash<Maho::FName>
{
    std::size_t operator()(Maho::FName Name) const noexcept
    {
        return std::hash<std::uint32_t>{}(Name.Id);
    }
};
