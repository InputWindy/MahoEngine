#include "Contracts.h"
#include <Core/Module/Module.h>

namespace
{
class FProvider final : public Maho::IModule, public Test::IValue
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        auto* Trace = Context.Services.Find<Test::FTrace>();
        if (!Trace)
            return false;
        Trace->Record('P');
        return Context.Services.Register<Test::IValue>(this);
    }

    void Shutdown(Maho::FModuleContext& Context) override
    {
        Context.Services.Find<Test::FTrace>()->Record('p');
        Context.Services.Unregister<Test::IValue>(this);
    }

    int Read() const override { return 42; }
};
} // namespace

MAHO_IMPLEMENT_MODULE(FProvider, "Provider", nullptr)
