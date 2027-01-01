// Copyright (c) 2026 Maho Engine contributors.
#include "AnimationClip.h"

#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>

#include <atomic>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <utility>

namespace
{
using namespace Maho;
using namespace Maho::AnimationDetail;

constexpr std::uint64_t NextValue(std::uint64_t Previous) noexcept
{
    return Previous == std::numeric_limits<std::uint64_t>::max() ? 0 : Previous + 1;
}

static_assert(NextValue(UINT32_MAX) == (UINT64_C(1) << 32));
static_assert(NextValue(UINT64_MAX - 1) == UINT64_MAX && NextValue(UINT64_MAX) == 0);

template<class THandle>
std::uint64_t NextId() noexcept
{
    // Worlds allocate concurrently. Never publish a wrapped counter, even transiently.
    static std::atomic<std::uint64_t> Last{0};
    auto Previous = Last.load(std::memory_order_relaxed);
    while (const auto Next = NextValue(Previous))
    {
        if (Last.compare_exchange_weak(Previous, Next, std::memory_order_relaxed)) { return Next; }
    }
    return 0;
}

struct FPlayhead
{
    std::shared_ptr<const FClip> Clip;
    double Time = 0.0;
    float  Rate = 1.0f;
    bool   Loop = false;

    void Seek(double Seconds) noexcept
    {
        if (!Loop)
        {
            Time = std::clamp(Seconds, 0.0, Clip->Duration);
            return;
        }
        Time = std::fmod(Seconds, Clip->Duration);
        if (Time < 0) { Time += Clip->Duration; }
        if (Time >= Clip->Duration) { Time = 0; }
    }

    void Advance(double Delta) noexcept
    {
        double Step = Delta * Rate;
        if (Loop && !std::isfinite(Step))
        {
            Step = std::fmod(Delta, Clip->Duration / std::abs(Rate)) * Rate;
        }
        Seek(Time + Step);
    }

    bool Finished() const noexcept
    {
        return !Loop && ((Rate > 0 && Time >= Clip->Duration) || (Rate < 0 && Time <= 0));
    }
};

struct FPlayer
{
    FPlayhead Target;
    FPlayhead Source;
    double FadeDuration = 0;
    double FadeElapsed = 0;
    bool Paused = false;
    std::vector<FAnimBonePose> Pose;
    std::uint64_t PoseRevision = 0;

    float Weight() const noexcept
    {
        if (!Source.Clip) { return 1.0f; }
        const double Alpha = FadeElapsed / FadeDuration;
        const auto Rounded = static_cast<float>(Alpha);
        // Rounding must not switch the sprite before half time or advertise
        // completion while Play still rejects another positive fade.
        if (Rounded == 0.5f && Alpha < 0.5) { return std::nextafter(0.5f, 0.0f); }
        return Rounded == 1.0f ? std::nextafter(1.0f, 0.0f) : Rounded;
    }

    void Sample(bool ClipChanged = false) noexcept
    {
        const auto& To = *Target.Clip;
        const float T = Weight();
        bool Changed = ClipChanged;
        for (std::size_t I = 0; I < Pose.size(); ++I)
        {
            auto B = To.Bones[I].SampleAt(Target.Time, To.Step);
            if (Source.Clip)
            {
                const auto A = Source.Clip->Bones[I].SampleAt(Source.Time, Source.Clip->Step);
                B = {Blend(A.Position, B.Position, T), Blend(A.Rotation, B.Rotation, T),
                     Blend(A.Scale, B.Scale, T)};
            }
            Changed = Changed || Pose[I] != B;
            Pose[I] = B;
        }
        if (Changed && PoseRevision) { PoseRevision = NextValue(PoseRevision); }
    }

    void Play(const std::shared_ptr<const FClip>& Clip, const FAnimPlayParams& Params,
              double BlendSeconds) noexcept
    {
        const bool First = !Target.Clip;
        const bool Changed = Target.Clip != Clip;
        Source = BlendSeconds > 0 ? std::move(Target) : FPlayhead{};
        Target = {Clip, 0.0, Params.Rate, Params.bLoop};
        Target.Seek(Params.StartSeconds);
        FadeDuration = BlendSeconds;
        FadeElapsed = 0;
        Paused = false;
        Sample(Changed);
        if (First && !Pose.empty()) { PoseRevision = 1; }
    }

