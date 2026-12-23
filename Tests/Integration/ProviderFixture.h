#pragma once

#include <Contracts.h>
#include <Core/Memory/Memory.h>
#include <Core/Module/Module.h>

namespace Test
{
template<class TValue>
class TProvider final : public Maho::IModule
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        auto Trace = Context.Services.Acquire<FTrace>();
        if (!Trace)
            return false;
        Trace->Selected = TValue::Id;
        Trace->Record('P');
        return Context.Services.Register<IValue>(&Value) && Context.Services.Register(&Memory);
    }

    void Shutdown(Maho::FModuleContext& Context) override
    {
        Context.Services.Acquire<FTrace>()->Record('p');
        Context.Services.Unregister<IValue>(&Value);
        Context.Services.Unregister(&Memory);
    }

private:
    TValue Value;
    FMemoryTransfer Memory{
        [](std::size_t size, std::size_t alignment) noexcept {
            return Maho::FMemory::Malloc(size, alignment);
        },
        [](void* ptr, std::size_t size, std::size_t alignment) noexcept {
            Maho::FMemory::Free(ptr, size, alignment);
        }};
};
} // namespace Test
