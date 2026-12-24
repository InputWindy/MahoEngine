// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

namespace Maho
{

// Three raw components shared by key samples, modifiers and action states.
struct FInputValue
{
    float X = 0, Y = 0, Z = 0;
};

// Values and trigger ordinals follow Maho2.
enum class EInputValueType : std::uint8_t
{
    Digital = 0, ///< On/off button: `Value.X` is `+1` down, `-1` inverted down, `0` up.
    Axis1D  = 1, ///< One scalar in `Value.X` (throttle, wheel, trigger pressure).
    Axis2D  = 2, ///< Two axes in `Value.X` / `Value.Y` (stick, WASD movement).
    Axis3D  = 3, ///< Three axes (3D mouse, motion-controller delta).
};

// Down reports Triggered, Ongoing, then Completed. Pressed fires on
// entering actuation, Released on key-up. Hold fires once on reaching
// its duration, otherwise cancels on release. Tap fires on a short
// release and cancels on expiry and on a late release. Pulse fires on
// press, then at most once per tick while held. Durations floor at 1 ms.
enum class EInputTriggerType : std::uint8_t
{
    Down     = 0,
    Pressed  = 1,
    Released = 2,
    Hold     = 3,
    Tap      = 4,
    Pulse    = 5,
};

/// @brief What one action reports for ONE frame (`None` means "registered but silent this frame").
enum class EInputTriggerEventType : std::uint8_t
{
    None      = 0, ///< No interaction this frame (also the state of an action nobody maps).
    Started   = 1, ///< A timed interaction began (press frame of `Hold` / `Tap`).
    Ongoing   = 2, ///< The interaction is alive but has not fired yet (or keeps being held).
    Triggered = 3, ///< The discrete fire (edge of `Pressed`, threshold of `Hold`, pulse tick, ...).
    Completed = 4, ///< The interaction ended normally (release after the fire).
    Canceled  = 5, ///< The interaction ended WITHOUT firing (released too early, held too long).
};

/// @brief One link of a mapping's modifier chain (applied left to right, in declared order).
enum class EInputModifierType : std::uint8_t
{
    Negate     = 0, ///< Per-axis sign flip (`bNegateX` / `bNegateY` / `bNegateZ`).
    SwizzleYXZ = 1, ///< Fixed permutation `(X, Y, Z) -> (Y, X, Z)`: the "this stick is rotated" fix.
    Scale      = 2, ///< Component-wise multiply by `Scale`.
    DeadZone   = 3, ///< Radial dead zone remapping `[DeadZoneInner, DeadZoneOuter]` onto `[0, 1]`.
    Clamp      = 4, ///< Component-wise clamp to `[ClampMin, ClampMax]` (min/max are normalized).
};

/// @brief What an action IS: its identity, its readable name and its value shape.
struct FInputActionDesc
{
    std::uint64_t   ActionId  = 0; ///< Stable caller-chosen key (`0` is reserved = "no action").
    std::string     Name;          ///< Diagnostic name (`"Move"`, `"Fire"`); never used as a key.
    EInputValueType ValueType = EInputValueType::Digital;
};

/// @brief One modifier link. Only the fields its `ModifierType` reads are meaningful; the rest are
///        neutral defaults, so a chain is authored as a braced list.
struct FInputModifierDesc
{
    EInputModifierType ModifierType = EInputModifierType::Scale;

    FInputValue Scale{ 1.0f, 1.0f, 1.0f }; ///< `Scale` link: component-wise multiplier.
    bool  bNegateX = false;          ///< `Negate` link: flip `X`.
    bool  bNegateY = false;          ///< `Negate` link: flip `Y`.
    bool  bNegateZ = false;          ///< `Negate` link: flip `Z`.

    float DeadZoneInner = 0.2f; ///< `DeadZone` link: below this magnitude the value is zero.
    float DeadZoneOuter = 1.0f; ///< `DeadZone` link: at/above this the magnitude saturates at one.

    FInputValue ClampMin{ -1.0f, -1.0f, -1.0f }; ///< `Clamp` link: lower bound per axis.
    FInputValue ClampMax{ 1.0f, 1.0f, 1.0f };    ///< `Clamp` link: upper bound per axis.
};

/// @brief One interaction rule plus its tuning values (only the fields its `TriggerType` reads are
///        meaningful).
struct FInputTriggerDesc
{
    EInputTriggerType TriggerType = EInputTriggerType::Down;

    float HoldTimeSeconds     = 0.5f; ///< `Hold`: continuous hold required before the fire.
    float TapMaxTimeSeconds   = 0.2f; ///< `Tap`: longest hold that still counts as a tap.
    float PulseIntervalSeconds = 0.1f; ///< `Pulse`: spacing between the repeated fires.
    float ActuationThreshold  = 0.5f; ///< Pressed axis threshold. Digital keys ignore it.
};

// Order is base scale, modifiers, value shape, then triggers.
// An empty trigger list is one implicit Down.
struct FInputKeyMappingDesc
{
    std::uint64_t ActionId = 0;
    std::int32_t  KeyCode  = 0; ///< Platform-neutral key identity supplied by `FRawKeySample`.

