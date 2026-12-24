// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <Core/Module/Module.h>
#include <Input/IInput.h>
#include "InputFrames.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace
{

using Maho::EInputModifierType;
using Maho::EInputTriggerEventType;
using Maho::EInputTriggerType;
using Maho::EInputValueType;
using Maho::FInputActionDesc;
using Maho::FInputActionState;
using Maho::FInputKeyMappingDesc;
using Maho::FInputMappingContextDesc;
using Maho::FInputModifierDesc;
using Maho::FInputTriggerDesc;
using Maho::FRawKeySample;
using Maho::FInputValue;

// Squared magnitude below which a vector is treated as "no axis value at all".
inline constexpr float KValueEpsilonSq = 1.0e-12f;

// Floor for every authored duration, so a zero-length trigger cannot divide by zero.
inline constexpr float KMinTriggerSeconds = 1.0e-3f;

// The sentinel rank meaning "no context consumes this key".
inline constexpr std::size_t KNoRank = static_cast<std::size_t>(-1);

// The implicit rule of a mapping that declares no trigger at all: one plain `Down`.
constexpr FInputTriggerDesc KDefaultTrigger{};

// Live state of ONE trigger of ONE mapping (a `Hold` accumulator lives here, not in the desc).
struct FTriggerRuntime
{
    float ElapsedSeconds   = 0.0f;
    float PulseAccumulator = 0.0f;
    bool  bDownLastFrame     = false;
    bool  bActuatedLastFrame = false;
    bool  bHoldFired         = false;
    bool  bTapExpired        = false;
};

// The trigger runtimes of one mapping (parallel to the mapping's effective trigger list).
struct FMappingRuntime
{
    std::vector<FTriggerRuntime> Triggers;
};

// One live mapping context: its description, its runtimes and its registration order.
struct FContextRecord
{
    FInputMappingContextDesc    Desc;
    std::vector<FMappingRuntime> Mappings;
};

// One registered action: its description and the state published for the last frame.
struct FActionRecord
{
    FInputActionDesc Desc;
    FInputActionState State;
};

// Per-frame folding target for one action (reset at the top of every `Tick`).
struct FActionAccumulator
{
    FInputValue            Value{};
    EInputTriggerEventType EventType     = EInputTriggerEventType::None;
    int                    EventPriority = -1;
    float                  ElapsedSeconds = 0.0f;
};

// A mapped key stays claimed even on a tick with no sample for it.
struct FKeyClaim
{
    std::int32_t KeyCode      = 0;
    std::size_t  ConsumerRank = KNoRank;
};

// Squaring a finite float can overflow before a threshold comparison.
[[nodiscard]] double MagnitudeSquared(const FInputValue& Value) noexcept
{
    const double X = Value.X, Y = Value.Y, Z = Value.Z;
    return X * X + Y * Y + Z * Z;
}

// Event precedence used when several triggers of one action fire in the same frame.
//
// A discrete event always beats a passive one (`Triggered` over `Ongoing`), and a terminal event
// (`Completed` / `Canceled`) beats silence -- so a reused action can never keep a stale event.
[[nodiscard]] constexpr int EventPriorityOf(EInputTriggerEventType Type) noexcept
{
    switch (Type)
    {
    case EInputTriggerEventType::Triggered: return 4;
    case EInputTriggerEventType::Started:   return 3;
    case EInputTriggerEventType::Ongoing:   return 2;
    case EInputTriggerEventType::Canceled:  return 1;
    case EInputTriggerEventType::Completed: return 0;
    case EInputTriggerEventType::None:      break;
    }
    return -1;
}

// Whether the event means "an interaction is alive right now".
[[nodiscard]] constexpr bool IsActiveEvent(EInputTriggerEventType Type) noexcept
{
    return Type == EInputTriggerEventType::Started || Type == EInputTriggerEventType::Ongoing
        || Type == EInputTriggerEventType::Triggered;
}

// Clamps a value to the components its value type owns (and normalizes `Digital` to +-1).
[[nodiscard]] FInputValue ClampToValueType(EInputValueType Type, const FInputValue& Value) noexcept
{
    FInputValue Result{};
    switch (Type)
    {
    case EInputValueType::Digital:
        Result.X = (Value.X > 0.0f) ? 1.0f : ((Value.X < 0.0f) ? -1.0f : 0.0f);
        break;
    case EInputValueType::Axis1D:
        Result.X = Value.X;
        break;
    case EInputValueType::Axis2D:
        Result.X = Value.X;
        Result.Y = Value.Y;
        break;
    case EInputValueType::Axis3D:
        Result = Value;
        break;
    }
    return Result;
}

// Applies ONE modifier link.
[[nodiscard]] FInputValue ApplyModifier(const FInputModifierDesc& Modifier, const FInputValue& Value) noexcept
{
    FInputValue Result = Value;
    switch (Modifier.ModifierType)
    {
    case EInputModifierType::Negate:
        Result = FInputValue{
            Modifier.bNegateX ? -Value.X : Value.X,
            Modifier.bNegateY ? -Value.Y : Value.Y,
            Modifier.bNegateZ ? -Value.Z : Value.Z };
        break;
    case EInputModifierType::SwizzleYXZ:
        Result = FInputValue{ Value.Y, Value.X, Value.Z };
        break;
    case EInputModifierType::Scale:
        Result = FInputValue{
            Value.X * Modifier.Scale.X, Value.Y * Modifier.Scale.Y, Value.Z * Modifier.Scale.Z };
        break;
    case EInputModifierType::DeadZone:
    {
        const float Inner     = std::max(Modifier.DeadZoneInner, 0.0f);
        const float Outer     = Modifier.DeadZoneOuter;
        const double Magnitude = std::sqrt(MagnitudeSquared(Value));
        if (!(Outer > Inner))
        {
            // A degenerate band is a hard cut-off, never a divide by zero.
            Result = (Magnitude > Inner) ? Value : FInputValue{};
        }
        else if (!(Magnitude > Inner))
        {
            Result = FInputValue{};
        }
        else
        {
            const double Mapped = std::min((Magnitude - Inner) / (Outer - Inner), 1.0);
            const double Factor = Mapped / Magnitude;
            Result = {static_cast<float>(Value.X * Factor), static_cast<float>(Value.Y * Factor),
                      static_cast<float>(Value.Z * Factor)};
        }
        break;
    }
    case EInputModifierType::Clamp:
    {
        const FInputValue Low{ std::min(Modifier.ClampMin.X, Modifier.ClampMax.X),
            std::min(Modifier.ClampMin.Y, Modifier.ClampMax.Y),
            std::min(Modifier.ClampMin.Z, Modifier.ClampMax.Z) };
        const FInputValue High{ std::max(Modifier.ClampMin.X, Modifier.ClampMax.X),
            std::max(Modifier.ClampMin.Y, Modifier.ClampMax.Y),
            std::max(Modifier.ClampMin.Z, Modifier.ClampMax.Z) };
        Result = FInputValue{ std::clamp(Value.X, Low.X, High.X), std::clamp(Value.Y, Low.Y, High.Y),
            std::clamp(Value.Z, Low.Z, High.Z) };
        break;
    }
    }
    return Result;
}

// Applies a mapping's whole modifier chain, left to right.
[[nodiscard]] FInputValue ApplyModifierChain(std::span<const FInputModifierDesc> Chain,
                                                 FInputValue Value) noexcept
{
    for (const auto& Modifier : Chain)
        Value = ApplyModifier(Modifier, Value);
    return Value;
}

// What one trigger decided for this frame.
struct FTriggerOutcome
{
    EInputTriggerEventType EventType      = EInputTriggerEventType::None;
    float                  ElapsedSeconds = 0.0f;
};

// Advances ONE trigger state machine by one frame.
//
// The six rules are spelled out in `<Input/IInput.h>`; this function is the only place that reads
// `bDownLastFrame`, so a rule can never desynchronize from the shared edges.
//
// bDown     The key is physically down this frame.
// bActuated `bDown` AND the value cleared the trigger's actuation threshold (or the action is
//                  digital, where any press counts).
[[nodiscard]] FTriggerOutcome AdvanceTrigger(const FInputTriggerDesc& Desc, FTriggerRuntime& Runtime,
    bool bDown, bool bActuated, float Dt) noexcept
{
    const bool bJustPressed  = bDown && !Runtime.bDownLastFrame;
    const bool bJustReleased = !bDown && Runtime.bDownLastFrame;

    if (bDown)
    {
        Runtime.ElapsedSeconds += Dt;
    }

    FTriggerOutcome Outcome{};
    Outcome.ElapsedSeconds = Runtime.ElapsedSeconds;

    switch (Desc.TriggerType)
    {
    case EInputTriggerType::Down:
        if (bJustPressed)
        {
            Outcome.EventType = EInputTriggerEventType::Triggered;
        }
        else if (bDown)
        {
            Outcome.EventType = EInputTriggerEventType::Ongoing;
        }
        else if (bJustReleased)
        {
            Outcome.EventType = EInputTriggerEventType::Completed;
        }
        break;

    case EInputTriggerType::Pressed:
        if (bActuated && !Runtime.bActuatedLastFrame)
        {
            Outcome.EventType = EInputTriggerEventType::Triggered;
        }
        break;

    case EInputTriggerType::Released:
        if (bJustReleased)
        {
            Outcome.EventType = EInputTriggerEventType::Triggered;
        }
        break;

    case EInputTriggerType::Hold:
    {
        const float HoldSeconds = std::max(Desc.HoldTimeSeconds, KMinTriggerSeconds);
        if (bJustReleased)
        {
            // The fire either happened or it did not; a release never retracts one that did.
            Outcome.EventType = Runtime.bHoldFired ? EInputTriggerEventType::Completed
                                                   : EInputTriggerEventType::Canceled;
        }
        else if (bDown && !Runtime.bHoldFired && Runtime.ElapsedSeconds >= HoldSeconds)
        {
            Runtime.bHoldFired = true;
            Outcome.EventType  = EInputTriggerEventType::Triggered;
        }
        else if (bDown)
        {
            Outcome.EventType = bJustPressed ? EInputTriggerEventType::Started
                                             : EInputTriggerEventType::Ongoing;
        }
        break;
    }

    case EInputTriggerType::Tap:
    {
        const float MaxHoldSeconds = std::max(Desc.TapMaxTimeSeconds, KMinTriggerSeconds);
        if (bJustReleased)
        {
            Outcome.EventType = (Runtime.ElapsedSeconds <= MaxHoldSeconds)
                ? EInputTriggerEventType::Triggered
                : EInputTriggerEventType::Canceled;
        }
        else if (bDown && Runtime.ElapsedSeconds > MaxHoldSeconds)
        {
            // The window closed while the key is still down: say so ONCE, then stay silent.
            if (!Runtime.bTapExpired)
            {
                Runtime.bTapExpired = true;
                Outcome.EventType   = EInputTriggerEventType::Canceled;
            }
        }
        else if (bDown)
        {
            Outcome.EventType = bJustPressed ? EInputTriggerEventType::Started
                                             : EInputTriggerEventType::Ongoing;
        }
        break;
    }

    case EInputTriggerType::Pulse:
    {
        const float IntervalSeconds = std::max(Desc.PulseIntervalSeconds, KMinTriggerSeconds);
        if (bJustPressed)
        {
            Runtime.PulseAccumulator = 0.0f;
            Outcome.EventType        = EInputTriggerEventType::Triggered;
        }
        else if (bJustReleased)
        {
            Outcome.EventType = EInputTriggerEventType::Completed;
        }
        else if (bDown)
        {
            Runtime.PulseAccumulator += Dt;
            if (Runtime.PulseAccumulator >= IntervalSeconds)
            {
                // At most one pulse per frame: a long step can never flood the event list.
                Runtime.PulseAccumulator -= IntervalSeconds;
                if (Runtime.PulseAccumulator >= IntervalSeconds)
                {
                    Runtime.PulseAccumulator = 0.0f;
                }
                Outcome.EventType = EInputTriggerEventType::Triggered;
            }
            else
            {
                Outcome.EventType = EInputTriggerEventType::Ongoing;
            }
        }
        break;
    }
    }

    Runtime.bDownLastFrame     = bDown;
    Runtime.bActuatedLastFrame = bActuated;
    if (bJustReleased)
    {
        // Every per-interaction accumulator restarts with the next press, never mid-air.
        Runtime.ElapsedSeconds   = 0.0f;
        Runtime.PulseAccumulator = 0.0f;
        Runtime.bHoldFired       = false;
        Runtime.bTapExpired      = false;
    }
    return Outcome;
}

class FInputModule final
    : public Maho::IModule
    , public Maho::IInputService
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        return Context.Services.Register<Maho::IInputService>(this) &&
               Context.Services.Register<Maho::IInputFrames>(&Frames);
    }

    // Both services are synchronous members. Core closes admission and
    // drains both sets of leases before destruction, including on rollback.
    void Shutdown(Maho::FModuleContext&) noexcept override {}

    bool RegisterAction(const FInputActionDesc& Desc) override;
    bool AddMappingContext(const FInputMappingContextDesc& Desc) override;
    bool RemoveMappingContext(std::uint64_t ContextId) noexcept override;
    bool SetContextPriority(std::uint64_t ContextId, std::int32_t Priority) noexcept override;

    void Tick(std::span<const FRawKeySample> Samples, float DeltaSeconds) override;

    [[nodiscard]] const FInputActionState* GetActionState(std::uint64_t ActionId) const noexcept override;
    [[nodiscard]] std::span<const FInputActionState> GetFrameEvents() const noexcept override;

    void Clear() noexcept override;

