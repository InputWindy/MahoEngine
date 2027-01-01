// Copyright (c) 2026 Maho Engine contributors.
#include <AnimationFeature/IKFeature.h>
#include <GameplayFramework/ComponentChanges.h>
#include <RenderComponent/RenderComponents.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>

namespace Maho
{
namespace
{
using Gameplay::FSkeletalMeshComponent;

bool Regular(const FMat4& Matrix) noexcept
{
    const auto& M = Matrix.M;
    if (M[3] != 0 || M[7] != 0 || M[11] != 0 || M[15] != 1) return false;
    const FVec3 X{M[0], M[1], M[2]}, Y{M[4], M[5], M[6]}, Z{M[8], M[9], M[10]};
    const float Det = X.Dot(Y.Cross(Z));
    return std::isfinite(Det) && Det != 0 && FVec3{M[12], M[13], M[14]}.IsFinite();
}

struct FRig
{
    std::vector<std::int32_t> Parents;
    std::vector<std::string> Names;
    std::vector<FMat4> Inverse;
    std::size_t Users = 0;

    bool Init(std::span<const FSkeletonBoneDesc> Bones)
    {
        Parents.reserve(Bones.size());
        Names.reserve(Bones.size());
        Inverse.reserve(Bones.size());
        for (const auto& Bone : Bones)
        {
            Parents.push_back(Bone.ParentIndex);
            Names.push_back(Bone.Name);
            std::ranges::copy(Bone.InverseBindMat, Inverse.emplace_back().M);
            if (!Regular(Inverse.back())) return false;
        }
        return true;
    }

    bool Matches(std::span<const FSkeletonBoneDesc> Bones) const noexcept
    {
        if (Parents.size() != Bones.size()) return false;
        for (std::size_t I = 0; I < Bones.size(); ++I)
        {
            if (Parents[I] != Bones[I].ParentIndex || Names[I] != Bones[I].Name
                || !std::ranges::equal(Inverse[I].M, Bones[I].InverseBindMat)) return false;
        }
        return true;
    }
};

bool SameLocal(const FAnimBonePose& A, const FAnimBonePose& B) noexcept
{
    return A.Position == B.Position && A.Rotation == B.Rotation && A.Scale == B.Scale;
}
} // namespace

struct FIKFeature::FState
{
    struct FBinding
    {
        FIKSnapshot Pose;
        std::vector<FAnimBonePose> Source;
        bool Pending = false;
    };
    struct FChange
    {
        FEntity Entity;
        FBinding* Binding;
        FIKSnapshot Next{};
        std::vector<FAnimBonePose> Source{};
        FSkeletalMeshComponent* Write = nullptr;
        bool Set = false;
        bool Clear = false;
    };

    IECSRegistry& Reg;
    FAnimationFeature& Animation;
    IIKSolver& Solver;
    ESpaceDimType Dimension;
    std::unordered_map<FAssetGuid, FRig, FAssetGuidHasher> Rigs;
    std::unordered_map<FAssetGuid, FAssetGuid, FAssetGuidHasher> Clips;
    std::unordered_map<FEntity, FBinding, FEntityHasher> Bindings;
    std::vector<FChange> Changes;
    std::vector<FEcsLifecycleEvent> Events;
    std::vector<FEntityChunkView> Chunks;
    std::vector<FAnimBonePose> Sample;
    std::uint64_t Version = 0, Visibility = 0, Cursor = 0;
    FIKStats Stats{};
    bool Published = false;

    FState(IECSRegistry& Registry, FAnimationFeature& InAnimation, IIKSolver& InSolver, ESpaceDimType Dim)
        : Reg(Registry), Animation(InAnimation), Solver(InSolver), Dimension(Dim) {}

    bool Register(FAssetGuid Id, const FAnimClipDesc& Desc)
    {
        if (!Id.IsValid() || !Desc.SkeletonGuid.IsValid() || Desc.Skeleton.empty() || Clips.contains(Id))
            return false;
        auto Rig = Rigs.find(Desc.SkeletonGuid);
        if (Rig == Rigs.end())
        {
            FRig New;
            if (!New.Init(Desc.Skeleton)) return false;
            Rig = Rigs.emplace(Desc.SkeletonGuid, std::move(New)).first;
        }
        else if (!Rig->second.Matches(Desc.Skeleton)) return false;
        try { Clips.emplace(Id, Desc.SkeletonGuid); }
        catch (...) { if (!Rig->second.Users) Rigs.erase(Rig); throw; }
        if (!Animation.RegisterClip(Id, Desc))
        {
            if (!Rig->second.Users) Rigs.erase(Rig);
            Clips.erase(Id);
            return false;
        }
        ++Rig->second.Users;
        return true;
    }

