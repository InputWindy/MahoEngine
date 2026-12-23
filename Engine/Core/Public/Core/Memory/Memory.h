#pragma once

#include <Core/Base/Export.h>
#include <cstddef>
#include <new>

namespace Maho
{
// Non-owning backend protocol. One implementation per Core build, usable from
// static initialization through final teardown, including cross-thread frees.
class IMalloc
{
public:
    [[nodiscard]] virtual void* Malloc(std::size_t size, std::size_t alignment) noexcept = 0;
    virtual void Free(void* ptr, std::size_t size, std::size_t alignment) noexcept = 0;

protected:
    ~IMalloc() = default;
};

class FDefaultMalloc final : public IMalloc
{
public:
    [[nodiscard]] CORE_API void* Malloc(std::size_t size, std::size_t alignment) noexcept override;
    CORE_API void Free(void* ptr, std::size_t size, std::size_t alignment) noexcept override;
};

// Raw storage only. Free requires the exact original byte count and alignment.
// Callers supply a valid alignment for the target. No global new/delete override.
struct CORE_API FMemory
{
    static constexpr std::size_t DefaultAlignment = __STDCPP_DEFAULT_NEW_ALIGNMENT__;
    [[nodiscard]] static void* Malloc(std::size_t size,
                                      std::size_t alignment = DefaultAlignment) noexcept;
    static void Free(void* ptr, std::size_t size, std::size_t alignment) noexcept;
};

namespace Detail
{
// Defined once inside MahoCore by the build-selected source, never a plugin.
IMalloc& GetMallocBackend() noexcept;
}
} // namespace Maho