private:
    [[nodiscard]] FActionRecord* FindAction(std::uint64_t ActionId) noexcept;
    [[nodiscard]] const FActionRecord* FindAction(std::uint64_t ActionId) const noexcept;
    [[nodiscard]] std::size_t FindContextIndex(std::uint64_t ContextId) const noexcept;

    [[nodiscard]] static const FRawKeySample* FindSample(std::span<const FRawKeySample> Samples,
        std::int32_t KeyCode) noexcept;

    [[nodiscard]] std::size_t ConsumerRank(std::int32_t KeyCode) const noexcept;

    // Rebuilds a context's trigger runtimes after an insert or a replacement.
    void ResetContextRuntimes(FContextRecord& Record);

    // Folds one reported event of one mapping into its action's accumulator.
    void FoldEvent(std::size_t ActionIndex, const FInputValue& Value, const FTriggerOutcome& Outcome);

    Maho::FInputFrames Frames;
    std::vector<FActionRecord>     Actions;
    std::vector<FContextRecord>    Contexts;
    std::vector<FInputActionState> FrameEvents;

    // Scratch storage retains its capacity across ticks.
    std::vector<std::size_t>       ContextOrder;
    std::vector<FKeyClaim>         KeyClaims;
    std::vector<FActionAccumulator> Accumulators;
};

