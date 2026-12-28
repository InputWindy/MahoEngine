// Copyright (c) 2026 Maho Engine contributors.
#include <ScriptFeature/GameplayScripts.h>

bool BindShared(Maho::FGameplayScripts& Scripts)
{
    using namespace Maho;
    return Scripts.Bind({"Shared.Bonus",true,true,[](const auto&,FEntity,const auto&)
    {
        return TScriptResult<FScriptValue>::Ok(FScriptValue::MakeInt(7));
    }});
}
