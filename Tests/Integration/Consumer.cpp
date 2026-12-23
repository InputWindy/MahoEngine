#include "Contracts.h"
#include <Core/Module/Module.h>

namespace
{
class FConsumer final : public Maho::IModule
{
    Test::FResult Result;
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        auto* Trace = Context.Services.Find<Test::FTrace>();
        auto* Service = Context.Services.Find<Test::IValue>();
        if (!Trace || !Service || !Context.Modules.IsInstalled("Provider"))
            return false;
        if (Context.Services.Unregister<Test::IValue>(Service))
            return false; // one module cannot revoke a different module's registration
        Trace->Record('C');
        Result.Value = Service->Read();
        return Context.Services.Register(&Result) && !Trace->Fail;
    }

    void Shutdown(Maho::FModuleContext& Context) override
    {
        if (Context.Services.Find<Test::IValue>())
            Context.Services.Find<Test::FTrace>()->Record('c');
        // Leave Result registered to exercise the manager's cleanup.
    }
};
constexpr const char* Dependencies[] = {"Provider", nullptr};
} // namespace

MAHO_IMPLEMENT_MODULE(FConsumer, "Consumer", Dependencies)
