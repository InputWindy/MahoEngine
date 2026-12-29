// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Animation/IAnimation.h>

#include <memory>
#include <span>

namespace Maho
{
/// Authored skeleton with a single root at index zero. All clips in a database
/// use the same rig and the same sprite-track presence, as required by Play.
struct FMotionClip
{
    FAssetGuid Id{};
    FAnimClipDesc Animation{};
    std::uint64_t Tags = 0;
    bool bLoop = true;
};

struct FMotionBone
{
    std::uint32_t Index = 0;
    float Weight = 1;
};

struct FMotionBuildDesc
{
    std::span<const FMotionClip> Clips;
    std::span<const FMotionBone> Bones;
    std::span<const float> Horizons; // Strictly increasing future times in clip seconds.
    double SampleInterval = 1.0 / 30.0; // Maximum spacing. Each clip is divided evenly.
    ESpaceDimType Dimension = ESpaceDimType::Space3D;
};

/// Model-space point relative to the current root, and model-space velocity
/// including root motion. Both vectors use the current root's axes. Rotation
/// is the local bone rotation, with either sign of the unit quaternion accepted.
struct FMotionJoint
{
    FVec3 Position{};
    FVec3 Velocity{};
    FQuat Rotation{};
};

struct FMotionTrajectoryPoint
{
    FVec3 Position{}; // Future displacement in current root axes.
    FVec3 Facing{1, 0, 0}; // Unit forward, +X in the root frame.
};

struct FMotionWeights
{
    float Position = 1;
    float Velocity = 1;
    float Rotation = 1;
    float Trajectory = 1;
    float Facing = 1;
};

struct FMotionIntent
{
    std::span<const FMotionTrajectoryPoint> Trajectory;
    FMotionWeights Weights{};
    std::uint64_t RequiredTags = 0;
    std::uint64_t ForbiddenTags = 0;
    float SwitchCost = 0; // Changing clips.
    float JumpCost = 0; // Restarting the same clip at another time.
    float MinimumGain = 0; // Keep natural playback unless the improvement exceeds this margin.
};

struct FMotionQuery
{
    std::span<const FMotionJoint> Pose;
    FMotionIntent Intent{};
    FAssetGuid CurrentClip{}; // Empty for a fresh selection.
    double CurrentSeconds = 0;
    bool bFinished = false;
};

struct FMotionSample
{
    FAssetGuid Clip{};
    double Seconds = 0;
    std::uint64_t Tags = 0;
    bool bLoop = false;
    std::span<const FMotionJoint> Pose;
    std::span<const FMotionTrajectoryPoint> Trajectory;
};

struct FMotionMatch
{
    FAssetGuid Clip{};
    double Seconds = 0; // Sample time. Continuing playback never seeks to this time.
    double Cost = 0; // Includes the switch or jump cost, excludes MinimumGain.
    bool bLoop = false;
};

enum class EMotionResult { Selected, Continue, NoMatch, Invalid, Held };

/// Immutable. Query concurrently with independent outputs. Sample spans are borrowed
/// until destruction. Find writes Out only for Selected and Continue. Tie order is
/// natural continuation first, then clip GUID, then increasing sample time.
class IMotionDatabase
{
public:
    virtual ~IMotionDatabase() = default;
    [[nodiscard]] virtual ESpaceDimType GetDimension() const noexcept = 0;
    [[nodiscard]] virtual FAssetGuid GetSkeletonGuid() const noexcept = 0;
    [[nodiscard]] virtual std::size_t GetBoneCount() const noexcept = 0;
    [[nodiscard]] virtual std::span<const FMotionBone> GetBones() const noexcept = 0;
    [[nodiscard]] virtual std::span<const float> GetHorizons() const noexcept = 0;
    [[nodiscard]] virtual std::size_t GetSampleCount() const noexcept = 0;
    /// Returns an empty view if Index is out of range.
    [[nodiscard]] virtual FMotionSample GetSample(std::size_t Index) const noexcept = 0;
    [[nodiscard]] virtual EMotionResult Find(const FMotionQuery& Query, FMotionMatch& Out) const noexcept = 0;
};

/// The caller holds the service lease throughout this call. All clip spans are borrowed
/// for construction only. Neither the service nor a world is retained. Null on failure.
[[nodiscard]] std::unique_ptr<IMotionDatabase> BuildMotionDatabase(
    IAnimationService& Service, const FMotionBuildDesc& Desc) noexcept;

} // namespace Maho