    bool CanAdvance() const noexcept
    {
        // A fade has its own clock even if the target playhead is stationary.
        return !Paused && (Source.Clip || (Target.Rate != 0 && !Target.Finished()));
    }

    void Advance(double Delta) noexcept
    {
        Target.Advance(Delta);
        if (Source.Clip)
        {
            FadeElapsed += Delta;
            if (FadeElapsed >= FadeDuration) { Source = {}; }
            else { Source.Advance(Delta); }
        }
        Sample();
    }
};

constexpr auto NoSlot = std::numeric_limits<std::uint32_t>::max();
struct FSlot
{
    std::uint64_t Generation = 0;
    std::uint32_t ActiveIndex = 0;
    std::uint32_t NextFree = NoSlot;
    FPlayer Player;
};

class FAnimationWorld final : public IAnimationWorld
{
public:
    FAnimationWorld(const FAnimWorldDesc& Desc, const std::atomic<bool>& Gate)
        : Name(Desc.Name), Dimension(Desc.Dimension), MaxInstances(Desc.MaxInstances), Accepting(Gate)
    {
    }

    std::string_view GetName() const noexcept override { return Name; }
    ESpaceDimType GetDimension() const noexcept override { return Dimension; }
    std::size_t GetInstanceCount() const noexcept override { return Active.size(); }

    FAnimClipHandle RegisterClip(const FAnimClipDesc& Desc) noexcept override
    {
        if (!Accepting.load()) { return {}; }
        try
        {
            auto Clip = std::make_shared<FClip>();
            if (!Clip->Init(Desc, Dimension)) { return {}; }
            const FAnimClipHandle Handle{NextId<FAnimClipHandle>()};
            if (!Handle.IsValid()) { return {}; }
            Clip->Handle = Handle;
            if (!Clips.try_emplace(Handle.Value, std::move(Clip)).second) { return {}; }
            return Handle;
        }
        catch (...) { return {}; }
    }

    bool UnregisterClip(FAnimClipHandle Handle) noexcept override
    {
        const auto It = Clips.find(Handle.Value);
        if (It == Clips.end() || It->second.use_count() != 1) { return false; }
        Clips.erase(It);
        return true;
    }

    FAnimInstanceHandle CreateInstance(FAnimClipHandle Handle, const FAnimPlayParams& Params) noexcept override
    {
        const auto It = Clips.find(Handle.Value);
        if (!Accepting.load() || It == Clips.end() || Active.size() >= MaxInstances
            || !Valid(Params)) { return {}; }

        try
        {
            FPlayer New;
            New.Pose.resize(It->second->Bones.size());
            New.Play(It->second, Params, 0);
            if (FirstFree == NoSlot)
            {
                Slots.emplace_back();
                FirstFree = static_cast<std::uint32_t>(Slots.size() - 1);
            }
            const auto Index = FirstFree;
            auto& Slot = Slots[Index];
            const FAnimInstanceHandle Instance{Index, NextId<FAnimInstanceHandle>()};
            if (!Instance.IsValid()) { return {}; }
            Active.push_back(Instance); // Last throwing operation. A free slot stays reusable on failure.
            FirstFree = Slot.NextFree;
            Slot.ActiveIndex = static_cast<std::uint32_t>(Active.size() - 1);
            Slot.Generation = Instance.Generation;
            Slot.Player = std::move(New);
            UpdateMembership(Slot);
            return Instance;
        }
        catch (...) { return {}; }
    }

    bool DestroyInstance(FAnimInstanceHandle Handle) noexcept override
    {
        if (!Find(Handle)) { return false; }
        auto& Slot = Slots[Handle.Index];
        if (Slot.ActiveIndex < Moving) { SwapRows(Slot.ActiveIndex, --Moving); }
        SwapRows(Slot.ActiveIndex, static_cast<std::uint32_t>(Active.size() - 1));
        Active.pop_back();
        Slot.Player = {};
        Slot.Generation = 0;
        Slot.NextFree = FirstFree;
        FirstFree = Handle.Index;
        return true;
    }

