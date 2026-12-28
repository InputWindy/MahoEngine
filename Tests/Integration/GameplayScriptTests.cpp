// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#include <ScriptFeature/GameplayScripts.h>

#include <cstdio>

bool TestGameplaySchema();
bool TestGameplayLuaContracts(Maho::FTaskSystem&);
bool TestGameplayScriptReplay();
bool TestGameplayBindings(Maho::FServiceRegistry&);
bool TestGameplayUI(const Maho::FServiceRegistry&);

namespace
{
using namespace Maho;
class FGameplayScriptTests final : public FEngineBase
{
    int OnRun() override
    {
        auto& Services = GetServiceRegistry();
        return TestGameplaySchema() && TestGameplayBindings(Services) && TestGameplayUI(Services)
            && TestGameplayScriptReplay() && TestGameplayLuaContracts(TaskSystem()) ? 0 : 1;
    }
};
}
MAHO_IMPLEMENT_ENGINE(FGameplayScriptTests)
