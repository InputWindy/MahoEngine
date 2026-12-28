// Copyright (c) 2026 Maho Engine contributors.
#include <AnimationFeature/AnimationFeature.h>
#include <Core/Diagnostics/Fatal.h>
#include <GameplayFramework/ComponentBindings.h>

#include <cmath>
#include <string>
#include <unordered_map>
#include <utility>

namespace Maho
{

struct FAnimationFeature::FState
{
    struct FBinding
    {
        FAnimInstanceHandle Instance{};
        FAssetGuid Clip{};
        double StartSeconds = 0;
        float Rate = 1;
        std::uint32_t Request = 0;
        bool bLoop = true;
        bool bPaused = false;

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
    std::unordered_map<FAssetGuid, FAnimClipHandle, FAssetGuidHasher> Clips;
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

    bool Apply(FEntity Entity, const FAnimationComponent& C, FBinding& B)
    {
        if (!std::isfinite(C.BlendSeconds) || C.BlendSeconds < 0) { return false; }
        if (!B.Instance.IsValid() || B.Clip != C.Clip || B.bLoop != C.bLoop || B.Request != C.Request)
        {
            const auto Clip = Clips.find(C.Clip);
            if (Clip == Clips.end()) { return false; }
            const FAnimPlayParams Params{C.StartSeconds, C.Rate, C.bLoop};
            if (!B.Instance.IsValid())
            {
                B.Instance = World->CreateInstance(Clip->second, Params);
                if (!B.Instance.IsValid()) { return false; }
            }
            else
            {
                const double Blend = B.Clip != C.Clip ? C.BlendSeconds : 0;
                if (!World->Play(B.Instance, Clip->second, Params, Blend)) { return false; }
            }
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
            && C->BlendAlpha == Playback.BlendAlpha && C->BoneCount == Playback.BoneCount) { return true; }
        auto* Out = Registry->GetComponent<FAnimationComponent>(Entity);
        if (!Out) { return false; }
        Out->TimeSeconds = Playback.TimeSeconds;
        Out->SpriteFrame = Playback.SpriteFrame;
        Out->bHasSprite = Playback.bHasSprite;
        Out->bFinished = Playback.bFinished;
        Out->BlendAlpha = Playback.BlendAlpha;
        Out->BoneCount = Playback.BoneCount;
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
    try
    {
        // Reserve the entry before the backend allocates anything.
        const auto [It, Added] = State->Clips.try_emplace(Id);
        if (!Added) { return false; }
        It->second = State->World->RegisterClip(Clip);
        if (It->second.IsValid()) { return true; }
        State->Clips.erase(It);
    }
    catch (...) { return false; }
    return false;
}

bool FAnimationFeature::UnregisterClip(FAssetGuid Id) noexcept
{
    if (!State) { return false; }
    const auto It = State->Clips.find(Id);
    if (It == State->Clips.end() || !State->World->UnregisterClip(It->second)) { return false; }
    State->Clips.erase(It);
    return true;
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
    if (!State || !State->Published) { return false; }
    const auto* B = State->Bindings.Find(Entity);
    if (!B) { return false; }
    const auto* C = State->Registry->GetComponentConst<FAnimationComponent>(Entity);
    return C && B->Matches(*C)
        && State->Registry->IsPartitionGroupActive(State->Registry->GetEntityPartitionGroup(Entity))
        && State->World->CopyPose(B->Instance, Local, Model);
}

} // namespace Maho