    bool CanPlay(FAnimInstanceHandle Handle, FAnimClipHandle Clip, const FAnimPlayParams& Params,
                 double BlendSeconds) const noexcept override
    {
        return PlayTarget(Find(Handle), Clip, Params, BlendSeconds) != nullptr;
    }

    bool Play(FAnimInstanceHandle Handle, FAnimClipHandle Clip, const FAnimPlayParams& Params,
              double BlendSeconds) noexcept override
    {
        auto* Player = Find(Handle);
        const auto* Target = PlayTarget(Player, Clip, Params, BlendSeconds);
        if (!Target) { return false; }
        Player->Play(*Target, Params, BlendSeconds);
        UpdateMembership(Slots[Handle.Index]);
        return true;
    }

    bool Seek(FAnimInstanceHandle Handle, double Seconds) noexcept override
    {
        auto* Player = Find(Handle);
        if (!Accepting.load() || !Player || !std::isfinite(Seconds)) { return false; }
        Player->Source = {};
        Player->Target.Seek(Seconds);
        Player->Sample();
        UpdateMembership(Slots[Handle.Index]);
        return true;
    }

    bool SetPaused(FAnimInstanceHandle Handle, bool Paused) noexcept override
    {
        auto* Player = Find(Handle);
        if (!Accepting.load() || !Player) { return false; }
        Player->Paused = Paused;
        UpdateMembership(Slots[Handle.Index]);
        return true;
    }

    bool SetPlayRate(FAnimInstanceHandle Handle, float Rate) noexcept override
    {
        auto* Player = Find(Handle);
        if (!Accepting.load() || !Player || !std::isfinite(Rate)) { return false; }
        Player->Target.Rate = Rate;
        UpdateMembership(Slots[Handle.Index]);
        return true;
    }

    std::span<const FAnimInstanceHandle> Evaluate(const FSimulationClock& Clock) noexcept override
    {
        if (!Accepting.load() || !(Clock.DeltaTime > 0) || !std::isfinite(Clock.DeltaTime)) { return {}; }
        const auto Count = Moving;
        for (std::uint32_t Row = 0; Row < Moving; )
        {
            auto& Player = Slots[Active[Row].Index].Player;
            Player.Advance(Clock.DeltaTime);
            if (Player.CanAdvance()) { ++Row; }
            else { SwapRows(Row, --Moving); }
        }
        // Retired rows stay in the original prefix. Publish their final samples once.
        return {Active.data(), Count};
    }

    bool GetPlayback(FAnimInstanceHandle Handle, FAnimPlaybackState& Out) const noexcept override
    {
        const auto* Player = Find(Handle);
        if (!Player) { return false; }
        const auto& To = Player->Target;
        const float Weight = Player->Weight();
        const auto& Sprite = Weight < 0.5f ? Player->Source : To;
        Out = {To.Clip->Handle, To.Time, To.Rate, Weight, Player->Pose.size(),
               Sprite.Clip->SpriteAt(Sprite.Time), !Sprite.Clip->Sprites.empty(),
               To.Loop, Player->Paused, To.Finished(), Player->PoseRevision};
        return true;
    }

    bool CopyPose(FAnimInstanceHandle Handle, std::span<FAnimBonePose> Local,
                  std::span<FMat4> Model) const noexcept override
    {
        const auto* Player = Find(Handle);
        if (!Player) { return false; }
        const auto& Pose = Player->Pose;
        if ((!Local.empty() && Local.size() < Pose.size())
            || (!Model.empty() && Model.size() < Pose.size())) { return false; }
        if (!Local.empty()) { std::copy(Pose.begin(), Pose.end(), Local.begin()); }
        if (!Model.empty())
        {
            for (std::size_t I = 0; I < Pose.size(); ++I)
            {
                const auto& B = Pose[I];
                const auto M = FMat4::MakeTRS(B.Position, B.Rotation, B.Scale);
                const auto Parent = Player->Target.Clip->Bones[I].Parent;
                Model[I] = Parent < 0 ? M : Model[static_cast<std::size_t>(Parent)] * M;
            }
        }
        return true;
    }

private:
    const std::shared_ptr<const FClip>* PlayTarget(const FPlayer* Player, FAnimClipHandle Clip,
        const FAnimPlayParams& Params, double BlendSeconds) const noexcept
    {
        if (!Accepting.load() || !Player || !Valid(Params)
            || !std::isfinite(BlendSeconds) || BlendSeconds < 0
            || (BlendSeconds > 0 && Player->Source.Clip)) { return nullptr; }
        const auto It = Clips.find(Clip.Value);
        return It != Clips.end() && Player->Target.Clip->Compatible(*It->second) ? &It->second : nullptr;
    }

