// Copyright (c) 2026 Maho Engine contributors.
#include <Core/Module/ServiceRegistry.h>
#include <ECS/IECSRegistryFactory.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#include "GameplayStorageCases.h"

#if __has_include(<GameplayFramework/GameplayFramework.h>) || __has_include(<SceneComponent/SceneComponents.h>)
#error Standalone ECS must not depend on a gameplay world or component presets
#endif

namespace
{
struct FStorageHost final : Maho::FEngineBase
{
    int OnRun() override
    {
        auto Factory = Maho::GetService<Maho::IECSRegistryFactory>();
        if (!Factory || Factory->GetRegistryCount()) { return 1; }
        auto* Registry = Factory->CreateRegistry("Tool");
        if (!Registry) { return 1; }
        const bool Passed = TestGameplayStorageCases(*Registry);
        if (!Factory->DestroyRegistry(Registry) || Factory->GetRegistryCount()) { return 1; }
        return Passed ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FStorageHost)
