// Project-selected backend fixture. Compile into MahoCore via MAHO_MALLOC_SOURCE.
#include <Core/Memory/Memory.h>
#include "Probe.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>

namespace
{
class FTestMalloc final : public Maho::IMalloc
{
    Maho::FDefaultMalloc Default;
    std::atomic<void*> Probe{nullptr};

public:
    void* Malloc(std::size_t size, std::size_t alignment) noexcept override
    {
        void* ptr = Default.Malloc(size, alignment);
        if (ptr && size == MemoryProbe::Bytes && alignment == MemoryProbe::Alignment)
        {
            void* empty = nullptr;
            Probe.compare_exchange_strong(empty, ptr);
        }
        return ptr;
    }

    void Free(void* ptr, std::size_t size, std::size_t alignment) noexcept override
    {
        // Only the same address, original byte count AND alignment can produce
        // the exit-time marker. The default backend alone would ignore size.
        const bool matched = ptr && ptr == Probe.load();
        if (matched)
        {
            if (size != MemoryProbe::Bytes || alignment != MemoryProbe::Alignment)
            {
                std::fputs("FMemory::Free changed the original size or alignment\n", stderr);
                std::fflush(stderr);
                std::_Exit(EXIT_FAILURE);
            }
            Probe.store(nullptr);
        }
        Default.Free(ptr, size, alignment);
        if (matched)
            std::fputs("Maho test backend paired the static allocation\n", stderr);
    }
};
} // namespace

Maho::IMalloc& Maho::Detail::GetMallocBackend() noexcept
{
    static constinit FTestMalloc Backend;
    return Backend;
}
