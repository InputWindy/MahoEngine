// Copyright (c) 2026 Maho Engine contributors.
#include <ScriptFeature/GameplayScripts.h>
#include <cstdio>

#if !MAHO_GAME_SERVER
#error Wrong native role
#endif

extern "C" bool MahoRoleServerNative(Maho::FGameplayScripts& Scripts)
{
    using namespace Maho;
    std::puts("MahoTestServerNativeMarker");
    return Scripts.Bind({"Server.Value",true,true,[](const auto&,FEntity,const auto&)
    {
        return TScriptResult<FScriptValue>::Ok(FScriptValue::MakeInt(70));
    }});
}
