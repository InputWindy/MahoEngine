// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplayFramework/GameplayFramework.h>
#include <ScriptFeature/GameplaySchema.h>
#include <Script/IScript.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Maho
{
namespace Gameplay { class FReplicationModel; }

/// Public gameplay operations are independent of VM stack and backend types.
/// A query is pure. A command is submitted in order after successful field validation.
/// Entity is either an active, observed entity of this world or null for world operations.
/// The driver owns all captures until Close. Never retain Context or its borrowed data.
struct FGameplayCapability
{
    std::string Name;
    bool Query = false;
    bool ReplaySafe = false;
    std::function<TScriptResult<FScriptValue>(const FGameplayContext&, FEntity, const FScriptValue&)> Invoke;
    /// Additional entity arguments follow the target's observation rule. Zero is null.
    std::vector<std::string> EntityArguments{};
    /// Nullopt requires a full join. An explicit list narrows the join to these
    /// extra ECS types, and forbids structural changes. TargetWrites always
    /// contributes its own columns, even when this list is empty.
    std::optional<std::vector<const void*>> AdditionalColumns{};
    /// Declare the script-writable fields this command can edit on its target.
    /// The driver joins these columns and checks replication authority before
    /// publishing any patches, then again before invocation. A command with
    /// writes requires an entity. Other targets remain the provider's responsibility.
    struct FTargetWrite { std::string Component, Field; };
    std::vector<FTargetWrite> TargetWrites{};
};

struct FGameplayScriptOptions
{
    std::uint64_t InstructionsPerCall = 8'000'000;
    std::size_t MaxRowsPerCall = 250'000;
    std::size_t MaxFieldsPerCall = 1'000'000;
    std::size_t MaxActionsPerCall = 100'000;
    FScriptSourceLoader SourceLoader;
};

struct FGameplayScriptStats
{
    std::uint64_t Calls = 0, Queries = 0, Chunks = 0, Rows = 0;
    std::uint64_t Published = 0, Commands = 0, Skipped = 0, BudgetFailures = 0;
};

/// One instance per world, driver only. Bind, load once, install before Initialize.
/// Declare before Game. Shutdown the world before Close or destruction. Never reuse
/// a failed world. Error() retains the first failure. Output is ordinary value data.
/// All strings passed to Load are consumed synchronously. SourceLoader may be used
/// during later callbacks. Input is copied and visible until the next SetInput.
class FGameplayScripts final
{
public:
    explicit FGameplayScripts(FGameplayScriptOptions Options = {});
    ~FGameplayScripts();
    FGameplayScripts(const FGameplayScripts&) = delete;
    FGameplayScripts& operator=(const FGameplayScripts&) = delete;

    bool Bind(std::unique_ptr<FGameplaySchema> Schema);
    bool Bind(FGameplayCapability Capability);
    /// Optional, before Load. The model belongs to the same world and must
    /// outlive its scripts. Load adds Lua declarations and seals its schema.
    /// Discard both on load failure. Stop using the schema before destroying
    /// Scripts, which owns the component descriptors borrowed by the model.
    bool BindReplication(Gameplay::FReplicationModel& Model);
    bool Load(const FServiceRegistry& Services, std::string_view Source,
              std::string_view Name = "game.lua");
    template <ESpaceDimType Dim, typename Traits>
    bool Install(TGameplayFramework<Dim, Traits>& Game)
    {
        if (Game.IsInitialized() || !Game.IsAtRest()) { return false; }
        const auto List = Prepare();
        if (List.empty()) { return false; }
        std::size_t Count = 0;
        try
        {
            for (auto* Feature : List)
            {
                if (!Game.AttachExternalFeature(Feature)) { break; }
                ++Count;
            }
            if (Count == List.size() && !Game.ValidateOrder()) { return true; }
        }
        catch (...) {}
        while (Count) { Game.DetachExternalFeature(List[--Count]); }
        return InstallFailed();
    }

    bool SetInput(const FScriptValue& Input);
    [[nodiscard]] const FScriptValue& Output() const noexcept;
    [[nodiscard]] std::string_view Error() const noexcept;
    [[nodiscard]] const FGameplayScriptStats& Stats() const noexcept;
    [[nodiscard]] const FGameplaySchema* FindComponent(std::string_view Name) const noexcept;
    /// Releases VM and service lease. Descriptors live until the owner is destroyed.
    void Close() noexcept;

private:
    std::span<IGameplayFeature* const> Prepare();
    bool InstallFailed();
    struct FImpl;
    std::unique_ptr<FImpl> Impl;
};

} // namespace Maho