bool FInputModule::RegisterAction(const FInputActionDesc& Desc)
{
    if (!Desc.ActionId)
        return false;

    FActionRecord Record{Desc, {}};
    Record.State.ActionId = Desc.ActionId;
    Record.State.ValueType = Desc.ValueType;
    if (auto* Existing = FindAction(Desc.ActionId))
        *Existing = std::move(Record);
    else
        Actions.push_back(std::move(Record));
    return true;
}

bool FInputModule::AddMappingContext(const FInputMappingContextDesc& Desc)
{
    if (!Desc.ContextId)
        return false;

    // Build the parallel runtime arrays before replacing a live context.
    // A failed allocation must leave every old trigger index usable.
    FContextRecord Record{Desc, {}};
    ResetContextRuntimes(Record);
    const auto Index = FindContextIndex(Desc.ContextId);
    if (Index < Contexts.size())
        Contexts[Index] = std::move(Record);
    else
        Contexts.push_back(std::move(Record));
    return true;
}

bool FInputModule::RemoveMappingContext(std::uint64_t ContextId) noexcept
{
    const std::size_t Index = FindContextIndex(ContextId);
    if (Index >= Contexts.size())
    {
        return false;
    }

    Contexts.erase(Contexts.begin() + static_cast<std::ptrdiff_t>(Index));
    return true;
}