    FChange& Queue(FEntity Entity)
    {
        auto [It, Added] = Bindings.try_emplace(Entity);
        try { Changes.push_back({Entity, &It->second}); }
        catch (...) { if (Added) Bindings.erase(It); throw; }
        It->second.Pending = true;
        return Changes.back();
    }

    // Only release a mesh field still holding this binding's exact key.
    bool StageMesh(FChange& Row)
    {
        const auto& Old = Row.Binding->Pose;
        const auto& Next = Row.Next;
        if ((!Old || Old->Skin.empty()) && (!Next || Next->Skin.empty())) return true;
        const auto* Mesh = Reg.GetComponentConst<FSkeletalMeshComponent>(Row.Entity);
        if (!Mesh) return true;
        const bool Owned = Old && !Old->Skin.empty() && Mesh->Pose == Old->Pose && Mesh->PoseRevision == Old->Revision;
        if (Next && !Next->Skin.empty())
        {
            if (Mesh->Mesh != Next->Target.Mesh || Mesh->AnimationSkeleton.IsValid()
                || (!Owned && (Mesh->Pose.IsValid() || Mesh->PoseRevision)))
                return false;
            Row.Set = !Owned || Old != Next;
        }
        else Row.Clear = Owned;
        return true;
    }

    bool Stage(FEntity Entity, const FAnimationComponent& Player, const FIKTargetComponent& Target)
    {
        ++Stats.Candidates;
        const auto Clip = Clips.find(Player.Clip);
        if (Clip == Clips.end() || Clip->second != Target.Skeleton) return false;
        const auto& Rig = Rigs.at(Target.Skeleton);
        if (Player.BoneCount != Rig.Parents.size()) return false;
        Sample.resize(Rig.Parents.size());
        if (!Animation.CopyPose(Entity, Sample)) return false;
        auto& Row = Queue(Entity);
        const auto& Old = Row.Binding->Pose;
        if (Old && Old->Target == Target && Old->Clip == Player.Clip
            && std::ranges::equal(Row.Binding->Source, Sample, SameLocal))
        {
            Row.Next = Old;
            return StageMesh(Row);
        }
        auto Next = std::make_shared<FIKPose>();
        Next->Clip = Player.Clip;
        Next->Target = Target;
        Next->Pose = {PoseNamespace, Entity.Pack()};
        // A feature can be detached and later replaced in this same scene.
        // Its own tick counter would recycle the previous owner's mesh key.
        Next->Revision = Reg.GetComponentWriteVersion();
        if (Next->Revision <= Version) return false;
        Next->Local.resize(Sample.size());
        Next->Model.resize(Sample.size());
        if (!Solver.Solve({Rig.Parents, Sample, Target.Goal, Dimension}, Next->Local, Next->Model, Next->Result))
            return false;
        ++Stats.Solved;
        if (Target.Mesh.IsValid())
        {
            Next->Skin.reserve(Sample.size());
            for (std::size_t I = 0; I < Sample.size(); ++I)
            {
                const auto Matrix = Next->Model[I] * Rig.Inverse[I];
                if (!Regular(Matrix)) return false;
                std::ranges::copy(Matrix.M, Next->Skin.emplace_back().begin());
            }
        }
        Row.Source = Sample;
        Row.Next = std::move(Next);
        return StageMesh(Row);
    }

    bool Gather()
    {
        bool Full = !Version || Visibility != Reg.GetVisibilityVersion();
        if (!Full && Cursor != Reg.GetLifecycleEventSequence())
        {
            auto ReadCursor = Cursor;
            Reg.ReadLifecycleEvents(ReadCursor, Events, nullptr, &Full);
        }
        const auto Query = std::as_const(Reg).Query().WithAll<FIKTargetComponent, FAnimationComponent>();
        Detail::CollectChangedChunks<FIKTargetComponent, FAnimationComponent, FSkeletalMeshComponent>(
            Query, Full ? 0 : Version, Bindings.size(), Chunks);
        for (const auto& Chunk : Chunks)
        {
            const auto Targets = Chunk.ReadColumn<FIKTargetComponent>();
            const auto Players = Chunk.ReadColumn<FAnimationComponent>();
            const auto Entities = Chunk.GetEntities();
            if (Entities.size() != Targets.size() || Entities.size() != Players.size()) return false;
            for (std::size_t I = 0; I < Entities.size(); ++I)
                if (!Stage(Entities[I], Players[I], Targets[I])) return false;
        }
        if (Full)
        {
            for (auto& [Entity, B] : Bindings)
                if (!B.Pending && !StageMesh(Queue(Entity))) return false;
        }
        else
        {
            for (const auto& Event : Events)
            {
                const auto E = Event.Entity;
                const auto It = Bindings.find(E);
                if (It == Bindings.end() || It->second.Pending) continue;
                if (!Reg.HasComponent<FIKTargetComponent>(E) || !Reg.HasComponent<FAnimationComponent>(E))
                    if (!StageMesh(Queue(E))) return false;
            }
        }
        // Take writable columns only after every requested solution is valid.
        for (auto& Row : Changes)
        {
            if (!Row.Set && !Row.Clear) continue;
            Row.Write = Reg.GetComponent<FSkeletalMeshComponent>(Row.Entity);
            if (!Row.Write) return false;
        }
        return true;
    }

