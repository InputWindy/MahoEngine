// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <ComputeGraph/Graph.h>

#include <compare>
#include <map>
#include <typeindex>
#include <vector>

namespace Maho::Compute::Detail
{
struct FNode
{
    std::string Name;
    std::type_index Type;
    FRevision Revision;
    std::size_t TemporaryBytes;
    bool External, PerView, Transient, Batch, Evolution;
    ETransfer Transfer;
    FKernel Kernel;
    std::vector<std::size_t> Parents;
    bool AllowOverride;
    std::string Semantic;
    unsigned Width;
};

struct FDefinition
{
    std::vector<FNode> Nodes;
    std::string Error;
    bool Compiled{};
    bool Owns(const FPort& Port) const noexcept
    {
        return Port.Owner.lock().get() == this && Port.Index < Nodes.size();
    }
};

struct FKey
{
    std::size_t Node{};
    FViewKey View{};
    auto operator<=>(const FKey&) const = default;
};

struct FStamp
{
    FRevision Version{};
    bool Supplied{};
    std::optional<std::uint64_t> Step;
    std::optional<std::uint64_t> Newest;
    std::shared_ptr<const FValueIdentity> Imported{};
    bool operator==(const FStamp& Other) const noexcept
    {
        return Version == Other.Version && Supplied == Other.Supplied && Step == Other.Step
            && Newest == Other.Newest && (Imported == Other.Imported ||
                (Imported && Other.Imported && *Imported == *Other.Imported));
    }
};

struct FValue
{
    FStamp Stamp;
    std::shared_ptr<const void> Data;
};

struct FCached
{
    FValue Result;
    std::vector<FStamp> Inputs;
};

struct FSnapshot
{
    std::shared_ptr<const FDefinition> Graph;
    FRevision Serial{};
    std::uint64_t Step{};
    std::map<FKey, FCached> Entries;
};

struct FState
{
    std::shared_ptr<const FSnapshot> Confirmed;
    FRevision NextRevision{};
};

struct FWork
{
    const FNode* Node{};
    const FExecution* Execution{};
    FKey Key{};
    std::vector<FWork*> Parents;
    FValue Output;
    std::string Error;
    std::size_t TaskIndex{};
    using FRangeBody = std::function<void(std::size_t, std::size_t)>;
    using FDispatch = bool(*)(void*, std::string_view, std::size_t, std::size_t,
                              std::span<const std::byte>, std::span<std::byte>, const FRangeBody&);
    FDispatch Dispatch{};
    void* Driver{};
    bool Scheduled{}, Succeeded{}, Published{};
    EDecision Reason{EDecision::Cold};
};

enum class EPhase { Open, Prepared, Running, Ready, Committed, Aborted };

struct FExecution
{
    std::shared_ptr<const FDefinition> Graph;
    std::weak_ptr<FState> Owner;
    std::shared_ptr<const FSnapshot> Base;
    FLimits Limits;
    FRunStats Stats;
    std::map<FKey, FValue> Bindings;
    std::vector<FKey> Roots;
    std::vector<std::pair<FKey, FSampleTime>> Constraints;
    std::map<FKey, FWork> Work;
    std::vector<FWork*> Pending;
    std::string Error;
    FRevision Serial{};
    std::uint64_t Step{};
    bool Advances{}, RequiresConfirmation{};
    EPhase Phase{};

    FKey Key(std::size_t Port, FViewKey View) const noexcept
    {
        return {Port, Graph->Nodes[Port].PerView ? View : 0};
    }
    bool Reject(std::string Message);
    [[nodiscard]] FValueIdentity Identity(const FWork&) const noexcept;
    bool IsCurrent(const FState&) const noexcept;
    bool Prepare();
    static void Evaluate(FWork& Item) noexcept;
    bool Finish();
};
} // namespace Maho::Compute::Detail