    void SwapRows(std::uint32_t A, std::uint32_t B) noexcept
    {
        if (A == B) { return; }
        std::swap(Active[A], Active[B]);
        Slots[Active[A].Index].ActiveIndex = A;
        Slots[Active[B].Index].ActiveIndex = B;
    }

    void UpdateMembership(const FSlot& Slot) noexcept
    {
        const bool Advances = Slot.Player.CanAdvance();
        if (Advances == (Slot.ActiveIndex < Moving)) { return; }
        if (Advances) { SwapRows(Slot.ActiveIndex, Moving++); }
        else { SwapRows(Slot.ActiveIndex, --Moving); }
    }

    static bool Valid(const FAnimPlayParams& Params) noexcept
    {
        return std::isfinite(Params.StartSeconds) && std::isfinite(Params.Rate);
    }

    const FPlayer* Find(FAnimInstanceHandle H) const noexcept
    {
        if (!H.IsValid() || H.Index >= Slots.size() || Slots[H.Index].Generation != H.Generation)
        {
            return nullptr;
        }
        return &Slots[H.Index].Player;
    }

    FPlayer* Find(FAnimInstanceHandle H) noexcept
    {
        return const_cast<FPlayer*>(std::as_const(*this).Find(H));
    }

    std::string Name;
    ESpaceDimType Dimension;
    std::uint32_t MaxInstances;
    const std::atomic<bool>& Accepting;
    std::unordered_map<std::uint64_t, std::shared_ptr<const FClip>> Clips;
    std::vector<FSlot> Slots;
    // Active[0, Moving) advances, the rest stay alive without per-tick work.
    std::vector<FAnimInstanceHandle> Active;
    std::uint32_t Moving = 0;
    std::uint32_t FirstFree = NoSlot;
};

class FAnimationModule final : public IModule, public IAnimationService
{
public:
    bool Startup(FModuleContext& Context) override
    {
        Accepting.store(true);
        if (Context.Services.Register<IAnimationService>(this)) { return true; }
        Accepting.store(false);
        return false;
    }

    void RequestStop(FModuleContext&) noexcept override { Accepting.store(false); }

    void Shutdown(FModuleContext& Context) noexcept override
    {
        Accepting.store(false);
        try { Context.Services.Unregister<IAnimationService>(this); }
        catch (...) { ReportError("Animation service unregistration failed"); }
        Worlds.clear();
        Count.store(0);
    }

    IAnimationWorld* CreateWorld(const FAnimWorldDesc& Desc) noexcept override
    {
        if (!Accepting.load() || !Desc.MaxInstances || Desc.Dimension > ESpaceDimType::Space3D)
        {
            return nullptr;
        }
        try
        {
            auto World = std::make_unique<FAnimationWorld>(Desc, Accepting);
            std::lock_guard Lock(Mutex);
            if (!Accepting.load()) { return nullptr; }
            auto* Result = World.get();
            Worlds.emplace(Result, std::move(World));
            Count.store(Worlds.size());
            return Result;
        }
        catch (...) { return nullptr; }
    }

    bool DestroyWorld(IAnimationWorld* World) noexcept override
    {
        try
        {
            std::unique_ptr<FAnimationWorld> Retired;
            std::lock_guard Lock(Mutex);
            const auto It = Worlds.find(World);
            if (It == Worlds.end()) { return false; }
            Retired = std::move(It->second);
            Worlds.erase(It);
            Count.store(Worlds.size());
            return true;
        }
        catch (...) { return false; }
    }

    std::size_t GetWorldCount() const noexcept override { return Count.load(); }

private:
    std::atomic<bool> Accepting{false};
    std::atomic<std::size_t> Count{0};
    std::mutex Mutex;
    std::unordered_map<IAnimationWorld*, std::unique_ptr<FAnimationWorld>> Worlds;
};
} // namespace

MAHO_IMPLEMENT_MODULE(FAnimationModule, "Animation", nullptr)
