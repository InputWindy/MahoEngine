// Copyright (c) 2026 Maho Engine contributors.
#include <ReplicationFeature/PredictionMovement.h>

#include <GameplayFramework/SimulationClock.h>
#include <GameplaySchema/GameplayFields.h>

namespace Maho::Gameplay
{
namespace
{
using FId = std::uint64_t;
using FValue = FGameplayValue;
using C = ECommandResult;
using D = EReplicationDecision;
using P = EPredictionResult;

template<std::size_t N>
constexpr const char* CommandName() { return N == 2 ? "Move2D" : "Move3D"; }

template<std::size_t N>
bool Finite(const TMovementPose<N>& Pose)
{
    for (std::size_t I = 0; I < N; ++I)
        if (!std::isfinite(Pose.Position[I]) || !std::isfinite(Pose.Velocity[I])) return false;
    return true;
}

template<std::size_t N>
bool Advance(TMovementPose<N>& Pose, const std::array<float, N>& Axis, double Speed, double Dt)
{
    double Squared = 0;
    for (float V : Axis)
    {
        if (!std::isfinite(V) || std::abs(V) > 1) return false;
        Squared += static_cast<double>(V) * V;
    }
    // Diagonal travel obeys the same speed limit. The server supplies dt.
    const auto Scale = Speed / std::sqrt((std::max)(1.0, Squared));
    for (std::size_t I = 0; I < N; ++I)
    {
        Pose.Velocity[I] = Axis[I] * Scale;
        Pose.Position[I] = std::fma(Pose.Velocity[I], Dt, Pose.Position[I]);
    }
    return Finite(Pose);
}

bool Id(const FValue& Map, std::string_view Name, FId& Value)
{
    const auto* Field = Map.FindMapValue(Name);
    if (!Field) return false;
    const auto Text = Field->AsString();
    if (Text.size() != 16) return false;
    const auto Result = std::from_chars(Text.data(), Text.data() + Text.size(), Value, 16);
    return Result.ec == std::errc{} && Result.ptr == Text.data() + Text.size();
}
} // namespace

template<std::size_t N>
TMovementProtocol<N>::TMovementProtocol(double UnitsPerSecond) : Speed(UnitsPerSecond)
{
    using GameplayFields::Input;
    std::vector<TGameplayField<FState>> Fields{
        Input<FState>("Step", &FState::Step), Input<FState>("Revision", &FState::Revision),
        Input<FState>("Teleport", &FState::Teleport)};
    for (std::size_t I = 0; I < N; ++I)
    {
        Fields.push_back(Input<FState>("Position", [I](auto& S) -> auto& { return S.Pose.Position[I]; }));
        Fields.back().Field.Name += "XYZ"[I];
        Fields.push_back(Input<FState>("Velocity", [I](auto& S) -> auto& { return S.Pose.Velocity[I]; }));
        Fields.back().Field.Name += "XYZ"[I];
    }
    Fields.push_back(Input<FState>("Through", &FState::Through));
    Fields.push_back(Input<FState>("Grant", &FState::Grant));
    Type = FGameplaySchema::Native<FState>(N == 2 ? "Movement2D" : "Movement3D", std::move(Fields), true);
}

template<std::size_t N>
bool TMovementProtocol<N>::Bind(FReplicationModel& Model, std::uint32_t Owner, std::uint32_t Remote,
    std::uint32_t Command, FRule Rule)
{
    if (!Type || !std::isfinite(Speed) || Speed <= 0 || !Owner || !Remote || !Command || Owner == Remote)
        return false;
    auto& Schema = Model.Schema();
    FReplicationDomain Correction{Owner, "Correction", Type.get(), {}, EReplicationAudience::Owner};
    FReplicationDomain Motion{Remote, "Motion", Type.get(), {}, EReplicationAudience::NonOwnerRelevant};
    for (const auto& F : Type->Fields())
    {
        Correction.Fields.push_back({F.Name});
        if (F.Name != "Through" && F.Name != "Grant") Motion.Fields.push_back({F.Name});
    }
    using E = EGameplayScalar;
    if (!Schema.AddDomain(std::move(Correction)) || !Schema.AddDomain(std::move(Motion)) ||
        !Schema.AddCommand({Command, CommandName<N>(), 1, {
            {"Input", E::UInt64}, {"Teleport", E::UInt64}, {"Axis", N == 2 ? E::Float2 : E::Float3}}}))
        return false;
    return Model.Role() == EReplicationRole::Subscriber ||
        (Model.ProtectWatermark(Owner, "Grant", "Through") &&
        Model.Handle(CommandName<N>(), [this, Rule = std::move(Rule)](const auto& Cmd) { return Handle(Cmd, Rule); }));
}

template<std::size_t N>
bool TMovementProtocol<N>::Correct(FState& Row, FId Step, const FPose& Pose, bool Teleport)
{
    if (!Finite(Pose) || Step < Row.Step || Row.Revision == UINT64_MAX || (Teleport && Row.Teleport == UINT64_MAX))
        return false;
    if (Teleport)
    {
        ++Row.Teleport;
        Row.Through = Row.Grant = 0;
    }
    ++Row.Revision;
    Row.Step = Step;
    Row.Pose = Pose;
    return true;
}

template<std::size_t N>
D TMovementProtocol<N>::Handle(const FReplicationInvocation& Cmd, const FRule& Rule) const
{
    const auto* Clock = Cmd.Registry.GetSingleton<FSimulationClock>();
    const auto* Identity = Cmd.Registry.GetComponentConst<FReplicationComponent>(Cmd.Entity);
    const auto* Row = Cmd.Registry.GetComponentConst<FState>(Cmd.Entity);
    const auto* AxisValue = Cmd.Data.FindMapValue("Axis");
    const auto* Values = AxisValue ? AxisValue->TryGetArray() : nullptr;
    FId Number{}, Teleport{};
    if (!Clock || !Identity || !Row || !Values || Values->size() != N || !Id(Cmd.Data, "Input", Number) ||
        !Id(Cmd.Data, "Teleport", Teleport) || Teleport != Row->Teleport || !Number ||
        (Row->Grant == Identity->AuthorityEpoch && Number <= Row->Through)) return D::Reject;
    std::array<float, N> Axis;
    for (std::size_t I = 0; I < N; ++I) Axis[I] = static_cast<float>((*Values)[I].AsDouble());
    auto Pose = Row->Pose;
    if (!Advance(Pose, Axis, Speed, Clock->FixedDeltaTime)) return D::Reject;
    // Consume at most the fixed steps just completed. A catch-up tick can
    // run several moves, while idle time never builds up a burst allowance.
    if (Clock->CompletedFixedSteps <= Row->Step) return D::Defer;
    const auto First = Clock->FixedStepCount
        ? Clock->CompletedFixedSteps - Clock->FixedStepCount + 1 : Clock->CompletedFixedSteps;
    const auto Step = (std::max)(Row->Step + 1, First);
    if (Rule && !Rule(Cmd, Pose)) return D::Reject;
    auto Next = *Row;
    if (!Correct(Next, Step, Pose)) return D::Reject;
    Next.Through = Number;
    Next.Grant = Identity->AuthorityEpoch;
    const auto Fields = Type->Fields();
    for (std::size_t I = 0; I < Fields.size(); ++I)
        if (!Cmd.Set(Cmd.Entity, *Type, Fields[I].Name, Type->Read(&Next, I))) return D::Reject;
    return D::Accept;
}

template<std::size_t N>
TMovementPrediction<N>::TMovementPrediction(const TMovementProtocol<N>& In, FMovementPresentation Options)
    : Protocol(In), Config(Options), Remote(Options.RemoteSamples) {}

template<std::size_t N>
void TMovementPrediction<N>::Reset() noexcept
{
    Local.reset();
    Remote.Clear();
    Source = nullptr;
    Entity = {};
    Scope = {};
    ObjectId = Grant = LastStep = 0;
    Generation = 0;
    FixedSeconds = Remaining = 0;
    Latest = {};
    Offset = {};
}

template<std::size_t N>
bool TMovementPrediction<N>::Simulate(FPose& Pose, const FInput& Input) const
{
    return Advance(Pose, Input.Axis, Protocol.Speed, Input.Dt);
}

template<std::size_t N>
P TMovementPrediction<N>::Sync(const FReplicationModel& Model, const IECSRegistry& World,
    FReplicationScope Session, FId Object)
{
    if (!Model.Commands(Session) || !Model.IsAttached(World) || (Source && Source != &Model) ||
        !Config.MaxPending || !Config.RemoteSamples ||
        !(Config.CorrectionSeconds >= 0) || !std::isfinite(Config.CorrectionSeconds) ||
        !(Config.SnapDistance >= 0) || !std::isfinite(Config.SnapDistance) ||
        !(Config.MaxExtrapolationSteps >= 0) || !std::isfinite(Config.MaxExtrapolationSteps))
        return P::Failed;
    const auto E = Model.Resolve(Object);
    const auto* Clock = World.GetSingleton<FSimulationClock>();
    const auto* Identity = World.GetComponentConst<FReplicationComponent>(E);
    const auto* Row = World.GetComponentConst<TMovementState<N>>(E);
    if (!Clock || !Identity || !Row || !Row->Revision || !Finite(Row->Pose))
    {
        Reset();
        return P::Gap;
    }
    const auto OwnerGrant = Model.IsOwner(E) ? Identity->AuthorityEpoch : 0;
    const bool Same = Scope == Session && Entity == E && ObjectId == Object &&
        Generation == Identity->Generation && Grant == OwnerGrant && FixedSeconds == Clock->FixedDeltaTime;
    if (Same && Row->Revision <= Latest.Revision) return P::Stale;
    const bool Restart = !Same || Latest.Teleport != Row->Teleport;
    const auto Through = Row->Grant == OwnerGrant ? Row->Through : 0;
    auto Result = P::Success;
    if (Restart)
    {
        Reset();
        if (OwnerGrant)
        {
            const bool Resume = Issued.Scope == Session && Issued.Object == Object &&
                Issued.Generation == Identity->Generation && Issued.Grant == OwnerGrant &&
                Issued.Teleport == Row->Teleport;
            Local = std::make_unique<FDriver>(Row->Pose, Config.MaxPending, Through,
                Row->Revision, Resume ? Issued.Number : 0);
            if (Resume) LastStep = Issued.Step;
        }
    }
    else if (Local)
    {
        const auto Before = Local->Predicted();
        Result = Local->Correct(Row->Revision, Through, Row->Pose,
            [this](auto& S, const auto& I) { return Simulate(S, I); });
        if (Result == P::Success) Smooth(Before);
        else if (Result == P::Gap) { Offset = {}; Remaining = 0; }
        else return Result;
    }
    if (!OwnerGrant)
    {
        if (!Restart && Row->Step <= Latest.Step) Remote.Clear();
        if (!Remote.Insert(Row->Step, Row->Pose)) return P::Failed;
    }
    Latest = *Row;
    Source = &Model;
    FixedSeconds = Clock->FixedDeltaTime;
    Entity = E;
    ObjectId = Object;
    Generation = Identity->Generation;
    Grant = OwnerGrant;
    Scope = Session;
    return Result;
}

template<std::size_t N>
C TMovementPrediction<N>::Submit(FReplicationModel& Model, const IECSRegistry& World, FAxis Axis, FId Step)
{
    const auto* Lane = Model.Commands(Scope);
    if (!Local || !Lane || Source != &Model || !Model.IsAttached(World) ||
        !Model.IsOwner(Entity) || Model.Resolve(ObjectId) != Entity)
        return C::WrongScope;
    const auto* Id = World.GetComponentConst<FReplicationComponent>(Entity);
    const auto* Row = World.GetComponentConst<TMovementState<N>>(Entity);
    const auto* Clock = World.GetSingleton<FSimulationClock>();
    if (!Id || !Row || !Clock || Id->AuthorityEpoch != Grant || Id->Generation != Generation ||
        Row->Revision != Latest.Revision || Clock->FixedDeltaTime != FixedSeconds) return C::WrongScope;
    if (!Step) Step = Clock->CompletedFixedSteps;
    if (Step <= LastStep || Step > Clock->CompletedFixedSteps) return C::Stale;
    if (Lane->Confirmed() >= UINT64_MAX - Lane->Pending() || Local->Last() == UINT64_MAX) return C::Capacity;
    const auto Sequence = Lane->Confirmed() + Lane->Pending() + 1;
    FScriptArray Values;
    for (float X : Axis) Values.push_back(FValue::MakeDouble(X));
    auto Data = FValue::MakeMap({{"Axis", FValue::MakeArray(std::move(Values))},
        {"Input", GameplayFields::ToScalar(Local->Last() + 1)}, {"Teleport", GameplayFields::ToScalar(Row->Teleport)}});
    C Sent = C::Invalid;
    const auto Result = Local->Predict(Sequence, {Axis, FixedSeconds},
        [this](auto& S, const auto& I) { return Simulate(S, I); },
        [&](FId) noexcept
        {
            Sent = Model.Submit(Entity, CommandName<N>(), Data);
            return Sent == C::Success;
        });
    if (Result == P::Capacity) return C::WindowFull;
    if (Result == P::Success)
    {
        LastStep = Step;
        Issued = {Scope, ObjectId, Grant, Row->Teleport, Local->Last(), LastStep, Generation};
    }
    return Sent;
}

template<std::size_t N>
P TMovementPrediction<N>::Decisions(FReplicationScope Session, const FCommandDecisions& Range)
{
    if (!Local || Scope != Session) return P::Stale;
    const auto Before = Local->Predicted();
    const auto Result = Local->Decisions(Range, [this](auto& S, const auto& I) { return Simulate(S, I); });
    if (Result == P::Success) Smooth(Before);
    return Result;
}

template<std::size_t N>
void TMovementPrediction<N>::Smooth(const FPose& Before)
{
    const auto& After = Local->Predicted();
    if (Before.Position == After.Position) return;
    double Distance = 0;
    for (std::size_t I = 0; I < N; ++I)
    {
        Offset[I] += Before.Position[I] - After.Position[I];
        Distance = std::hypot(Distance, Offset[I]);
    }
    Remaining = Distance <= Config.SnapDistance ? Config.CorrectionSeconds : 0;
    if (!Remaining) Offset = {};
}

template<std::size_t N>
auto TMovementPrediction<N>::Present(double Delta) -> std::optional<FPose>
{
    if (!Local || Delta < 0 || !std::isfinite(Delta)) return {};
    auto Result = Local->Predicted();
    if (Remaining > 0)
    {
        const auto Next = (std::max)(0.0, Remaining - Delta);
        for (std::size_t I = 0; I < N; ++I)
        {
            Offset[I] *= Next / Remaining;
            Result.Position[I] += Offset[I];
        }
        Remaining = Next;
    }
    return Result;
}

template<std::size_t N>
auto TMovementPrediction<N>::Sample(FId Step, double Fraction) const -> std::optional<FPose>
{
    if (Local || !Remote.Size() || !(Fraction >= 0 && Fraction < 1)) return {};
    if (Step > Latest.Step || (Step == Latest.Step && Fraction > 0))
    {
        const double Extra = static_cast<double>(Step - Latest.Step) + Fraction;
        if (Extra > Config.MaxExtrapolationSteps) return {};
        auto Result = Latest.Pose;
        for (std::size_t I = 0; I < N; ++I)
            Result.Position[I] = std::fma(Result.Velocity[I], Extra * FixedSeconds, Result.Position[I]);
        if (!Finite(Result)) return {};
        return Result;
    }
    return Remote.Sample(Step, Fraction, Config.MaxInterpolationGap, [](FPose A, const FPose& B, double Alpha)
    {
        for (std::size_t I = 0; I < N; ++I)
        {
            A.Position[I] = std::lerp(A.Position[I], B.Position[I], Alpha);
            A.Velocity[I] = std::lerp(A.Velocity[I], B.Velocity[I], Alpha);
        }
        return A;
    });
}

template class TMovementProtocol<2>;
template class TMovementProtocol<3>;
template class TMovementPrediction<2>;
template class TMovementPrediction<3>;
} // namespace Maho::Gameplay