    bool Tick() noexcept
    {
        Published = false;
        Stats = {};
        if (Version && Version == Reg.GetComponentWriteVersion())
        {
            Published = true;
            return true;
        }
        try { Published = Gather(); }
        catch (...) { Published = false; }
        for (auto& Row : Changes)
        {
            auto& B = *Row.Binding;
            B.Pending = false;
            if (Published)
            {
                if (Row.Write)
                {
                    Row.Write->Pose = Row.Set ? Row.Next->Pose : FAssetGuid{};
                    Row.Write->PoseRevision = Row.Set ? Row.Next->Revision : 0;
                    ++Stats.MeshWrites;
                }
                if (Row.Next != B.Pose)
                {
                    B.Pose = std::move(Row.Next);
                    B.Source = std::move(Row.Source);
                }
            }
            if (!B.Pose) Bindings.erase(Row.Entity);
        }
        Changes.clear();
        Chunks.clear();
        Events.clear();
        if (Published)
        {
            Version = Reg.GetComponentWriteVersion();
            Cursor = Reg.GetLifecycleEventSequence();
            Visibility = Reg.GetVisibilityVersion();
        }
        return Published;
    }
};

FIKFeature::FIKFeature(const void* Game, FAnimationFeature& Animation,
                       std::unique_ptr<IIKSolver> Solver, FAttached Check)
    : Host(Game), Producer(Animation), Backend(std::move(Solver)), Attached(Check) {}
FIKFeature::~FIKFeature() = default;

bool FIKFeature::OnAttach(const FGameplayContext& Context)
{
    if (State || !Backend || !Attached(Host, Producer, Context.Registry)
        || !Context.Registry->RegisterComponent<FIKTargetComponent>()
        || !Context.Registry->RegisterComponent<FSkeletalMeshComponent>()) return false;
    State = std::make_unique<FState>(*Context.Registry, Producer, *Backend, Context.Dimension);
    return true;
}

void FIKFeature::OnTick(const FGameplayTickContext& Context)
{
    if (State) State->Published = false;
    if (!State || &State->Reg != Context.Registry || State->Dimension != Context.Dimension
        || !Context.Synchronize<FIKTargetComponent, FAnimationComponent, FSkeletalMeshComponent>()
        || !State->Tick()) Context.Fail();
}

bool FIKFeature::CanDetachExternal() const noexcept
{
    return !State || (State->Bindings.empty() && State->Clips.empty());
}

void FIKFeature::OnDetach(const FGameplayContext& Context) noexcept
{
    if (State && &State->Reg == Context.Registry) State.reset();
}

bool FIKFeature::RegisterClip(FAssetGuid Id, const FAnimClipDesc& Desc) noexcept
{
    try { return State && State->Register(Id, Desc); }
    catch (...) { return false; }
}

bool FIKFeature::UnregisterClip(FAssetGuid Id) noexcept
{
    if (!State) return false;
    const auto It = State->Clips.find(Id);
    if (It == State->Clips.end() || !Producer.UnregisterClip(Id)) return false;
    const auto Rig = State->Rigs.find(It->second);
    if (!--Rig->second.Users) State->Rigs.erase(Rig);
    State->Clips.erase(It);
    return true;
}

FIKSnapshot FIKFeature::GetPose(FEntity Entity) const noexcept
{
    if (!State || !State->Published) return {};
    const auto It = State->Bindings.find(Entity);
    if (It == State->Bindings.end()) return {};
    const auto& Pose = It->second.Pose;
    const auto* Goal = State->Reg.GetComponentConst<FIKTargetComponent>(Entity);
    const auto* Clip = State->Reg.GetComponentConst<FAnimationComponent>(Entity);
    if (!Goal || Pose->Target != *Goal || !Clip || Pose->Clip != Clip->Clip
        || !Producer.CopyPose(Entity, {})) return {};
    return Pose;
}

FIKStats FIKFeature::GetLastStats() const noexcept
{
    return State && State->Published ? State->Stats : FIKStats{};
}
} // namespace Maho
