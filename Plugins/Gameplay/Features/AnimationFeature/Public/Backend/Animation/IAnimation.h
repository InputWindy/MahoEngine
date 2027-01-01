// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief World-owned, synchronous sprite and skeletal animation. AssetFormat supplies
///        value types only. Neither Asset nor an ECS or graphics backend is required.
#pragma once

#include <Asset/AssetFormat.h>
#include <Core/Module/ServiceRegistry.h>
#include <GameplayFramework/SimulationClock.h>
#include <Math/SpaceTraits.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace Maho
{

/// Index is unique among all live instances of one world, including direct users.
/// Slot reuse must change Generation. Handles from other worlds and all retired
/// handles are rejected for the lifetime of this loaded provider, even on exhaustion.
struct FAnimInstanceHandle
{
    std::uint32_t Index      = 0;
    std::uint64_t Generation = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
    [[nodiscard]] constexpr bool operator==(const FAnimInstanceHandle&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FAnimInstanceHandle&) const noexcept = default;
};

inline constexpr FAnimInstanceHandle KInvalidAnimInstance{};

struct FAnimWorldDesc
{
    ESpaceDimType    Dimension    = ESpaceDimType::Space3D;
    std::uint32_t    MaxInstances = 1024;
    std::string_view Name;
};

/// Runtime handles belong to one world and are not persistent IDs. A loaded provider
/// may refuse creation on ID exhaustion but must never reuse a retired clip ID.
struct FAnimClipHandle
{
    std::uint64_t Value = 0;
    [[nodiscard]] constexpr bool IsValid() const noexcept { return Value != 0; }
    [[nodiscard]] constexpr bool operator==(const FAnimClipHandle&) const noexcept = default;
};

enum class EAnimInterpolation : std::uint8_t { Step, Linear };

struct FAnimSpriteKey
{
    float         Time  = 0.0f;
    std::uint32_t Frame = 0;
};

/// All time values are seconds. Input spans and nested tracks are copied at registration.
/// Parents precede children. Keys are strictly increasing, within [0, DurationSeconds].
/// Nonempty bone names must be unique. A track supplies either a valid bone index
/// or -1 and a matching name. No bone may be targeted twice.
/// Missing channels use local rest TRS. Sprite frames are always discrete. Empty
/// Skeleton is allowed for sprite-only clips. 2D uses XY and Z rotation. 2.5D adds Z.
struct FAnimClipDesc
{
    float                                  DurationSeconds = 0.0f;
    std::span<const FSkeletonBoneDesc>      Skeleton;
    std::span<const FAnimationChannelData>  Channels;
    std::span<const FAnimSpriteKey>         Sprites;
    EAnimInterpolation                     Interpolation = EAnimInterpolation::Linear;
    FAssetGuid                             SkeletonGuid{};
};

struct FAnimPlayParams
{
    double StartSeconds = 0.0;
    float  Rate         = 1.0f; // Negative reverses playback. Zero holds the clip clock.
    bool   bLoop        = true;
};

struct FAnimBonePose
{
    FVec3 Position{};
    FQuat Rotation{};
    FVec3 Scale{1, 1, 1};
    bool operator==(const FAnimBonePose&) const noexcept = default;
};

struct FAnimPlaybackState
{
    FAnimClipHandle Clip{};
    double          TimeSeconds = 0.0;
    float           Rate = 1.0f;
    float           BlendAlpha = 1.0f; // Weight of Clip. One when no transition is active.
    std::size_t     BoneCount = 0;
    std::uint32_t   SpriteFrame = 0;
    bool            bHasSprite = false;
    bool            bLoop = false;
    bool            bPaused = false;
    bool            bFinished = false; // A non-looping target reached its playback endpoint.
    // Instance-local. Changes when the sampled skeleton changes or another clip
    // takes over. Zero for sprite-only clips and after revision exhaustion.
    std::uint64_t   PoseRevision = 0;
};

/// Serialize access to each world, including destruction. Separate worlds may be driven
/// concurrently. No caller data or callbacks are retained. Allocation/validation failure
/// returns null, an invalid handle or false. Readback copies values and never lends storage.
/// After stop begins, existing leases may read or destroy. No new work is accepted.
class IAnimationWorld
{
public:
    virtual ~IAnimationWorld() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;
    [[nodiscard]] virtual ESpaceDimType    GetDimension() const noexcept = 0;

    [[nodiscard]] virtual FAnimClipHandle RegisterClip(const FAnimClipDesc& Desc) noexcept = 0;
    /// A clip in use by an instance or either side of a fade cannot be removed.
    virtual bool UnregisterClip(FAnimClipHandle Clip) noexcept = 0;

    [[nodiscard]] virtual FAnimInstanceHandle CreateInstance(FAnimClipHandle Clip,
        const FAnimPlayParams& Params = {}) noexcept = 0;
    virtual bool DestroyInstance(FAnimInstanceHandle Instance) noexcept = 0;
    /// Both clips require matching skeleton GUIDs, bone names, parent hierarchy and
    /// sprite-track presence. Play resumes the instance. Zero blend cuts immediately.
    /// A positive blend advances both clips using their own rates.
    /// Finish a running fade or cut before starting another. Sprite switches at half weight.
    virtual bool Play(FAnimInstanceHandle Instance, FAnimClipHandle Clip,
        const FAnimPlayParams& Params = {}, double BlendSeconds = 0.0) noexcept = 0;
    /// Seek resamples immediately, ending any fade. Looping time wraps and one-shots clamp.
    virtual bool Seek(FAnimInstanceHandle Instance, double Seconds) noexcept = 0;
    virtual bool SetPaused(FAnimInstanceHandle Instance, bool Paused) noexcept = 0;
    virtual bool SetPlayRate(FAnimInstanceHandle Instance, float Rate) noexcept = 0;

    /// Synchronous. Advances by a positive, finite DeltaTime. Pausing freezes the fade too.
    /// Each advanced instance appears once, including the last step of a fade or one-shot.
    /// The span has no ordering guarantee. Borrow until the next world mutation or destruction.
    virtual std::span<const FAnimInstanceHandle> Evaluate(const FSimulationClock& Clock) noexcept = 0;
    [[nodiscard]] virtual bool GetPlayback(FAnimInstanceHandle Instance,
        FAnimPlaybackState& Out) const noexcept = 0;
    /// Both outputs use skeleton order. Each nonempty span must fit every bone.
    /// Model matrices are parent * local, before inverse bind or entity transforms.
    [[nodiscard]] virtual bool CopyPose(FAnimInstanceHandle Instance,
        std::span<FAnimBonePose> Local, std::span<FMat4> Model = {}) const noexcept = 0;
    [[nodiscard]] virtual std::size_t GetInstanceCount() const noexcept = 0;

    /// Test the same inputs as Play without advancing, changing the pose or
    /// retaining a clip. The answer is valid only for the current world state.
    [[nodiscard]] virtual bool CanPlay(FAnimInstanceHandle Instance, FAnimClipHandle Clip,
        const FAnimPlayParams& Params = {}, double BlendSeconds = 0.0) const noexcept = 0;
};

/// Service calls are thread-safe. The creator must hold the service lease through its
/// final world access, stop concurrent users and destroy the world once. A failed
/// Startup publishes nothing. Outstanding worlds are reclaimed after all leases return.
class IAnimationService
{
public:
    virtual ~IAnimationService() = default;

    [[nodiscard]] virtual IAnimationWorld* CreateWorld(const FAnimWorldDesc& Desc) noexcept = 0;
    virtual bool DestroyWorld(IAnimationWorld* World) noexcept = 0;
    [[nodiscard]] virtual std::size_t GetWorldCount() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<IAnimationService> GetAnimationService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IAnimationService>();
}

} // namespace Maho
