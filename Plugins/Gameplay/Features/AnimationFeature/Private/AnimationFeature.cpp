// Copyright (c) 2026 Maho Engine contributors.
#include <AnimationFeature/AnimationFeature.h>
#include <Core/Diagnostics/Fatal.h>
#include <GameplayFramework/ComponentBindings.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Maho
{

struct FAnimationFeature::FState
{
    // One inverse bind table per named skeleton. The backend owns the sampled
    // locals. A second clip cannot silently change the mesh's joint ordering.
    struct FRig
    {
        struct FJoint { std::string Name; std::int32_t Parent; };
        std::vector<FJoint> Joints;
        std::vector<FMat4> InverseBind;
        std::size_t Users = 0;

        bool Init(std::span<const FSkeletonBoneDesc> Bones)
        {
            Joints.reserve(Bones.size());
            InverseBind.reserve(Bones.size());
            for (const auto& Bone : Bones)
            {
                auto& Matrix = InverseBind.emplace_back();
                std::ranges::copy(Bone.InverseBindMat, Matrix.M);
                if (!FAnimSkinSample::IsValidMatrix(Matrix)) { return false; }
                Joints.push_back({Bone.Name, Bone.ParentIndex});
            }
            return true;
        }

        bool Matches(std::span<const FSkeletonBoneDesc> Bones) const noexcept
        {
            if (Bones.size() != Joints.size()) { return false; }
            for (std::size_t I = 0; I < Bones.size(); ++I)
            {
                if (Bones[I].Name != Joints[I].Name || Bones[I].ParentIndex != Joints[I].Parent
                    || !std::ranges::equal(Bones[I].InverseBindMat, InverseBind[I].M)) { return false; }
            }
            return true;
        }
    };

    struct FClip
    {
        FAnimClipHandle Handle{};
        FAssetGuid Skeleton{};
    };

    struct FBinding
    {
        FAnimInstanceHandle Instance{};
        FAssetGuid Clip{};
        double StartSeconds = 0;
        float Rate = 1;
        std::uint32_t Request = 0;
        bool bLoop = true;
        bool bPaused = false;

        bool NeedsPlay(const FAnimationComponent& C) const noexcept
        {
            return !Instance.IsValid() || Clip != C.Clip || bLoop != C.bLoop || Request != C.Request;
        }

        bool Matches(const FAnimationComponent& C) const noexcept
        {
            // BlendSeconds is consulted only on a clip transition. Editing the
            // next fade duration alone does not invalidate the sampled pose.
            return C.Clip == Clip && C.Request == Request && C.bLoop == bLoop
                && C.StartSeconds == StartSeconds && C.Rate == Rate && C.bPaused == bPaused;
        }
    };

    TServiceLease<IAnimationService> Service;
    IAnimationWorld* World = nullptr;
    IECSRegistry* Registry = nullptr;
    std::unordered_map<FAssetGuid, FClip, FAssetGuidHasher> Clips;
    std::unordered_map<FAssetGuid, FRig, FAssetGuidHasher> Rigs;
    TComponentBindings<FAnimationComponent, FBinding> Bindings;
    TBindingOutputs<FAnimInstanceHandle> Outputs;
    FComponentSyncStats Stats{};
    bool Published = false;

    explicit FState(IECSRegistry& InRegistry) : Registry(&InRegistry), Bindings(InRegistry) {}

    ~FState()
    {
        // The service owns the world and every registration in it. Release the lease last.
        if (World && !Service->DestroyWorld(World)) { ReportError("Animation feature world destruction failed"); }
    }

    bool Register(FClip& Entry, const FAnimClipDesc& Desc)
    {
        if (Desc.SkeletonGuid.IsValid() && !Desc.Skeleton.empty())
        {
            auto It = Rigs.find(Desc.SkeletonGuid);
            if (It == Rigs.end())
            {
                FRig Rig;
                if (!Rig.Init(Desc.Skeleton)) { return false; }
                It = Rigs.emplace(Desc.SkeletonGuid, std::move(Rig)).first;
            }
            else if (!It->second.Matches(Desc.Skeleton)) { return false; }
            ++It->second.Users;
            Entry.Skeleton = Desc.SkeletonGuid;
        }
        Entry.Handle = World->RegisterClip(Desc);
        if (Entry.Handle.IsValid()) { return true; }
        ReleaseRig(Entry);
        return false;
    }

    void ReleaseRig(const FClip& Entry) noexcept
    {
        if (!Entry.Skeleton.IsValid()) { return; }
        const auto It = Rigs.find(Entry.Skeleton);
        if (!--It->second.Users) { Rigs.erase(It); }
    }

    const FBinding* SampledBinding(FEntity Entity) const noexcept
    {
        if (!Published) { return nullptr; }
        const auto* B = Bindings.Find(Entity);
        if (!B) { return nullptr; }
        const auto* C = Registry->GetComponentConst<FAnimationComponent>(Entity);
        return C && B->Matches(*C) && Registry->IsPartitionGroupActive(Registry->GetEntityPartitionGroup(Entity))
            ? B : nullptr;
    }

    struct FPlay
    {
        FAnimClipHandle Clip;
        FAnimPlayParams Params;
        double Blend;
    };

    FPlay Resolve(const FBinding& B, const FAnimationComponent& C) const noexcept
    {
        const auto Clip = Clips.find(C.Clip);
        if (Clip == Clips.end()) { return {}; }
        return {Clip->second.Handle, {C.StartSeconds, C.Rate, C.bLoop}, B.Clip != C.Clip ? C.BlendSeconds : 0};
    }

    bool Apply(FEntity Entity, const FAnimationComponent& C, FBinding& B)
    {
        if (!std::isfinite(C.BlendSeconds) || C.BlendSeconds < 0) { return false; }
        if (B.NeedsPlay(C))
        {
            const auto Next = Resolve(B, C);
            if (!Next.Clip.IsValid()) { return false; }
            if (!B.Instance.IsValid())
            {
                B.Instance = World->CreateInstance(Next.Clip, Next.Params);
                if (!B.Instance.IsValid()) { return false; }
            }
            else if (!World->Play(B.Instance, Next.Clip, Next.Params, Next.Blend)) { return false; }
            B.bPaused = false; // Play resumes the instance.
        }
        else
        {
            if (B.StartSeconds != C.StartSeconds && !World->Seek(B.Instance, C.StartSeconds)) { return false; }
            if (B.Rate != C.Rate && !World->SetPlayRate(B.Instance, C.Rate)) { return false; }
        }
        if (B.bPaused != C.bPaused && !World->SetPaused(B.Instance, C.bPaused)) { return false; }
        B.Clip = C.Clip;
        B.StartSeconds = C.StartSeconds;
        B.Rate = C.Rate;
        B.Request = C.Request;
        B.bLoop = C.bLoop;
        B.bPaused = C.bPaused;
        return Outputs.Include(Entity, B.Instance);
    }

    bool Publish(FEntity Entity, FAnimInstanceHandle Instance)
    {
        ++Stats.Readbacks;
        const auto* C = Registry->GetComponentConst<FAnimationComponent>(Entity);
        FAnimPlaybackState Playback;
        if (!C || !World->GetPlayback(Instance, Playback)) { return false; }
        if (C->TimeSeconds == Playback.TimeSeconds && C->SpriteFrame == Playback.SpriteFrame
            && C->bHasSprite == Playback.bHasSprite && C->bFinished == Playback.bFinished
            && C->BlendAlpha == Playback.BlendAlpha && C->BoneCount == Playback.BoneCount
            && C->PoseRevision == Playback.PoseRevision) { return true; }
        auto* Out = Registry->GetComponent<FAnimationComponent>(Entity);
        if (!Out) { return false; }
        Out->TimeSeconds = Playback.TimeSeconds;
        Out->SpriteFrame = Playback.SpriteFrame;
        Out->bHasSprite = Playback.bHasSprite;
        Out->bFinished = Playback.bFinished;
        Out->BlendAlpha = Playback.BlendAlpha;
        Out->BoneCount = Playback.BoneCount;
        Out->PoseRevision = Playback.PoseRevision;
        ++Stats.WrittenRows;
        return true;
    }

    bool Tick(const FSimulationClock& Clock)
    {
        bool Changed = false;
        if (!Bindings.Synchronize(Changed,
            [this](const FBinding& B) { return Outputs.Retire(B.Instance) && World->DestroyInstance(B.Instance); },
            [this](FEntity E, const FAnimationComponent& C, FBinding& B) { return Apply(E, C, B); },
            &Stats)) { return false; }
        // Advance the complete world, including direct instances created through GetWorld().
        const auto Advanced = World->Evaluate(Clock);
        Stats.Evaluated = Advanced.size();
        if (!Outputs.Publish(Advanced, [this](FEntity E, FAnimInstanceHandle H) { return Publish(E, H); })) { return false; }
        Bindings.Commit();
        return true;
    }
};

FAnimationFeature::FAnimationFeature(const FAnimWorldDesc& Limits) : Settings(Limits)
{
    Settings.Name = {};
}
FAnimationFeature::~FAnimationFeature() = default;

bool FAnimationFeature::OnAttach(const FGameplayContext& Context)
{
    if (State || !Context.Services || !Context.Registry) { return false; }
    try
    {
        auto New = std::make_unique<FState>(*Context.Registry);
        New->Service = Context.Services->Acquire<IAnimationService>();
        if (!New->Service || !Context.Registry->RegisterComponent<FAnimationComponent>()) { return false; }
        const std::string Name = std::string(Context.WorldName) + ".Animation";
        auto Desc = Settings;
        Desc.Name = Name;
        Desc.Dimension = Context.Dimension;
        New->World = New->Service->CreateWorld(Desc);
        if (!New->World) { return false; }
        State = std::move(New);
        return true;
    }
    catch (...) { return false; }
}

void FAnimationFeature::OnDetach(const FGameplayContext& Context) noexcept
{
    if (State && Context.Registry == State->Registry) { State.reset(); }
}

IAnimationWorld* FAnimationFeature::GetWorld() const noexcept
{
    return State ? State->World : nullptr;
}

FComponentSyncStats FAnimationFeature::GetLastSyncStats() const noexcept
{
    return State && State->Published ? State->Stats : FComponentSyncStats{};
}

bool FAnimationFeature::RegisterClip(FAssetGuid Id, const FAnimClipDesc& Clip) noexcept
{
    if (!State || !Id.IsValid()) { return false; }
    bool Inserted = false;
    try
    {
        // Reserve the entry before the backend allocates anything.
        const auto [It, Added] = State->Clips.try_emplace(Id);
        if (!Added) { return false; }
        Inserted = true;
        if (State->Register(It->second, Clip)) { return true; }
        State->Clips.erase(It);
    }
    catch (...) { if (Inserted) { State->Clips.erase(Id); } }
    return false;
}

bool FAnimationFeature::UnregisterClip(FAssetGuid Id) noexcept
{
    if (!State) { return false; }
    const auto It = State->Clips.find(Id);
    if (It == State->Clips.end() || !State->World->UnregisterClip(It->second.Handle)) { return false; }
    State->ReleaseRig(It->second);
    State->Clips.erase(It);
    return true;
}

bool FAnimationFeature::CanSwitchClip(FEntity Entity, const FAnimationComponent& Next) const noexcept
{
    const auto* B = State ? State->SampledBinding(Entity) : nullptr;
    if (!B || !B->NeedsPlay(Next) || !std::isfinite(Next.BlendSeconds) || Next.BlendSeconds < 0) { return false; }
    const auto Play = State->Resolve(*B, Next);
    return Play.Clip.IsValid() && State->World->CanPlay(B->Instance, Play.Clip, Play.Params, Play.Blend);
}

void FAnimationFeature::OnTick(const FGameplayTickContext& Context)
{
    if (State) { State->Published = false; }
    try
    {
        if (!State || !Context.Clock || Context.Registry != State->Registry
            || !Context.Synchronize<FAnimationComponent>() || !State->Tick(*Context.Clock))
        {
            Context.Fail();
            return;
        }
        State->Published = true;
    }
    catch (...) { Context.Fail(); }
}

bool FAnimationFeature::CopyPose(FEntity Entity, std::span<FAnimBonePose> Local,
    std::span<FMat4> Model) const noexcept
{
    const auto* B = State ? State->SampledBinding(Entity) : nullptr;
    return B && State->World->CopyPose(B->Instance, Local, Model);
}

FAnimSkinSample FAnimationFeature::GetSkinSample(const IECSRegistry& Registry, FEntity Entity,
    FAssetGuid Skeleton) const noexcept
{
    if (!State || &Registry != State->Registry || !Skeleton.IsValid()) { return {}; }
    const auto* B = State->SampledBinding(Entity);
    if (!B) { return {}; }
    const auto Clip = State->Clips.find(B->Clip);
    if (Clip == State->Clips.end() || Clip->second.Skeleton != Skeleton) { return {}; }
    const auto Rig = State->Rigs.find(Skeleton);
    FAnimPlaybackState Current;
    if (Rig == State->Rigs.end() || !State->World->GetPlayback(B->Instance, Current)
        || Current.Clip != Clip->second.Handle || !Current.PoseRevision
        || Current.BoneCount != Rig->second.InverseBind.size()) { return {}; }
    return {B->Instance, Current.PoseRevision, Rig->second.InverseBind};
}

} // namespace Maho