    FInputValue Scale{ 1.0f, 1.0f, 1.0f }; ///< Base multiplier applied BEFORE the modifier chain.

    std::vector<FInputModifierDesc> Modifiers;
    std::vector<FInputTriggerDesc>  Triggers;
};

/// @brief One mapping context: a named, prioritized bundle of mappings that is pushed and popped as a
///        unit (`"Gameplay"`, `"Vehicle"`, `"Menu"`).
struct FInputMappingContextDesc
{
    std::uint64_t ContextId = 0; ///< Stable caller-chosen key (`0` is rejected).
    std::string   Name;          ///< Diagnostic name only.

    /// @brief Higher runs first. Ties keep registration order, so the order is always total.
    std::int32_t Priority = 0;

    // Claim all mapped keys ahead of lower-ranked contexts, including
    // keys that are up or absent from this tick's samples.
    bool bConsumeInput = false;

    std::vector<FInputKeyMappingDesc> Mappings;
};

/// @brief One raw key sample for the frame: the platform side of the contract, produced by the host.
struct FRawKeySample
{
    std::int32_t KeyCode = 0;
    FInputValue  Value{};        ///< Raw axis value (a digital key normally reports `{1, 0, 0}`).
    bool         bDown   = false;
};

/// @brief The evaluated state of one action for the frame just ticked (a pure value; safe to copy).
struct FInputActionState
{
    std::uint64_t          ActionId       = 0;
    EInputValueType        ValueType      = EInputValueType::Digital;
    FInputValue            Value{};         ///< Clamped to the action's value type.
    EInputTriggerEventType EventType      = EInputTriggerEventType::None;
    float                  ElapsedSeconds = 0.0f; ///< Held time of the longest contributing interaction.
    bool                   bActive        = false; ///< True for `Started` / `Ongoing` / `Triggered`.
};

// Caller-driven action evaluation. No device, window or clock is needed.
// All operations, including queries and use of views, are serialized on
// one caller thread. Existing leases remain usable during module stop.
// Never retain a pointer or span past its lease or invalidation point.
// Descriptors are copied. Samples are borrowed for Tick only. Supply finite
// components and tuning values. Allocation exceptions from registration or
// Tick may propagate. On failure the previous configuration and frame survive.
class IInputService
{
protected:
    virtual ~IInputService() = default;

public:
    // Zero IDs fail. Replacement preserves registration order. Replacing
    // an action resets its published state. Replacing a context resets
    // its per-mapping trigger runtimes. Unknown IDs cannot be removed or retuned.
    [[nodiscard]] virtual bool RegisterAction(const FInputActionDesc& Desc) = 0;
    [[nodiscard]] virtual bool AddMappingContext(const FInputMappingContextDesc& Desc) = 0;
    [[nodiscard]] virtual bool RemoveMappingContext(std::uint64_t ContextId) noexcept = 0;
    [[nodiscard]] virtual bool SetContextPriority(std::uint64_t ContextId, std::int32_t Priority) noexcept = 0;

    // First sample per key wins. Missing or up keys provide zero. A down
    // key with negligible magnitude becomes {1,0,0}. Non-positive or
    // non-finite delta advances edges without advancing time.
    // Higher priorities run first. Ties use registration order. Consumed
    // mappings pause both edge detection and elapsed time. When visible
    // again, they resume against the current sample. Within a context,
    // mappings run in declaration order. Unknown actions have no state or output.
    // For each component, the largest absolute contribution wins, ties
    // favor the first. Event precedence is Triggered, Started, Ongoing,
    // Canceled, Completed, None. Elapsed time is the longest contribution.
    virtual void Tick(std::span<const FRawKeySample> Samples, float DeltaSeconds) = 0;

    // Null for unknown actions. Points to a state rewritten in place by
    // Tick. Valid until RegisterAction or Clear.
    [[nodiscard]] virtual const FInputActionState* GetActionState(std::uint64_t ActionId) const noexcept = 0;

    // Non-silent actions from the last tick in action registration order.
    // Valid until the next Tick or Clear.
    [[nodiscard]] virtual std::span<const FInputActionState> GetFrameEvents() const noexcept = 0;
    virtual void Clear() noexcept = 0;
};

[[nodiscard]] inline TServiceLease<IInputService> GetInputService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IInputService>();
}

static_assert(sizeof(FInputActionState) <= 48,
    "FInputActionState must stay a small flat value (it is copied into the frame-event list each tick)");
static_assert(std::is_trivially_copyable_v<FInputValue> && std::is_trivially_copyable_v<FInputActionState>
        && std::is_trivially_copyable_v<FRawKeySample> && std::is_trivially_copyable_v<FInputTriggerDesc>
        && std::is_trivially_copyable_v<FInputModifierDesc>,
    "Every input value that crosses the DLL boundary by span / by value must stay trivially copyable");
static_assert(std::is_enum_v<EInputValueType> && std::is_enum_v<EInputTriggerType>
        && std::is_enum_v<EInputTriggerEventType> && std::is_enum_v<EInputModifierType>,
    "The four input classifications must stay plain enums");

} // namespace Maho
