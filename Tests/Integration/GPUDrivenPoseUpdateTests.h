// Copyright (c) 2026 Maho Engine contributors.
#pragma once

void TestIncrementalPoses()
{
    // Two independent poses on one two-bone mesh. Keep a rigid object
    // between them so no update can assume that all actors form a suffix.
    const auto Backend = CreateBackend();
    EXPECT(Backend);
    FMeshAssetMeta Meta;
    Meta.BoundsMin[0] = -.36f;
    Meta.BoundsMax[0] = .36f;
    Meta.BoundsMin[1] = -.4f;
    Meta.BoundsMax[1] = .4f;
    Meta.BoundingRadius = .54f;
    Meta.MaterialSlots = {{"Left", Left}, {"Right", Right}, {"Far", Coarse}};
    Meta.Lods = {
        {0, 8, 12, 0, 1.f, {{0, 6, 0}, {6, 6, 1}}},
        {1, 4, 6, 0, .25f, {{0, 6, 2}}}
    };
    auto SkinMeta = Meta;
    SkinMeta.bIsSkinned = true;
    SkinMeta.SkeletonGuid = Skeleton;
    const std::array RigidData{MakeMesh<FStaticMeshLodPayload>(true), MakeMesh<FStaticMeshLodPayload>(false)};
    auto SkinData = std::array{MakeMesh<FSkinnedMeshLodPayload>(true), MakeMesh<FSkinnedMeshLodPayload>(false)};
    for (auto& Level : SkinData)
        for (auto& V : Level.Vertices)
        {
            V.BoneIndices[1] = 1;
            V.BoneWeights[0] = 49151;
            V.BoneWeights[1] = 16384;
        }
    // A single influence, many equal blends, then a different blend of
    // the same bones only at the very end of the coarsest reachable LOD.
    // Dropping the latter by keying just on indices would accept a singular
    // pose below. Its middle lanes are deliberately inactive.
    auto& Single = SkinData.front().Vertices.front();
    Single.BoneWeights[0] = 65535;
    Single.BoneWeights[1] = 0;
    auto& Tail = SkinData.back().Vertices.back();
    Tail.BoneWeights[0] = Tail.BoneWeights[3] = 32767;
    Tail.BoneWeights[1] = 0;
    Tail.BoneIndices[3] = 1;
    const std::array Sources{FMeshSource{Skinned, 0, &SkinMeta, {}, SkinData},
                             FMeshSource{Mesh, 0, &Meta, RigidData, {}}};
    constexpr FAssetGuid OtherPose{1, 27};
    std::array<FRenderProxy, 3> Actors{};
    for (std::size_t I = 0; I < Actors.size(); ++I)
    {
        Actors[I].Object = I+1;
        Actors[I].RelativeWorldAabb = {{-2,-2,-2},{2,2,2}};
    }
    Actors[0].Payload = FSkeletalMeshProxy{Skinned, {}, Pose, 1};
    Actors[1].Payload = FStaticMeshProxy{Mesh};
    Actors[2].Payload = FSkeletalMeshProxy{Skinned, {}, OtherPose, 1};
    auto& First = std::get<FSkeletalMeshProxy>(Actors[0].Payload);
    auto& Second = std::get<FSkeletalMeshProxy>(Actors[2].Payload);
    EXPECT(Second.OverrideMaterials.SetMaterial(1, Override));
    std::array A{FVertexObjectData::Identity, FVertexObjectData::Identity};
    auto B = A;
    B[1][13] = .2f;
    std::array Poses{FPoseSource{Pose, 1, Skeleton, A}, FPoseSource{OtherPose, 1, Skeleton, B}};
    std::string Error;
    const auto Full = [&](const FRenderSceneSnapshot& Snapshot)
    {
        constexpr std::array Displacements{.01f,.03f,.02f,.05f,0.f};
        auto Result = Backend->Build({Snapshot, Sources, {}, Poses, {}, Materials, Displacements}, Error);
        EXPECT(Result);
        return Result;
    };
    const auto Compare = [&](const auto& Packet)
    {
        EXPECT(Packet);
        const auto Reference = Full(Packet->Snapshot);
        EXPECT(Packet->Objects.size() == Reference->Objects.size());
        EXPECT(Packet->Identities.size() == Reference->Identities.size());
        EXPECT(Packet->Candidates.size() == Reference->Candidates.size());
        EXPECT(Packet->Batches.size() == Reference->Batches.size());
        for (std::size_t I = 0; I < Packet->Objects.size(); ++I)
        {
            EXPECT(!std::memcmp(&Packet->Objects[I], &Reference->Objects[I], sizeof(FVertexObjectData)));
            const auto& X = Packet->Identities[I];
            const auto& Y = Reference->Identities[I];
            EXPECT(X.Key(*Packet->Snapshot) == Y.Key(*Reference->Snapshot) && X.Object == Y.Object
                && X.Batch == Y.Batch && X.FirstSection == Y.FirstSection && X.SectionCount == Y.SectionCount);
        }
        for (std::size_t I = 0; I < Packet->Candidates.size(); ++I)
            EXPECT(!std::memcmp(&Packet->Candidates[I], &Reference->Candidates[I], sizeof(FCandidate)));
        for (std::size_t I = 0; I < Packet->Batches.size(); ++I)
        {
            const auto& X = Packet->Batches[I];
            const auto& Y = Reference->Batches[I];
            EXPECT(X.Geometry == Y.Geometry && X.First == Y.First && X.Count == Y.Count
                && X.ObjectIndex == Y.ObjectIndex && X.Bones == Y.Bones);
        }
    };
    FTestSceneStream Stream;
    const auto Base = Full(Stream.Publish(Actors));
    EXPECT(Base->Objects.size() == 3 && Base->Batches.size() == 3);
    const auto Initial = Poses;
    const auto FirstBatch = Base->Identities.front().Batch;
    const auto SavedBones = Base->Batches[FirstBatch].Bones;
    EXPECT(SavedBones.size() == 2);
    First.PoseRevision = Poses[0].Revision = 2;
    A[1][12] = .25f;
    Actors[0].RelativePosition.X = .2f;
    Actors[0].Rotation = FQuat::FromAxisAngle({0,0,1}, .25f);
    Actors[0].Scale = {1.2f, .8f, 1};
    Actors[0].RelativeWorldAabb = {{-1,-1,-1},{3,2,1}};
    const auto Step = Stream.Publish(Actors);
    const auto Reject = [&](const FPoseSource& Invalid)
    {
        EXPECT(!UpdatePoses(*Base, Step, {&Invalid,1}, Error));
        const std::array All{Invalid, Poses[1]};
        EXPECT(!Backend->Build({Step, Sources, {}, All, {}, Materials}, Error));
    };
    EXPECT(!UpdatePoses(*Base, Step, {}, Error));
    Reject(Initial[0]);
    Reject(FPoseSource{Pose, 2, Mesh, A});
    Reject(FPoseSource{Pose, 2, Skeleton, {A.data(),1}});
    auto Bad = A;
    Bad[1][0] = std::numeric_limits<float>::infinity();
    Reject(FPoseSource{Pose, 2, Skeleton, Bad});
    Bad = A;
    Bad[0][0] = 0;
    Reject(FPoseSource{Pose, 2, Skeleton, Bad});
    Bad = A;
    Bad[1][0] = -1; // Each matrix is regular, the normalized blend is singular.
    Reject(FPoseSource{Pose, 2, Skeleton, Bad});
    const std::array Duplicate{Poses[0], Poses[0]};
    EXPECT(!UpdatePoses(*Base, Step, Duplicate, Error));
    const auto Copy = std::make_shared<FScene>(*Base);
    EXPECT(!UpdatePoses(*Copy, Step, {Poses.data(),1}, Error));
    auto Omitted = std::make_shared<FRenderScenePacket>(*Step);
    FRenderScenePacket::SetChanges(Base->Snapshot, Omitted, {});
    EXPECT(!UpdatePoses(*Base, Omitted, {Poses.data(),1}, Error));
    const auto One = UpdatePoses(*Base, Step, {Poses.data(),1}, Error);
    EXPECT(One && One->Snapshot == Step && One->Indices.data() == Base->Indices.data());
    Compare(One);
    EXPECT(Base->Batches[FirstBatch].Bones == SavedBones);

    // Changing just the transform does not require resubmitting an old palette.
    Actors[2].RelativePosition.Y = -.3f;
    Actors[2].RelativeWorldAabb = {{-1,-3,-1},{1,1,1}};
    const auto Moved = Stream.Publish(Actors);
    const auto Two = UpdatePoses(*One, Moved, {}, Error);
    EXPECT(Two && Two->Snapshot == Moved);
    Compare(Two);
    EXPECT(!UpdatePoses(*Base, Moved, Poses, Error));

    First.PoseRevision = Poses[0].Revision = 3;
    Second.PoseRevision = Poses[1].Revision = 2;
    A[0][13] = .15f;
    B[1][12] = -.4f;
    const auto Both = Stream.Publish(Actors);
    EXPECT(!UpdatePoses(*Two, Both, {Poses.data(),1}, Error));
    const std::array Reverse{Poses[1], Poses[0]};
    const auto Three = UpdatePoses(*Two, Both, Reverse, Error);
    EXPECT(Three && Three->Snapshot == Both);
    Compare(Three);
    EXPECT(Base->Batches[FirstBatch].Bones == SavedBones);
    EXPECT(!Three->SharesRigidLayout(*Two));
    TSceneRows<FVertexObjectData> History;
    std::vector<std::uint32_t> Prior;
    std::uint64_t Compared = 0;
    EXPECT(ResolveObjectHistory(*Three, Two.get(), History, &Prior, Compared));
    EXPECT(Three->SharesMotionLayout(*Two));
    std::vector<FVertexObjectData> Reference;
    std::vector<std::uint32_t> PriorReference;
    EXPECT(ResolveObjectHistory(*Three, Two.get(), Reference, &PriorReference));
    EXPECT(Prior == PriorReference && History.size() == Reference.size());
    for (std::size_t I = 0; I < Reference.size(); ++I)
        EXPECT(!std::memcmp(&History[I], &Reference[I], sizeof(FVertexObjectData)));
    EXPECT(Prior.size() == Three->Batches.size());
    for (std::size_t I = 0; I < Three->Batches.size(); ++I)
        if (Three->Batches[I].Geometry == EGeometry::Skin) EXPECT(Prior[I] == I);

    // If a second actor starts using a still-live pose key, its palette
    // cannot contradict the bytes of the unchanged actor.
    {
        FTestSceneStream Local;
        const auto Before = Full(Local.Publish(Actors));
        auto Shared = Actors;
        auto& Join = std::get<FSkeletalMeshProxy>(Shared[2].Payload);
        Join.Pose = First.Pose;
        Join.PoseRevision = First.PoseRevision;
        const auto Next = Local.Publish(Shared);
        const FPoseSource Wrong{First.Pose, First.PoseRevision, Skeleton, B};
        EXPECT(!UpdatePoses(*Before, Next, {&Wrong,1}, Error));
        Compare(UpdatePoses(*Before, Next, {Poses.data(),1}, Error));
    }

    // Isolate each layout change on a fresh real scene so rejection can
    // never be explained by a missing predecessor from the previous case.
    const auto Different = [&](auto Edit)
    {
        FTestSceneStream Local;
        const auto Before = Full(Local.Publish(Actors));
        auto Changed = Actors;
        Edit(Changed[0], std::get<FSkeletalMeshProxy>(Changed[0].Payload));
        EXPECT(!UpdatePoses(*Before, Local.Publish(Changed), {}, Error));
    };
    Different([](auto&, auto& Actor) { EXPECT(Actor.OverrideMaterials.SetMaterial(0, Override)); });
    Different([](auto&, auto& Actor) { Actor.Mesh = Mesh; });
    Different([](auto&, auto& Actor) { Actor.Lod.Min = 1; });
    Different([](auto& P, auto&) { P.Intent.Set(ERenderParticipation::MainView, false); });
    Different([](auto& P, auto&) { P.VisibilityMask = 7; });
    auto Replacement = Actors[0];
    Replacement.Object = 8;
    const auto Removed = Actors[0].Key();
    EXPECT(Stream.Scene->Apply({{}, {&Replacement,1}, {&Removed,1}}));
    const auto Replaced = Stream.Scene->Snapshot();
    EXPECT(Replaced && Replaced->Size() == Actors.size());
    EXPECT(!UpdatePoses(*Three, Replaced, {}, Error));
    const auto Rebuilt = Full(Replaced);
    EXPECT(Rebuilt->Batches.size() == 3 && Rebuilt->Identities.size() == 3);
    EXPECT(Rebuilt->Snapshot == Replaced && Rebuilt->Identities.back().Key(*Replaced) !=
        Three->Identities.back().Key(*Both));
    const auto RemovedAgain = Replacement.Key();
    EXPECT(Stream.Scene->Apply({{}, {}, {&RemovedAgain,1}}));
    EXPECT(!UpdatePoses(*Rebuilt, Stream.Scene->Snapshot(), {}, Error));
    std::printf("GPUDriven incremental poses actors=2 bones=2 reference=matched retry=ok\n");
}