bool FInputModule::SetContextPriority(std::uint64_t ContextId, std::int32_t Priority) noexcept
{
    const std::size_t Index = FindContextIndex(ContextId);
    if (Index >= Contexts.size())
    {
        return false;
    }

    Contexts[Index].Desc.Priority = Priority;
    return true;
}

void FInputModule::Clear() noexcept
{
    Actions.clear();
    Contexts.clear();
    FrameEvents.clear();
    ContextOrder.clear();
    KeyClaims.clear();
    Accumulators.clear();
}

// frame evaluation

void FInputModule::Tick(std::span<const FRawKeySample> Samples, float DeltaSeconds)
{
    const float Dt = (std::isfinite(DeltaSeconds) && DeltaSeconds > 0.0f) ? DeltaSeconds : 0.0f;

    // Rank by descending priority, then registration order.
    ContextOrder.clear();
    ContextOrder.reserve(Contexts.size());
    for (std::size_t Index = 0; Index < Contexts.size(); ++Index)
    {
        ContextOrder.push_back(Index);
    }
    std::sort(ContextOrder.begin(), ContextOrder.end(),
        [this](std::size_t Lhs, std::size_t Rhs) noexcept
        {
            const std::int32_t LhsPriority = Contexts[Lhs].Desc.Priority;
            const std::int32_t RhsPriority = Contexts[Rhs].Desc.Priority;
            if (LhsPriority != RhsPriority)
            {
                return LhsPriority > RhsPriority;
            }
            return Lhs < Rhs; // the vector retains registration order
        });

    // Claim every mapped key in rank order. Omitting an up key from later
    // sample batches must not leak a release into a suspended context.
    KeyClaims.clear();
    for (std::size_t Rank = 0; Rank < ContextOrder.size(); ++Rank)
    {
        const auto& Context = Contexts[ContextOrder[Rank]].Desc;
        if (!Context.bConsumeInput)
            continue;
        for (const auto& Mapping : Context.Mappings)
        {
            if (ConsumerRank(Mapping.KeyCode) == KNoRank)
                KeyClaims.push_back({Mapping.KeyCode, Rank});
        }
    }

    // One accumulator per registered action.
    Accumulators.assign(Actions.size(), FActionAccumulator{});
    // Reserve before mutating any runtime or previously published event.
    FrameEvents.reserve(Actions.size());
    FrameEvents.clear();

    // Evaluate mappings in context order.
    for (std::size_t Rank = 0; Rank < ContextOrder.size(); ++Rank)
    {
        FContextRecord& Context = Contexts[ContextOrder[Rank]];
        for (std::size_t MappingIndex = 0; MappingIndex < Context.Desc.Mappings.size(); ++MappingIndex)
        {
            const FInputKeyMappingDesc& Mapping = Context.Desc.Mappings[MappingIndex];
            FMappingRuntime&            Runtime = Context.Mappings[MappingIndex];

            if (Runtime.Triggers.empty() || ConsumerRank(Mapping.KeyCode) < Rank)
            {
                continue;
            }

            const FActionRecord* Action = FindAction(Mapping.ActionId);
            if (Action == nullptr)
            {
                continue;
            }
            const std::size_t ActionIndex =
                static_cast<std::size_t>(Action - Actions.data());

            const FRawKeySample* Sample = FindSample(Samples, Mapping.KeyCode);
            const bool           bDown  = (Sample != nullptr) && Sample->bDown;

            // Even a clamp with a positive minimum must leave releases at zero.
            FInputValue Value{};
            if (bDown)
            {
                auto Raw = Sample->Value;
                if (!(MagnitudeSquared(Raw) > KValueEpsilonSq))
                    Raw = {1.0f, 0.0f, 0.0f};
                Raw = {Raw.X * Mapping.Scale.X, Raw.Y * Mapping.Scale.Y, Raw.Z * Mapping.Scale.Z};
                Value = ClampToValueType(Action->Desc.ValueType, ApplyModifierChain(Mapping.Modifiers, Raw));
            }
            const double LengthSq = MagnitudeSquared(Value);
            const bool bDigital = Action->Desc.ValueType == EInputValueType::Digital;

            for (std::size_t TriggerIndex = 0; TriggerIndex < Runtime.Triggers.size(); ++TriggerIndex)
            {
                const FInputTriggerDesc& Trigger =
                    Mapping.Triggers.empty() ? KDefaultTrigger : Mapping.Triggers[TriggerIndex];

                const double Threshold = std::max(Trigger.ActuationThreshold, 0.0f);
                const bool  bActuated =
                    bDown && (bDigital || (LengthSq >= (Threshold * Threshold)));

                const FTriggerOutcome Outcome = AdvanceTrigger(
                    Trigger, Runtime.Triggers[TriggerIndex], bDown, bActuated, Dt);

                if (Outcome.EventType != EInputTriggerEventType::None)
                {
                    FoldEvent(ActionIndex, Value, Outcome);
                }
            }
        }
    }

    // Publish even silent states and collect events in registration order.
    for (std::size_t ActionIndex = 0; ActionIndex < Actions.size(); ++ActionIndex)
    {
        const FActionAccumulator& Accum = Accumulators[ActionIndex];
        FInputActionState&        State = Actions[ActionIndex].State;

        State.ActionId       = Actions[ActionIndex].Desc.ActionId;
        State.ValueType      = Actions[ActionIndex].Desc.ValueType;
        State.Value          = Accum.Value;
        State.EventType      = Accum.EventType;
        State.ElapsedSeconds = Accum.ElapsedSeconds;
        State.bActive        = IsActiveEvent(Accum.EventType);

        if (Accum.EventType != EInputTriggerEventType::None)
        {
            FrameEvents.push_back(State);
        }
    }
}

