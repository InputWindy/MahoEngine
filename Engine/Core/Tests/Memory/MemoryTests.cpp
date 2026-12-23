#include <Core/Memory/Memory.h>
#include "Probe.h"
#include <array>
#include <barrier>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <thread>

namespace
{
using Maho::FMemory;
static_assert(FMemory::DefaultAlignment == __STDCPP_DEFAULT_NEW_ALIGNMENT__);
static_assert(noexcept(FMemory::Malloc(1)));
static_assert(noexcept(FMemory::Free(nullptr, 1, 1)));
static_assert(MemoryProbe::Alignment > FMemory::DefaultAlignment);

// Report failures even during static teardown or while other threads are waiting.
[[noreturn]] void Fail(int line, const char* expression)
{
    std::fprintf(stderr, "MemoryTests.cpp:%d: %s\n", line, expression);
    std::fflush(stderr);
    std::_Exit(EXIT_FAILURE);
}
#define REQUIRE(expr) do { if (!(expr)) Fail(__LINE__, #expr); } while (false)

void CheckAlignment(void* ptr, std::size_t alignment)
{
    REQUIRE(ptr != nullptr);
    REQUIRE(reinterpret_cast<std::uintptr_t>(ptr) % alignment == 0);
}

// Deliberately outlives main and any local test fixture. No application startup
// or module registration is available at either end of this allocation.
struct FStaticAllocation
{
    void* Block = FMemory::Malloc(MemoryProbe::Bytes, MemoryProbe::Alignment);

    FStaticAllocation()
    {
        CheckAlignment(Block, MemoryProbe::Alignment);
        std::memset(Block, 0x5a, MemoryProbe::Bytes);
    }

    ~FStaticAllocation()
    {
        REQUIRE(static_cast<unsigned char*>(Block)[MemoryProbe::Bytes - 1] == 0x5a);
        FMemory::Free(Block, MemoryProbe::Bytes, MemoryProbe::Alignment);
    }
} StaticAllocation;

void CheckRequests()
{
    REQUIRE(FMemory::Malloc(0) == nullptr);
    REQUIRE(FMemory::Malloc(0, 64) == nullptr);
    FMemory::Free(nullptr, 0, FMemory::DefaultAlignment);
    FMemory::Free(nullptr, 127, 64);
    // No supported target can address a single allocation this large.
    REQUIRE(FMemory::Malloc((std::numeric_limits<std::size_t>::max)()) == nullptr);

    void* block = FMemory::Malloc(19);
    CheckAlignment(block, FMemory::DefaultAlignment);
    std::memset(block, 0x12, 19);
    FMemory::Free(block, 19, FMemory::DefaultAlignment);

    for (std::size_t alignment : {1u, 8u, 64u, 256u})
    {
        block = FMemory::Malloc(513, alignment);
        CheckAlignment(block, alignment);
        std::memset(block, 0x34, 513);
        FMemory::Free(block, 513, alignment);
    }
}

void CheckThreadHandoff()
{
    constexpr std::size_t Count = 4;
    std::array<std::thread, Count> workers;
    std::array<void*, Count> blocks{};
    std::barrier<> phase(Count);
    for (std::size_t i = 0; i < Count; ++i)
    {
        workers[i] = std::thread([&, i] {
            const auto other = (i + 1) % Count;
            for (std::size_t round = 0; round < 128; ++round)
            {
                const auto alignment = round % 2 ? FMemory::DefaultAlignment : 64u;
                const auto bytes = 101 + round;
                blocks[i] = FMemory::Malloc(bytes, alignment);
                CheckAlignment(blocks[i], alignment);
                std::memset(blocks[i], static_cast<int>(i), bytes);
                phase.arrive_and_wait();

                // Each thread verifies and frees its neighbour's allocation.
                auto* data = static_cast<unsigned char*>(blocks[other]);
                for (std::size_t j = 0; j < bytes; ++j)
                    REQUIRE(data[j] == other);
                FMemory::Free(data, bytes, alignment);
                phase.arrive_and_wait();
            }
        });
    }
    for (auto& worker : workers)
        worker.join();
}
} // namespace

int main()
{
    REQUIRE(static_cast<unsigned char*>(StaticAllocation.Block)[0] == 0x5a);
    CheckRequests();
    CheckThreadHandoff();
    return 0;
}
