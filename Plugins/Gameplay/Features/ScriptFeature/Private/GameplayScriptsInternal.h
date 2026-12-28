// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ScriptFeature/GameplayScripts.h>
#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_set>

namespace Maho
{
namespace GameplayScriptDetail
{
using V = FScriptValue;
using Schema = FGameplaySchema;
inline void Require(bool OK, std::string_view Why)
{
    if (!OK) { throw std::runtime_error(std::string(Why)); }
}
inline const V& Get(const V& Object, std::string_view Key)
{
    static const V None;
    const auto* Field = Object.FindMapValue(Key);
    return Field ? *Field : None;
}
inline const FScriptArray& List(const V& Value)
{
    static const FScriptArray Empty;
    if (auto* A = Value.TryGetArray()) { return *A; }
    Require(Value.IsNull() || (Value.IsMap() && Value.TryGetMap()->empty()), "expected a dense list");
    return Empty;
}
inline std::string Name(const V& Value)
{
    auto S = Value.AsString();
    Require(!S.empty() && S.size() <= 255 && S.find('\0') == S.npos, "invalid name");
    return std::string(S);
}
inline bool Flag(const V& Object, std::string_view Key)
{
    const auto& Field = Get(Object, Key);
    Require(Field.IsNull() || Field.IsBool(), "expected a boolean flag");
    return Field.AsBool();
}
bool Plain(const V& Value, unsigned Depth = 0);
V Snapshot(const V& Value);
struct FCursor
{
    std::uint64_t Write = 0, Visibility = 0, Lifetime = 0;
};
struct FAccess
{
    const Schema* Type;
    bool Write;
};
struct FFeatureInfo
{
    std::string Label;
    std::int32_t Order = 0;
    bool Structural = false;
    bool JoinWorld = false;
    bool Replay = false;
    std::set<std::string, std::less<>> Phases;
    std::vector<std::string> Names;
    std::vector<FGameplayOrderConstraint> Edges;
    std::map<std::string, FAccess, std::less<>> Access;
    std::vector<const void*> Columns;
    std::map<std::string, const FGameplayCapability*, std::less<>> Commands;
    std::map<std::string, FCursor> Cursors;

    const Schema& Resolve(std::string_view Key, bool Writing) const
    {
        auto It = Access.find(Key);
        if (It == Access.end() || (Writing && !It->second.Write))
        {
            throw std::runtime_error("undeclared component access: " + std::string(Key));
        }
        return *It->second.Type;
    }
    const FGameplayCapability& Operation(std::string_view Key, bool Query) const
    {
        auto It = Commands.find(Key);
        Require(It != Commands.end() && It->second->Query == Query, "undeclared gameplay operation");
        return *It->second;
    }
};
} // namespace GameplayScriptDetail

struct FGameplayScripts::FImpl
{
    using V = FScriptValue;
    struct FFeature final : IGameplayFeature, GameplayScriptDetail::FFeatureInfo
    {
        FImpl& Owner;
        std::size_t Index;
        FGameplayContext Base{};
        FFeature(FImpl& InOwner, std::size_t InIndex) : Owner(InOwner), Index(InIndex) {}
        std::string_view GetName() const noexcept override { return Label; }
        std::int32_t GetOrder() const noexcept override { return Order; }
        const void* GetExclusiveKey() const noexcept override { return Index ? this : TypeToken<FFeature>(); }
        std::span<const FGameplayOrderConstraint> GetOrderConstraints() const noexcept override { return Edges; }
        bool SupportsReplay() const noexcept override { return Replay; }
        bool RequiresFixedStep() const noexcept override { return Phases.contains("OnFixedTick"); }
        bool OnAttach(const FGameplayContext& Ctx) override;
        void OnDetach(const FGameplayContext&) noexcept override;
        void OnBeginFrame(const FGameplayTickContext& Ctx) override { Tick("OnBeginFrame", Ctx); }
        void OnFixedTick(const FGameplayTickContext& Ctx) override { Tick("OnFixedTick", Ctx); }
        void OnTick(const FGameplayTickContext& Ctx) override { Tick("OnTick", Ctx); }
        bool OnOriginShift(const FVec3d& Delta) override;
        void Tick(std::string_view Phase, const FGameplayTickContext& Ctx);
    };

    struct FCall
    {
        FImpl& Owner;
        FFeature& Feature;
        IECSRegistry& Registry;
        std::string_view Phase;
        std::size_t Rows = 0, Cells = 0;
        bool Failed = false;
        std::vector<std::span<const FEntity>> Batches;
        mutable std::unordered_set<std::uint64_t> Observed;
        mutable std::size_t Indexed = 0;
        std::map<std::string, GameplayScriptDetail::FCursor> Next;
        V Query(const FScriptArray& Args);
        V Inspect(const FScriptArray& Args);
        void Publish(const V& Result);
        FEntity Entity(const V& Id, bool Optional = false) const;
        void CheckArguments(const FGameplayCapability& Op, const V& Params) const;
    };

    explicit FImpl(FGameplayScriptOptions InOptions) : Options(std::move(InOptions)) {}
    FGameplayScriptOptions Options;
    FGameplayScriptStats Counters;
    std::string Failure;
    const FServiceRegistry* Services = nullptr;
    std::map<std::string, std::unique_ptr<FGameplaySchema>, std::less<>> Types;
    std::map<std::string, FGameplayCapability, std::less<>> Operations;
    std::vector<std::unique_ptr<FFeature>> Features;
    std::vector<IGameplayFeature*> Registration;
    bool Sealed = false, Installed = false, Closed = false, Loading = false;
    V Input, Result;
    FCall* Current = nullptr;
    TServiceLease<IScriptRuntime> Runtime;
    std::unique_ptr<IScriptVM> VM;

    void Parse(const V& Data);
    void Declare(const V& Data);
    bool Dispatch(FFeature& Feature, std::string_view Phase, const FGameplayTickContext* Tick = nullptr,
                  const FVec3d& Shift = {}) noexcept;
    bool Fail(std::string_view Message) noexcept;
    void Close() noexcept;
};
} // namespace Maho
