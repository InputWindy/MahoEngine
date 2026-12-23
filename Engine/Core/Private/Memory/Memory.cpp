#include <Core/Memory/Memory.h>
#include <bit>

namespace Maho
{
void* FMemory::Malloc(std::size_t size, std::size_t alignment) noexcept
{
    if (!size || !std::has_single_bit(alignment))
        return nullptr;
    return Detail::GetMallocBackend().Malloc(size, alignment);
}

void FMemory::Free(void* ptr, std::size_t size, std::size_t alignment) noexcept
{
    if (ptr)
        Detail::GetMallocBackend().Free(ptr, size, alignment);
}

void* FDefaultMalloc::Malloc(std::size_t size, std::size_t alignment) noexcept
{
    if (!size)
        return nullptr;
    if (alignment > FMemory::DefaultAlignment)
        return ::operator new(size, std::align_val_t(alignment), std::nothrow);
    return ::operator new(size, std::nothrow);
}

void FDefaultMalloc::Free(void* ptr, std::size_t, std::size_t alignment) noexcept
{
    if (alignment > FMemory::DefaultAlignment)
        ::operator delete(ptr, std::align_val_t(alignment));
    else
        ::operator delete(ptr);
}
} // namespace Maho
