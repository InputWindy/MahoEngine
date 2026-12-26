// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Animation/IAnimation.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

namespace Maho::AnimationDetail
{
inline FVec3 Vec(const float* V) noexcept { return {V[0], V[1], V[2]}; }
inline FQuat Quat(const float* V) noexcept { return {V[0], V[1], V[2], V[3]}; }
inline FVec3 Blend(const FVec3& A, const FVec3& B, float T) noexcept
{
    return {std::lerp(A.X, B.X, T), std::lerp(A.Y, B.Y, T), std::lerp(A.Z, B.Z, T)};
}
inline FQuat Blend(const FQuat& A, const FQuat& B, float T) noexcept
{
    return FQuat::Slerp(A, B, T);
}

template<class TKey>
bool ValidTimes(const std::vector<TKey>& Keys, float Duration) noexcept
{
    float Last = -1.0f;
    for (const auto& Key : Keys)
    {
        if (!(Key.Time >= 0 && Key.Time <= Duration && Key.Time > Last)) { return false; }
        Last = Key.Time;
    }
    return true;
}

template<class TKey>
auto UpperKey(const std::vector<TKey>& Keys, double Time) noexcept
{
#if defined(MAHO_ANIMATION_LINEAR_SEARCH)
    return std::find_if(Keys.begin(), Keys.end(), [Time](const TKey& K) { return K.Time > Time; });
#else
    return std::upper_bound(Keys.begin(), Keys.end(), Time,
        [](double T, const TKey& K) { return T < K.Time; });
#endif
}

template<class TKey, class TValue, class TRead>
TValue Sample(const std::vector<TKey>& Keys, double Time, TValue Rest, bool Step, TRead Read) noexcept
{
    if (Keys.empty()) { return Rest; }
    if (Time <= Keys.front().Time) { return Read(Keys.front().Value); }
    if (Time >= Keys.back().Time) { return Read(Keys.back().Value); }
    const auto Next = UpperKey(Keys, Time);
    const auto& Prev = *(Next - 1);
    if (Step) { return Read(Prev.Value); }
    const auto Alpha = static_cast<float>((Time - Prev.Time) / (Next->Time - Prev.Time));
    return Blend(Read(Prev.Value), Read(Next->Value), Alpha);
}

struct FBone
{
    std::string           Name;
    std::int32_t          Parent = -1;
    FAnimBonePose         Rest;
    FAnimationChannelData Track;

    FAnimBonePose SampleAt(double Time, bool Step) const noexcept
    {
        return {
            Sample(Track.PositionKeys, Time, Rest.Position, Step, Vec),
            Sample(Track.RotationKeys, Time, Rest.Rotation, Step,
                [](const float* Q) { return Quat(Q).Normalized(); }),
            Sample(Track.ScaleKeys, Time, Rest.Scale, Step, Vec)
        };
    }
};

// Clip data is copied and validated once, then shared read-only across instances.
struct FClip
{
    FAnimClipHandle             Handle;
    FAssetGuid                  SkeletonGuid;
    double                      Duration = 0;
    bool                        Step = false;
    std::vector<FBone>          Bones;
    std::vector<FAnimSpriteKey> Sprites;

    bool Init(const FAnimClipDesc& Desc, ESpaceDimType Dim)
    {
        if (!(Desc.DurationSeconds > 0) || !std::isfinite(Desc.DurationSeconds)
            || (Desc.Interpolation != EAnimInterpolation::Step && Desc.Interpolation != EAnimInterpolation::Linear)
            || (Desc.Skeleton.empty() && Desc.Sprites.empty())
            || Desc.Skeleton.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())
            || Desc.Channels.size() > Desc.Skeleton.size()) { return false; }
        Duration = Desc.DurationSeconds;
        Step = Desc.Interpolation == EAnimInterpolation::Step;
        SkeletonGuid = Desc.SkeletonGuid;
        Sprites.assign(Desc.Sprites.begin(), Desc.Sprites.end());
        if (!ValidTimes(Sprites, Desc.DurationSeconds)) { return false; }

        const auto ValidPosition = [Dim](FVec3 V)
        {
            return V.IsFinite() && (Dim != ESpaceDimType::Space2D || V.Z == 0);
        };
        const auto ValidScale = [Dim](FVec3 V)
        {
            return V.IsFinite() && (Dim != ESpaceDimType::Space2D || V.Z == 1);
        };
        const auto ValidRotation = [Dim](FQuat Q)
        {
            return std::isfinite(Q.LengthSq()) && Q.LengthSq() > KMathEpsilonSq
                && (Dim == ESpaceDimType::Space3D || (Q.X == 0 && Q.Y == 0));
        };

        std::unordered_map<std::string_view, std::size_t> ByName;
        Bones.reserve(Desc.Skeleton.size());
        for (const auto& Source : Desc.Skeleton)
        {
            const auto P = Vec(Source.LocalRestPos);
            const auto R = Quat(Source.LocalRestRot);
            const auto S = Vec(Source.LocalRestScale);
            if (Source.ParentIndex < -1 || Source.ParentIndex >= static_cast<std::int32_t>(Bones.size())
                || !ValidPosition(P) || !ValidScale(S) || !ValidRotation(R)
                || (!Source.Name.empty() && !ByName.emplace(Source.Name, Bones.size()).second))
            {
                return false;
            }
            Bones.push_back({Source.Name, Source.ParentIndex, {P, R.Normalized(), S}, {}});
        }

        std::vector<bool> Bound(Bones.size());
        for (const auto& Track : Desc.Channels)
        {
            std::size_t Index = static_cast<std::size_t>(Track.BoneIndex);
            if (Track.BoneIndex == -1)
            {
                const auto It = ByName.find(Track.BoneName);
                if (It == ByName.end()) { return false; }
                Index = It->second;
            }
            if (Index >= Bones.size() || Bound[Index]
                || (!Track.BoneName.empty() && Track.BoneName != Bones[Index].Name)
                || !ValidTimes(Track.PositionKeys, Desc.DurationSeconds)
                || !ValidTimes(Track.RotationKeys, Desc.DurationSeconds)
                || !ValidTimes(Track.ScaleKeys, Desc.DurationSeconds)) { return false; }
            for (const auto& Key : Track.PositionKeys) { if (!ValidPosition(Vec(Key.Value))) { return false; } }
            for (const auto& Key : Track.RotationKeys) { if (!ValidRotation(Quat(Key.Value))) { return false; } }
            for (const auto& Key : Track.ScaleKeys) { if (!ValidScale(Vec(Key.Value))) { return false; } }
            Bones[Index].Track = Track;
            Bound[Index] = true;
        }
        return true;
    }

    bool Compatible(const FClip& Other) const noexcept
    {
        if (Bones.size() != Other.Bones.size() || Sprites.empty() != Other.Sprites.empty()
            || SkeletonGuid != Other.SkeletonGuid) { return false; }
        for (std::size_t I = 0; I < Bones.size(); ++I)
        {
            if (Bones[I].Parent != Other.Bones[I].Parent || Bones[I].Name != Other.Bones[I].Name)
            {
                return false;
            }
        }
        return true;
    }

    std::uint32_t SpriteAt(double Time) const noexcept
    {
        if (Sprites.empty()) { return 0; }
        const auto Next = UpperKey(Sprites, Time);
        return (Next == Sprites.begin() ? *Next : *(Next - 1)).Frame;
    }
};
} // namespace Maho::AnimationDetail