void FInputModule::FoldEvent(std::size_t ActionIndex, const FInputValue& Value,
    const FTriggerOutcome& Outcome)
{
    FActionAccumulator& Accum = Accumulators[ActionIndex];

    const int Priority = EventPriorityOf(Outcome.EventType);
    if (Priority > Accum.EventPriority)
    {
        Accum.EventPriority = Priority;
        Accum.EventType     = Outcome.EventType;
    }

    // Per component, the larger magnitude wins: two keys on one axis compose, they never sum.
    if (std::fabs(Value.X) > std::fabs(Accum.Value.X))
    {
        Accum.Value.X = Value.X;
    }
    if (std::fabs(Value.Y) > std::fabs(Accum.Value.Y))
    {
        Accum.Value.Y = Value.Y;
    }
    if (std::fabs(Value.Z) > std::fabs(Accum.Value.Z))
    {
        Accum.Value.Z = Value.Z;
    }

    Accum.ElapsedSeconds = std::max(Accum.ElapsedSeconds, Outcome.ElapsedSeconds);
}

// queries

const FInputActionState* FInputModule::GetActionState(std::uint64_t ActionId) const noexcept
{
    const FActionRecord* Record = FindAction(ActionId);
    return (Record != nullptr) ? &Record->State : nullptr;
}

