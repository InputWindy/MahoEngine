#pragma once

#include <cstddef>

namespace Test
{
struct FTrace
{
    char Events[64]{};
    std::size_t Size = 0;
    bool Fail = false;
    char Selected = 0;
    void Record(char Event)
    {
        if (Size + 1 < sizeof(Events))
            Events[Size++] = Event;
    }
};

struct IValue
{
    // Immutable and callable through an existing lease even while stopping.
    virtual int Read() const noexcept = 0;
protected:
    ~IValue() = default;
};

// Test-only callbacks into the provider image. Both obey FMemory's raw storage
// contract. Call only while holding this service's lease.
struct FMemoryTransfer
{
    void* (*Allocate)(std::size_t, std::size_t) noexcept;
    void (*Release)(void*, std::size_t, std::size_t) noexcept;
};

struct FResult
{
    int Value = 0;
};
} // namespace Test
