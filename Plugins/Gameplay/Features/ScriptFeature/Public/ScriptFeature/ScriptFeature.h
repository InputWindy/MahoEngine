// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/IGameplayFeature.h>
#include <GameplayFramework/ComponentObservation.h>
#include <Script/IScript.h>
#include <ScriptComponent/ScriptComponent.h>

#include <unordered_map>
#include <vector>

namespace Maho
{

/// A world owns one isolated VM. All methods run on the gameplay driver, including detach.
/// The script chunk returns a factory(index, generation, initial) which creates one callable
/// per entity. The callable receives (deltaSeconds, stopping) and returns a finite number or
/// null. During stop the return value is ignored. No VM references escape into components.
/// Each active tick (including zero delta) evaluates the final configuration once per
/// active entity. Results publish per successful call. Failure cannot undo earlier calls
/// or external effects. Detach retires outstanding instances without replaying the tick.
class FScriptFeature final : public IGameplayFeature
{
public:
    explicit FScriptFeature(std::uint64_t MaxInstructionsPerCall = 0)
        : InstructionLimit(MaxInstructionsPerCall) {}
    FScriptFeature(const FScriptFeature&) = delete;
    FScriptFeature& operator=(const FScriptFeature&) = delete;

    std::string_view GetName() const noexcept override { return "Script"; }
    std::int32_t GetOrder() const noexcept override { return 0; }
    const void* GetExclusiveKey() const noexcept override { return TypeToken<FScriptFeature>(); }

    bool OnAttach(const FGameplayContext& Context) noexcept override;
    void OnTick(const FGameplayTickContext& Context) noexcept override;
    void OnDetach(const FGameplayContext& Context) noexcept override;

    /// Register after attach. Source is consumed synchronously, once per logical key.
    [[nodiscard]] bool RegisterSource(FAssetGuid Key, std::string_view Source) noexcept;
    /// Releases all associated instances before dropping the factory, even on stop errors.
    [[nodiscard]] bool UnregisterSource(FAssetGuid Key) noexcept;
    [[nodiscard]] std::size_t GetInstanceCount() const noexcept { return Instances.size(); }
    /// VM errors retain their code. Unexpected C++ exceptions are reported as InternalError.
    /// A rejected second attachment cannot mutate the diagnostics of the owning world.
    [[nodiscard]] EScriptErrorCode GetLastError() const noexcept { return Error; }

private:
    struct FInstance
    {
        FAssetGuid Script{};
        double InitialValue = 0;
        std::uint32_t Revision = 0;
        FScriptFunctionRef Callback{};
    };

    bool Failed(EScriptErrorCode Code) noexcept;
    bool Retire(FEntity Entity) noexcept;
    bool Evaluate(FEntity Entity, const FScriptComponent& Component, double Dt);

    std::uint64_t InstructionLimit;
    EScriptErrorCode Error = EScriptErrorCode::Ok;
    TServiceLease<IScriptRuntime> Runtime;
    std::unique_ptr<IScriptVM> VM;
    IECSRegistry* Registry = nullptr;
    std::unordered_map<FAssetGuid, FScriptFunctionRef, FAssetGuidHasher> Factories;
    std::unordered_map<FEntity, FInstance, FEntityHasher> Instances;
    std::vector<FScriptValue> Args;
    FComponentObservation Scripts;
};

} // namespace Maho