std::span<const FInputActionState> FInputModule::GetFrameEvents() const noexcept
{
    return std::span<const FInputActionState>(FrameEvents.data(), FrameEvents.size());
}

// private helpers

FActionRecord* FInputModule::FindAction(std::uint64_t ActionId) noexcept
{
    return const_cast<FActionRecord*>(static_cast<const FInputModule*>(this)->FindAction(ActionId));
}

const FActionRecord* FInputModule::FindAction(std::uint64_t ActionId) const noexcept
{
    for (const FActionRecord& Record : Actions)
    {
        if (Record.Desc.ActionId == ActionId)
        {
            return &Record;
        }
    }
    return nullptr;
}

std::size_t FInputModule::FindContextIndex(std::uint64_t ContextId) const noexcept
{
    for (std::size_t Index = 0; Index < Contexts.size(); ++Index)
    {
        if (Contexts[Index].Desc.ContextId == ContextId)
        {
            return Index;
        }
    }
    return Contexts.size();
}

const FRawKeySample* FInputModule::FindSample(std::span<const FRawKeySample> Samples,
    std::int32_t KeyCode) noexcept
{
    for (const FRawKeySample& Sample : Samples)
    {
        if (Sample.KeyCode == KeyCode)
        {
            return &Sample;
        }
    }
    return nullptr;
}

std::size_t FInputModule::ConsumerRank(std::int32_t KeyCode) const noexcept
{
    for (const FKeyClaim& Claim : KeyClaims)
    {
        if (Claim.KeyCode == KeyCode)
        {
            return Claim.ConsumerRank;
        }
    }
    return KNoRank;
}

void FInputModule::ResetContextRuntimes(FContextRecord& Record)
{
    Record.Mappings.assign(Record.Desc.Mappings.size(), FMappingRuntime{});
    for (std::size_t MappingIndex = 0; MappingIndex < Record.Desc.Mappings.size(); ++MappingIndex)
    {
        const FInputKeyMappingDesc& Mapping = Record.Desc.Mappings[MappingIndex];
        // An empty trigger list still needs ONE runtime: the implicit `Down` rule.
        const std::size_t TriggerCount = Mapping.Triggers.empty() ? 1u : Mapping.Triggers.size();
        Record.Mappings[MappingIndex].Triggers.assign(TriggerCount, FTriggerRuntime{});
    }
}

} // namespace

MAHO_IMPLEMENT_MODULE(FInputModule, "Input", nullptr)
