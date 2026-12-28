// Copyright (c) 2026 Maho Engine contributors.
#include "GameplayScriptsInternal.h"
#include "GameplayBootstrap.h"

#include <cmath>
#include <limits>

namespace Maho
{
using namespace GameplayScriptDetail;

bool GameplayScriptDetail::Plain(const V& Value, unsigned Depth)
{
    if (Depth > 24 || Value.IsObjectRef() || Value.IsFunctionRef() || Value.IsBytes()) { return false; }
    if (auto* A = Value.TryGetArray())
    {
        for (auto& Element : *A) { if (!Plain(Element, Depth + 1)) { return false; } }
    }
    if (auto* M = Value.TryGetMap())
    {
        for (auto& Entry : *M)
        {
            if (Entry.Key.find('\0') != Entry.Key.npos || !Plain(Entry.Value, Depth + 1)) { return false; }
        }
    }
    return !Value.IsDouble() || std::isfinite(Value.AsDouble());
}

V GameplayScriptDetail::Snapshot(const V& Value)
{
    if (auto* A = Value.TryGetArray())
    {
        FScriptArray Out;
        Out.reserve(A->size());
        for (auto& X : *A) { Out.push_back(Snapshot(X)); }
        return V::MakeArray(std::move(Out));
    }
    if (auto* M = Value.TryGetMap())
    {
        FScriptMap Out;
        Out.reserve(M->size());
        for (auto& X : *M)
        {
            Require(!std::any_of(Out.begin(), Out.end(), [&](auto& E) { return E.Key == X.Key; }), "duplicate key");
            Out.push_back({X.Key, Snapshot(X.Value)});
        }
        return V::MakeMap(std::move(Out));
    }
    return Value;
}

namespace
{
template <typename T>
T Checked(TScriptResult<T> Result)
{
    if (!Result) { throw std::runtime_error(Result.Error.SourceName + " " + Result.Error.Message); }
    if constexpr (!std::is_void_v<T>) { return std::move(Result.Value); }
}

EGameplayScalar Kind(std::string_view S)
{
    using E = EGameplayScalar;
    static constexpr std::pair<std::string_view,E> Types[] = {
        {"int",E::Int},{"bool",E::Bool},{"number",E::Number},{"entity",E::Entity},
        {"int32",E::Int32},{"uint32",E::UInt32},{"float",E::Float},{"uint64",E::UInt64},
        {"float2",E::Float2},{"float3",E::Float3},{"float4",E::Float4},
        {"entityguid",E::EntityGuid},{"assetguid",E::AssetGuid}
    };
    for (auto [Key, Value] : Types) { if (Key == S) { return Value; } }
    throw std::runtime_error("unknown field type " + std::string(S));
}

V Zero(EGameplayScalar K)
{
    using E = EGameplayScalar;
    switch (K)
    {
    case E::Bool: return V::MakeBool(false);
    case E::Float2: return V::MakeArray(FScriptArray(2,V::MakeInt(0)));
    case E::Float3: return V::MakeArray(FScriptArray(3,V::MakeInt(0)));
    case E::Float4: return V::MakeArray(FScriptArray(4,V::MakeInt(0)));
    case E::EntityGuid: case E::AssetGuid: return V::MakeString(std::string(32,'0'));
    case E::UInt64: return V::MakeString(std::string(16,'0'));
    default: return V::MakeInt(0);
    }
}
}

FGameplayScripts::FGameplayScripts(FGameplayScriptOptions Options)
    : Impl(std::make_unique<FImpl>(std::move(Options))) {}
FGameplayScripts::~FGameplayScripts() = default;
const FScriptValue& FGameplayScripts::Output() const noexcept { return Impl->Result; }
std::string_view FGameplayScripts::Error() const noexcept { return Impl->Failure; }
const FGameplayScriptStats& FGameplayScripts::Stats() const noexcept { return Impl->Counters; }
const FGameplaySchema* FGameplayScripts::FindComponent(std::string_view Key) const noexcept
{
    auto It = Impl->Types.find(Key);
    return It == Impl->Types.end() ? nullptr : It->second.get();
}

bool FGameplayScripts::SetInput(const V& Input)
{
    if (Impl->Closed || Impl->Current || Impl->Loading || !Plain(Input)) { return false; }
    Impl->Input = Snapshot(Input);
    return true;
}

bool FGameplayScripts::Bind(std::unique_ptr<FGameplaySchema> S)
{
    if (Impl->Sealed || Impl->Closed || !S) { return false; }
    for (auto& [Key, Type] : Impl->Types)
    {
        if (Type->Descriptor().TypeId == S->Descriptor().TypeId) { return false; }
    }
    return Impl->Types.try_emplace(std::string(S->Name()), std::move(S)).second;
}

bool FGameplayScripts::Bind(FGameplayCapability Op)
{
    if (Impl->Sealed || Impl->Closed || !Op.Invoke || Op.Name.empty() ||
        (Op.Query && !Op.TargetWrites.empty())) { return false; }
    auto Key = Op.Name;
    return Impl->Operations.try_emplace(std::move(Key), std::move(Op)).second;
}

bool FGameplayScripts::FImpl::Fail(std::string_view Message) noexcept
{
    if (Current) { Current->Failed = true; }
    try { if (Failure.empty()) { Failure = Message.empty() ? "gameplay script failure" : Message; } }
    catch (...) {}
    return false;
}

void FGameplayScripts::FImpl::Close() noexcept
{
    Closed = true;
    Listeners.reset();
    VM.reset();
    Runtime.Reset();
    Operations.clear();
    Options.SourceLoader = {};
}

void FGameplayScripts::Close() noexcept
{
    if (!Impl->Loading && !Impl->Current && !Impl->Closed &&
        (Impl->Features.empty() || !Impl->Features.front()->Base.Registry)) { Impl->Close(); }
}

bool FGameplayScripts::Load(const FServiceRegistry& Services, std::string_view Source, std::string_view Name)
{
    auto& S = *Impl;
    if (S.Sealed || S.Closed) { return false; }
    S.Sealed = true;
    S.Loading = true;
    struct FLoadScope { bool& Busy; ~FLoadScope() { Busy = false; } } Scope{S.Loading};
    S.Services = &Services;
    try
    {
        S.Runtime = Services.Acquire<IScriptRuntime>();
        Require(bool(S.Runtime),"missing Script runtime");
        const auto& Backend = S.Runtime->GetBackendInfo();
        Require(Backend.Language == "Lua" && HasScriptCapability(Backend.Capabilities, EScriptCapability::HostFunctions)
            && HasScriptCapability(Backend.Capabilities, EScriptCapability::Sandboxing)
            && (!S.Options.InstructionsPerCall || HasScriptCapability(Backend.Capabilities, EScriptCapability::InstructionLimit)),
            "incompatible Lua gameplay backend");
        FScriptVMDesc Desc;
        Desc.Name = Name;
        Desc.SourceLoader = S.Options.SourceLoader;
        Desc.MaxInstructionsPerCall = S.Options.InstructionsPerCall;
        S.VM = Checked(S.Runtime->CreateVM(Desc));
        Require(bool(S.VM),"empty Script VM");
        Checked(S.VM->RegisterHostFunction("__GameplayHost", "overBudget",
            [&S](const FScriptHostCallContext&, const FScriptArray&) noexcept
            {
                ++S.Counters.BudgetFailures;
                S.Fail("gameplay action budget exceeded");
                return TScriptResult<V>::Ok({});
            }));
        using FMethod = V (FImpl::FCall::*)(const FScriptArray&);
        const std::pair<const char*, FMethod> Methods[] = {
            {"query",&FImpl::FCall::Query}, {"inspect",&FImpl::FCall::Inspect},
            {"get",&FImpl::FCall::Lookup}, {"isOwner",&FImpl::FCall::IsOwner}, {"resolve",&FImpl::FCall::Resolve}
        };
        for (auto [MethodName, Method] : Methods)
        {
            Checked(S.VM->RegisterHostFunction("__GameplayHost", MethodName,
                [&S, Method](const FScriptHostCallContext&, const FScriptArray& Args) noexcept
                {
                    using R = TScriptResult<V>;
                    try
                    {
                        Require(S.Current != nullptr, "operation outside a gameplay phase");
                        for (const auto& A : Args) { Require(Plain(A), "invalid operation argument"); }
                        return R::Ok((S.Current->*Method)(Args));
                    }
                    catch (const std::exception& E) { S.Fail(E.what()); }
                    catch (...) { S.Fail("gameplay callback failed"); }
                    // Latch errors outside Lua. pcall cannot hide a failed world operation.
                    return R::Ok({});
                }));
        }
        Checked(S.VM->ExecuteSource(GameplayBootstrap, "Maho/Gameplay.lua"));
        auto Main = Checked(S.VM->ExecuteSource(Source, Name));
        Require(Plain(Main), "entry point must not export VM references");
        S.Parse(Checked(S.VM->CallFunction("", "__GameplaySeal")));
        Require(S.Failure.empty(), "load failed");
        return true;
    }
    catch (const std::exception& E) { S.Fail(E.what()); }
    catch (...) { S.Fail("failed to load gameplay declarations"); }
    S.Close();
    return false;
}

std::vector<FGameplayField> GameplayScriptDetail::ParseFields(const V& Data)
{
    std::vector<FGameplayField> Fields;
    const auto& Declarations = List(Get(Data,"Fields"));
    for (auto& Field : Declarations)
    {
        auto K = Kind(Get(Field,"Kind").AsString());
        auto Initial = Snapshot(Get(Field,"Default"));
        if (Initial.IsNull()) { Initial = Zero(K); }
        Require(K != EGameplayScalar::Entity || (Initial.IsInt() && !Initial.AsInt()), "default entity must be null");
        Fields.push_back({Name(Get(Field,"Name")), K, std::move(Initial)});
        auto& Choices = Get(Field,"Values");
        if (Choices.IsNull()) { continue; }
        Require(!List(Choices).empty(), "empty enum");
        for (auto& X : List(Choices))
        {
            Require(X.IsInt() && std::in_range<std::int32_t>(X.AsInt()),"invalid enum option");
            Fields.back().Choices.push_back(static_cast<std::int32_t>(X.AsInt()));
        }
    }
    return Fields;
}

void FGameplayScripts::FImpl::Declare(const V& Data)
{
    auto Label = Name(Get(Data,"Name"));
    Require(Get(Data,"Version").IsInt(), "expected integer schema version");
    auto Version = Get(Data,"Version").AsInt();
    Require(Version > 0 && Version <= UINT32_MAX, "invalid schema version");
    auto Definition = Schema::Dynamic(Label, static_cast<std::uint32_t>(Version), ParseFields(Data));
    Require(bool(Definition), "invalid component " + Label);
    Require(Types.try_emplace(Label,std::move(Definition)).second, "duplicate component " + Label);
}

void FGameplayScripts::FImpl::Parse(const V& Data)
{
    Require(Plain(Data) && Data.IsMap(), "invalid gameplay declarations");
    for (auto& D : List(Get(Data,"Components"))) { Declare(D); }
    DeclareReplication(Data);
    auto& Setup = *Features.emplace_back(std::make_unique<FFeature>(*this,0));
    Setup.Order = INT32_MIN;
    Setup.Label = "GameplaySchemas";
    Setup.Replay = true;
    std::set<std::string> Labels{Setup.Label};
    const auto& Declarations = List(Get(Data,"Features"));
    for (auto& D : Declarations)
    {
        auto& F = *Features.emplace_back(std::make_unique<FFeature>(*this,Features.size()));
        F.Label = Name(Get(D,"Name"));
        Require(Labels.insert(F.Label).second, "duplicate feature " + F.Label);
        const auto& Order = Get(D,"Order");
        Require(Order.IsInt() && std::in_range<std::int32_t>(Order.AsInt()) && Order.AsInt() > INT32_MIN, "invalid feature order");
        F.Order = static_cast<std::int32_t>(Order.AsInt());
        F.Structural = Flag(D,"Structural");
        F.Replay = Flag(D,"Replay");
        for (auto& P : List(Get(D,"Phases"))) { F.Phases.insert(Name(P)); }
        Require(!F.Phases.empty(),"missing lifecycle callbacks");
        SelectExecution(F,D);
        for (bool Write : {false,true})
        {
            for (auto& X : List(Get(D,Write ? "Write" : "Read")))
            {
                auto Key = Name(X);
                auto It = Types.find(Key);
                if (!F.Enabled && It == Types.end()) { continue; }
                Require(It != Types.end(), "unknown component " + Key);
                const auto* Type = It->second.get();
                if (F.Access.insert_or_assign(Key,FAccess{Type,Write}).second) { F.Columns.push_back(Type->Descriptor().TypeId); }
            }
        }
        for (auto& X : List(Get(D,"Commands")))
        {
            auto Key = Name(X);
            if (NetworkCommand(Key))
            {
                Require(!F.Replay, "network submission cannot be replayed");
                F.Submissions.insert(Key);
                continue;
            }
            if (!F.Enabled) { continue; }
            auto It = Operations.find(Key);
            Require(It != Operations.end(),"unknown command " + Key);
            Require(!F.Replay || It->second.ReplaySafe, "unsafe command for replay");
            FBoundOperation Bound{&It->second,{}};
            for (auto& Write : It->second.TargetWrites)
            {
                auto Type = Types.find(Write.Component);
                Require(Type != Types.end(),"unknown command component " + Write.Component);
                const auto Fields = Type->second->Fields();
                const auto Field = std::ranges::find(Fields,Write.Field,&FGameplayField::Name);
                Require(Field != Fields.end() && Field->Writable,"invalid command write " + Write.Component + "." + Write.Field);
                Bound.Writes.push_back({Type->second.get(), static_cast<std::size_t>(Field-Fields.begin())});
                const auto* Id = Type->second->Descriptor().TypeId;
                if (std::find(F.Columns.begin(),F.Columns.end(),Id)==F.Columns.end()) { F.Columns.push_back(Id); }
            }
            F.Commands.emplace(Key,std::move(Bound));
            if (!It->second.AdditionalColumns) { F.JoinWorld = true; continue; }
            for (auto ID : *It->second.AdditionalColumns)
            {
                Require(ID != nullptr, "null command column");
                if (std::find(F.Columns.begin(),F.Columns.end(),ID)==F.Columns.end()) { F.Columns.push_back(ID); }
            }
        }
        if (!F.Enabled) { continue; }
        for (auto& X : List(Get(D,"After"))) { F.Names.push_back(Name(X)); }
        auto Split = F.Names.size();
        for (auto& X : List(Get(D,"Before"))) { F.Names.push_back(Name(X)); }
        for (std::size_t I=0; I<F.Names.size(); ++I) { F.Edges.push_back({F.Names[I], I>=Split}); }
    }
    // Register callbacks in the same stable order the framework uses for Tick.
    std::vector<FFeature*> Ordered;
    for (auto& F : Features) { if (F->Index) { Ordered.push_back(F.get()); } }
    std::stable_sort(Ordered.begin(),Ordered.end(),[](auto* A,auto* B){ return A->Order < B->Order; });
    for (auto* F : Ordered) { BindEvents(*F,Declarations[F->Index-1]); }
    BindDecisions();
    if (Replication && !Replication->Schema().Seal())
    {
        throw std::runtime_error(std::string(Replication->Schema().Error()));
    }
    for (auto& F : Features) { Registration.push_back(F.get()); }
}

std::span<IGameplayFeature* const> FGameplayScripts::Prepare()
{
    if (!Impl->VM || Impl->Installed || Impl->Loading || Impl->Closed || !Impl->Failure.empty()) { return {}; }
    Impl->Installed = true;
    return Impl->Registration;
}
bool FGameplayScripts::InstallFailed()
{
    Impl->Close();
    return Impl->Fail("invalid gameplay feature registration or order");
}

bool FGameplayScripts::FImpl::FFeature::OnAttach(const FGameplayContext& Ctx)
{
    if (!Ctx.Registry || Ctx.Services != Owner.Services || !Owner.VM) { return Owner.Fail("wrong gameplay world"); }
    if (!Enabled) { return true; }
    if (Index && Owner.Replication && !Owner.Replication->IsAttached(*Ctx.Registry))
    {
        return Owner.Fail("replication model is not attached to this gameplay world");
    }
    if (!Index)
    {
        for (auto& [Key, Type] : Owner.Types)
        {
            if (!Ctx.Registry->RegisterComponentRaw(Type->Descriptor())) { return Owner.Fail("component registration failed"); }
        }
    }
    Base = Ctx;
    if (!Phases.contains("OnAttach") || Owner.Dispatch(*this,"OnAttach")) { return true; }
    Base = {};
    return false;
}
void FGameplayScripts::FImpl::FFeature::OnDetach(const FGameplayContext&) noexcept
{
    if (!Enabled) { return; }
    if (Phases.contains("OnDetach")) { Owner.Dispatch(*this,"OnDetach"); }
    Base = {};
    if (!Index) { Owner.Close(); }
}
bool FGameplayScripts::FImpl::FFeature::OnOriginShift(const FVec3d& Delta)
{
    if (!Enabled) { return true; }
    Base.Origin = Base.Origin + Delta;
    return !Phases.contains("OnOriginShift") || Owner.Dispatch(*this,"OnOriginShift",nullptr,Delta);
}
void FGameplayScripts::FImpl::FFeature::Tick(std::string_view Phase, const FGameplayTickContext& Ctx)
{
    if (!Enabled || !Phases.contains(Phase)) { return; }
    if (!(Structural || JoinWorld ? Ctx.SynchronizeAll() : Ctx.SynchronizeColumns(Columns))
        || !Owner.Dispatch(*this,Phase,&Ctx)) { Ctx.Fail(); }
}

bool FGameplayScripts::FImpl::Dispatch(FFeature& Feature, std::string_view Phase,
    const FGameplayTickContext* Tick, const FVec3d& Shift, FEvent* Event) noexcept
{
    try
    {
        Require(VM && Feature.Base.Registry && !Current, "inactive or reentrant gameplay dispatch");
        Require(!Replication || Replication->IsAttached(*Feature.Base.Registry), "detached replication model");
        FCall Call{*this, Feature, *Feature.Base.Registry, Phase, 0, 0, false, {}, {}, 0, {}};
        struct FReset { FCall*& Active; ~FReset() { Active = nullptr; } } Reset{Current};
        Current = &Call;
        ++Counters.Calls;
        const FSimulationClock Empty{};
        auto& Clock = Tick && Tick->Clock ? *Tick->Clock : Empty;
        const double Delta = Tick ? Tick->StepDeltaTime : 0;
        auto Context = V::MakeMap({
            {"actionLimit",V::MakeInt(Options.MaxActionsPerCall)},
            {"Input",Input},{"DeltaTime",V::MakeDouble(Delta)},{"StepDeltaTime",V::MakeDouble(Delta)},
            {"FrameNumber",V::MakeInt(Clock.FrameNumber)},{"FixedStep",V::MakeInt(Clock.CompletedFixedSteps)},
            {"FixedDeltaTime",V::MakeDouble(Feature.Base.FixedDeltaTime)},{"ElapsedTime",V::MakeDouble(Clock.ElapsedTime)},
            {"SubStepIndex",V::MakeInt(Tick ? Tick->SubStepIndex : 0)},
            {"OriginShift",V::MakeArray({V::MakeDouble(Shift.X),V::MakeDouble(Shift.Y),V::MakeDouble(Shift.Z)})}});
        FScriptArray Args{V::MakeInt(Feature.Index), V::MakeString(Phase), std::move(Context)};
        if (Event)
        {
            Call.Invocation = Event->Invocation;
            Args.emplace_back(std::move(Event->Details));
            if (Event->Entity.IsValid())
            {
                Require(Call.Registry.IsAlive(Event->Entity) &&
                    Call.Registry.IsPartitionGroupActive(Call.Registry.GetEntityPartitionGroup(Event->Entity)),
                    "inactive replication entity");
                Call.Observed.insert(Event->Entity.Pack());
                Args.emplace_back(V::MakeInt(static_cast<std::int64_t>(Event->Entity.Pack())));
            }
        }
        auto Response = VM->CallFunction("", "__GameplayDispatch", Args);
        if (!Response && Response.Error.Code == EScriptErrorCode::InstructionLimitExceeded) { ++Counters.BudgetFailures; }
        const auto Packet = Checked(std::move(Response));
        if (Call.Failed) { return false; }
        if (Phase == "OnCommand")
        {
            Require(Event && Packet.IsMap(), "missing command decision");
            auto Decision = Get(Packet,"Decision").AsString();
            if (Decision == "Reject") { return true; }
            if (Decision == "Defer") { Event->Decision = Gameplay::EReplicationDecision::Defer; return true; }
            Require(Decision == "Accept", "invalid command decision");
            Call.Publish(Packet);
            Event->Decision = Gameplay::EReplicationDecision::Accept;
            return true;
        }
        Call.Publish(Packet);
        return true;
    }
    catch (const std::exception& E) { return Fail(E.what()); }
    catch (...) { return Fail("gameplay dispatch failed"); }
}
} // namespace Maho
