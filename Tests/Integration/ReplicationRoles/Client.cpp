// Copyright (c) 2026 Maho Engine contributors.
#include <ScriptFeature/GameplayScripts.h>
#include <cstdio>

#if !MAHO_GAME_CLIENT
#error Wrong native role
#endif

extern "C" bool MahoRoleClientNative(Maho::FGameplayScripts& Scripts)
{
    using namespace Maho;
    std::puts("MahoTestClientNativeMarker");
    return Scripts.Bind({"Client.Value",true,true,[](const auto&,FEntity,const auto&)
    {
        return TScriptResult<FScriptValue>::Ok(FScriptValue::MakeInt(2));
    }});
}
