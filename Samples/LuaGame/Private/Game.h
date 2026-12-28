// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ScriptFeature/GameplayScripts.h>
#include <filesystem>

namespace Maho::LuaGame
{
struct FFixedPond : TGameplayTraits<ESpaceDimType::Space2D>
{
    static constexpr bool bUseFixedStep = true;
};

class FSession final
{
public:
    explicit FSession(std::string_view Source);
    // Output is borrowed until the next tick. All work runs on the host driver.
    const FScriptValue& Tick(double Seconds, std::string_view Press = {});

private:
    FGameplayScripts Scripts;
    TGameplayFramework<ESpaceDimType::Space2D, FFixedPond> Game;
    std::uint64_t Frame = 0;
    std::int64_t Serial = 0;
};

[[nodiscard]] int Play(FSession& Session, const FWorkerPool& Pool, FTaskSystem& Tasks, bool Smoke);
void Capture(FSession& Session, const FWorkerPool& Pool, FTaskSystem& Tasks, const std::filesystem::path& Path);
} // namespace Maho::LuaGame
