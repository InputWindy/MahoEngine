#pragma once

#include <cstddef>

namespace Test
{
struct FTrace
{
    char Events[64]{};
    std::size_t Size = 0;
    bool Fail = false;
    void Record(char Event)
    {
        if (Size + 1 < sizeof(Events))
            Events[Size++] = Event;
    }
};

struct IValue
{
    virtual int Read() const = 0;
protected:
    ~IValue() = default;
};

struct FResult
{
    int Value = 0;
};
} // namespace Test
