// Copyright (c) 2026 Maho Engine contributors.
// Included by GPUDrivenTests.cpp after the shared Gameplay fixture.
#pragma once

void CheckShadowScenePackets(FRenderer& Renderer, IRHI& Device)
{
    using FClock = std::chrono::steady_clock;
    const auto Micros = [](auto A, auto B) { return std::chrono::duration<double,std::micro>(B - A).count(); };
    std::array<FSurface, Materials.size()> Rows{};
    for (std::size_t I = 0; I < Rows.size(); ++I) Rows[I].Material = Materials[I];
    std::array<float,4> Atlas{0, .4f, .75f, 1};
    FShadowHeights Heights{Height,2,2,Atlas};
    const auto All = BuildScene(EScene::All);
    auto& RHI = Device.ResourceAccess();
    auto& RDG = *Renderer.GetRDG();
    const auto Before = Device.GetCounters();
    std::string Error;
    const auto Reject = [&](const FShadowScene& Source)
    {
        EXPECT(!CreateCascadeCasters(RHI, Source, Error) && !Error.empty());
        EXPECT(!CreateVirtualCasters(RHI, Source, Error) && !Error.empty());
    };
    const FShadowScene Source{*All, Rows, ~0u, {&Heights,1}};
    EXPECT(All->Snapshot && All->Objects.size() == 10 && All->Candidates.size() == 26);
    Rows.front().Program.Silhouette = {"offset.y = sin(time);", {}, 0.f};
    Reject(Source);
    Rows.front().Program.Silhouette = {{}, "alpha *= 0.5;", 0.f};
    Reject(Source); // coverage on an opaque caster would disagree with the main path
    Rows.front().Program.Silhouette = {};
    Reject({*All, Rows, Landscape}); // no implicit flat terrain
    Reject({*All, std::span(Rows).first(4)});
    Atlas.back() = std::numeric_limits<float>::infinity();
    Reject(Source);
    Atlas.back() = 1;
    auto Bad = *All;
    Bad.bRequiresVirtualCut = true;
    Reject({Bad, Rows});
    Bad.bRequiresVirtualCut = false;
    Bad.Candidates.front().Intent.Flags |= 0x80000000u;
    Reject({Bad, Rows, Static});
    Bad = *All;
    Bad.Candidates.front().IndexCount = UINT32_MAX;
    Reject({Bad, Rows, Static});
    Bad = *All;
    Bad.Candidates.front().HalfSize[3] = 0;
    Reject({Bad, Rows, Static});
    Bad = *All;
    Bad.Candidates.front().HalfSize[0] = -1;
    Reject({Bad, Rows, Static});
    // Removing a layer also removes its CPU asset dependency.
    EXPECT(CreateCascadeCasters(RHI, {*All, Rows, ~std::uint32_t(Landscape)}, Error) && Error.empty());
    EXPECT(CreateVirtualCasters(RHI, {*All, Rows, ~std::uint32_t(Landscape)}, Error) && Error.empty());

    const auto Check = [&](const FShadowScene& SourceData, unsigned Fine, unsigned CoarseCount,
                           unsigned Total, unsigned Clusters, unsigned Repeat, bool ReadsTime = false,
                           const FMaterialSilhouettes* ExpectedPrograms = nullptr)
    {
        const auto Start = FClock::now();
        const auto C = CreateCascadeCasters(RHI, SourceData, Error);
        const auto Middle = FClock::now();
        const auto V = CreateVirtualCasters(RHI, SourceData, Error);
        const auto End = FClock::now();
        if (!C || !V) std::fprintf(stderr, "Shadow scene failed: %s\n", Error.c_str());
        EXPECT(C && V && Error.empty() && V->CacheRevision() != 0);
        std::array Projection{FVertexObjectData::Identity, FVertexObjectData::Identity};
        Projection[0][0] = Projection[0][5] = 32;
        Projection[1][0] = Projection[1][5] = .001f;
        const auto Programs = ExpectedPrograms ? *ExpectedPrograms : CollectSilhouettes(SourceData.Surfaces);
        const bool Programmed = !Programs.Programs.empty();
        const Sh::FSilhouetteLayout SilhouetteLayout{Programs};
        std::size_t RangeCount = 0;
        const auto BeginImports = FClock::now();
        for (unsigned N = 0; N < Repeat; ++N)
        {
            FRDGBuilder Draft(RDG);
            Sh::FCascadeGeometry Cascades{};
            VirtualShadow::FPageGeometry Pages{};
            EXPECT(C->Import(Draft.View(), Projection, 1024, Cascades));
            EXPECT(V->Import(Draft.View(), Pages));
            EXPECT(Pages.IndexCount == Total && Pages.ClusterCount == Clusters);
            EXPECT(Pages.Vertices.IsValid() == bool(Total) && Pages.Indices.IsValid() == bool(Total));
            EXPECT(Cascades.Vertices.IsValid() == bool(Total) && Cascades.Indices.IsValid() == bool(Total));
            if (Programmed)
            {
                EXPECT(Pages.Silhouettes && *Pages.Silhouettes == Programs);
                EXPECT(Cascades.Silhouettes && *Cascades.Silhouettes == Programs);
                EXPECT(Pages.TimeInvariant == !ReadsTime);
                EXPECT(Pages.AnimatedBounds.empty() == !ReadsTime && Pages.AnimatedBounds.size() <= 64);
                for (const auto& Box : Pages.AnimatedBounds)
                    for (unsigned K = 0; K < 3; ++K)
                        EXPECT(Box.Max[K] - Box.Min[K] >= 2.f * Programs.Programs[0].MaxDisplacement);
            }
            else EXPECT(!Pages.Silhouettes && Pages.AnimatedBounds.empty() && !Cascades.Silhouettes);
            EXPECT(Cascades.ProgramInputs.IsValid() == SilhouetteLayout.Extended());
            if (SilhouetteLayout.Extended())
            {
                EXPECT(Pages.ProgramVertexCount == Pages.VertexCount);
                const auto Words = Pages.MaterialCount * (8u + SilhouetteLayout.MaterialWords())
                    + Pages.ProgramVertexCount * SilhouetteLayout.VertexWords();
                EXPECT(Draft.View().GetBufferSize(Pages.Materials) == 4 * Words);
                const auto Vertices = Draft.View().GetBufferSize(Cascades.Vertices) / sizeof(Sh::FCascadeVertex);
                EXPECT(Vertices == Cascades.ProgramVertexCount);
                const auto CsmWords = Draft.View().GetBufferSize(Cascades.ProgramInputs) / 4;
                std::uint32_t Distinct = 0;
                for (const auto& Draw : Cascades.Draws)
                {
                    EXPECT(SilhouetteLayout.Fits(Vertices, std::uint64_t{Draw.InputRow}+1, CsmWords));
                    if (Draw.InputRow < 32) Distinct |= 1u << Draw.InputRow;
                }
                // Equal source programs with different bound constants must
                // survive both range merge passes as independent material rows.
                if (SilhouetteLayout.MaterialWords()) EXPECT((Distinct & (Distinct - 1u)) != 0);
            }
            unsigned High = 0, Low = 0;
            for (const auto& Range : Cascades.Draws)
            {
                EXPECT(Range.Program == unsigned(Programmed));
                if (Range.Levels & 1u) High += Range.IndexCount;
                if (Range.Levels & 2u) Low += Range.IndexCount;
            }
            EXPECT(High == Fine && Low == CoarseCount);
            RangeCount = Cascades.Draws.size();
            if (Repeat > 1) EXPECT(RangeCount == 2); // two LOD windows, all opaque
            if (N == 0)
            {
                Sh::FCascadeGeometry Again{};
                EXPECT(C->Import(Draft.View(), Projection, 1024, Again));
                EXPECT(Again.Vertices == Cascades.Vertices && Again.Indices == Cascades.Indices);
                EXPECT(!C->Import(Draft.View(), Projection, 0, Again));
                EXPECT(Again.Vertices == Cascades.Vertices && Again.Indices == Cascades.Indices);
            }
            Draft.Abort();
        }
        if (Repeat > 1)
            std::printf("ShadowPackets objects=%zu candidates=%zu csm_ranges=%zu vsm_clusters=%u animated=%u "
                "csm_build_us=%.2f vsm_build_us=%.2f retry_import_avg_us=%.2f drafts=%u\n",
                SourceData.Scene.Objects.size(), SourceData.Scene.Candidates.size(), RangeCount,
                Clusters, unsigned(ReadsTime), Micros(Start, Middle), Micros(Middle, End),
                Micros(BeginImports, FClock::now()) / Repeat, Repeat);
    };
    // A retained rigid prefix may share sealed mesh streams with a moving
    // suffix. Reordering the upload alone must not change coverage. Forked
    // histories, changed transforms and failed publications remain isolated.
    {
        const auto Publish = [&](FVirtualCasterHistory& History, const FScene& Packet, unsigned Group)
        {
            auto C = CreateVirtualCasters(RHI,{Packet,Rows,~0u,{&Heights,1}},Error,{},Group,&History);
            EXPECT(C && Error.empty() && C->CacheRevision());
            return C;
        };
        FVirtualCasterHistory History;
        const auto Original = Publish(History,*All,1);
        // The allocation may have room for additional moving clusters.
        // The binning pass must not interpret the spare rows as casters.
        {
            FRDGBuilder Draft(RDG);
            VirtualShadow::FPageGeometry Pages{};
            EXPECT(Original->Import(Draft.View(), Pages));
            EXPECT(Pages.ClusterCount == 26 && Pages.ClusterGroupCount == 1);
            EXPECT(Draft.View().GetBufferSize(Pages.Clusters) > (26u + 1u) * 48u);
        }
        const auto Key = Original->CacheRevision();
        EXPECT(Publish(History,*All,0)->CacheRevision() == Key);
        FVirtualCasterHistory Branch = History;
        auto Moved = *All;
        const auto Id = All->Candidates.front().Draw.ObjectIndex;
        Moved.Objects[Id].World[12] += 2.f;
        // CPU preparation owns its rows, borrows no device buffer and
        // cannot overwrite a newer publication or image revision.
        {
            FVirtualCasterHistory Fork = History;
            const auto Baseline = Fork.Last;
            FRHIResourceInspectStats A{}, B{};
            Device.GetResourceInspectStats(A);
            auto Local = *All;
            auto Draft = PrepareVirtualCasters(RHI,{Local,Rows,~0u,{&Heights,1}},Error,{},1,&Fork);
            Device.GetResourceInspectStats(B);
            EXPECT(Draft && Error.empty() && Fork.Last == Baseline && A.LiveBufferBytes == B.LiveBufferBytes);
            Local.Objects[Id].World[12] += 2.f;
            auto Fresh = PublishVirtualCasters(RHI,std::move(Draft),Error,&Fork);
            EXPECT(Fresh && Fresh->CacheRevision() == Key && Error.empty() && !Draft);
            EXPECT(!PublishVirtualCasters(RHI,std::move(Draft),Error,&Fork) && !Error.empty());
            auto Stale = PrepareVirtualCasters(RHI,{Local,Rows,~0u,{&Heights,1}},Error,{},1,&Fork);
            EXPECT(Stale && Error.empty());
            const auto NewKey = Publish(Fork,Moved,1)->CacheRevision();
            const auto Current = Fork.Last;
            EXPECT(NewKey != Key && !PublishVirtualCasters(RHI,std::move(Stale),Error,&Fork));
            EXPECT(!Error.empty() && Fork.Last == Current);
            auto Wrong = PrepareVirtualCasters(RHI,{Local,Rows,~0u,{&Heights,1}},Error,{},1,&Fork);
            EXPECT(Wrong && Error.empty());
            ++Fork.ImageRevision;
            EXPECT(!PublishVirtualCasters(RHI,std::move(Wrong),Error,&Fork) && !Error.empty());
            EXPECT(Fork.Last == Current && Fork.ImageRevision == 1);
            auto Untracked = PrepareVirtualCasters(RHI,{Local,Rows,0},Error);
            EXPECT(Untracked && !PublishVirtualCasters(RHI,std::move(Untracked),Error,&Fork));
            EXPECT(Fork.Last == Current && !Error.empty());
            auto Standalone = PrepareVirtualCasters(RHI,{Local,Rows,~0u,{&Heights,1}},Error);
            EXPECT(Standalone && PublishVirtualCasters(RHI,std::move(Standalone),Error) && Error.empty());
        }
        const auto Changed = Publish(Branch,Moved,1)->CacheRevision();
        EXPECT(Changed != Key);
        EXPECT(Publish(History,*All,1)->CacheRevision() == Key);
        EXPECT(Publish(Branch,Moved,0)->CacheRevision() == Changed);
        auto Invalid = Moved;
        Invalid.Indices[All->Candidates.front().Draw.IndexOffset] = UINT32_MAX;
        EXPECT(!CreateVirtualCasters(RHI,{Invalid,Rows,~0u,{&Heights,1}},Error,{},1,&Branch));
        EXPECT(Publish(Branch,Moved,1)->CacheRevision() == Changed);
        // An edit back to identical bytes cannot claim a stale topology or
        // force a new revision merely because the vector has detached.
        auto Detached = *All;
        Detached.Indices.front() = All->Indices.front();
        EXPECT(Publish(History,Detached,1)->CacheRevision() == Key);
        EXPECT(Publish(History,*All,1)->CacheRevision() == Key);
        // A UV-only alpha expression on a nonrigid suffix must not evict
        // the opaque prefix. Keep the live expression, revision and bounds.
        {
            auto Fork = History;
            auto& Sheet = Rows.back();
            Sheet.Blend = ESurfaceBlend::Masked;
            Sheet.Program.Silhouette.Coverage = "alpha*=step(0.5,uv0.x);";
            const auto Cutout = Publish(Fork,*All,1);
            const auto CutKey = Cutout->CacheRevision();
            EXPECT(CutKey != Key && Publish(Fork,*All,1)->CacheRevision() == CutKey);
            {
                FRDGBuilder Draft(RDG);
                VirtualShadow::FPageGeometry Pages{};
                EXPECT(Cutout->Import(Draft.View(), Pages));
                EXPECT(Pages.Silhouettes && Pages.TimeInvariant && Pages.ClusterCount == 26);
                EXPECT(Draft.View().GetBufferSize(Pages.Clusters) > (26u + 1u) * 48u);
            }
            Sheet.Program.Silhouette.Coverage = "alpha*=step(time,uv0.x);";
            const auto Animated = Publish(Fork,*All,1);
            EXPECT(Animated->CacheRevision() != CutKey);
            {
                FRDGBuilder Draft(RDG);
                VirtualShadow::FPageGeometry Pages{};
                EXPECT(Animated->Import(Draft.View(), Pages));
                EXPECT(!Pages.TimeInvariant && !Pages.AnimatedBounds.empty());
            }
            Sheet.Program.Silhouette = {};
            Sheet.Blend = ESurfaceBlend::Opaque;
        }
        auto Removed = CreateVirtualCasters(RHI,{*All,Rows,0},Error,{},1,&History);
        EXPECT(Removed && Removed->CacheRevision() != Key);
        EXPECT(Publish(History,*All,1)->CacheRevision() != Removed->CacheRevision());
    }
    // A mixed publication may keep both sealed tables while changing a
    // palette, batch envelope, quantization domain or material. Compare
    // the retained result to an independent rebuild of the same coverage.
    {
        constexpr std::uint32_t Mixed = Instances | Skin;
        std::uint32_t RigidBatch = UINT32_MAX, SkinBatch = UINT32_MAX, RigidObject = UINT32_MAX;
        for (const auto& C : All->Candidates)
        {
            if (C.VisibilityMask & Instances)
            {
                RigidBatch = C.Batch;
                RigidObject = C.Draw.ObjectIndex;
            }
            if (C.VisibilityMask & Skin) SkinBatch = C.Batch;
        }
        EXPECT(RigidBatch != UINT32_MAX && SkinBatch != UINT32_MAX && RigidBatch != SkinBatch);
        FVirtualCasterHistory History;
        const auto Publish = [&](FVirtualCasterHistory& Target, const FScene& Packet, std::uint32_t Mask)
        {
            auto C = CreateVirtualCasters(RHI,{Packet,Rows,Mask},Error,{},1,&Target);
            EXPECT(C && Error.empty());
            FRDGBuilder Draft(RDG);
            VirtualShadow::FPageGeometry Pages{};
            EXPECT(C->Import(Draft.View(), Pages));
            EXPECT(Pages.ClusterCount == (Mask == Mixed ? 9u : 3u));
            EXPECT(Pages.IndexCount == (Mask == Mixed ? 54u : 18u));
            return C->CacheRevision();
        };
        const auto CheckFull = [&](const FScene& Packet, std::uint64_t Expected)
        {
            auto Cold = Packet;
            Cold.Indices.front() = Packet.Indices.front();
            auto Fork = History;
            EXPECT(Publish(Fork,Cold,Mixed) == Expected);
        };
        const auto Original = Publish(History,*All,Mixed);
        auto Branch = History;
        auto Posed = *All;
        Posed.Batches[SkinBatch].Bones.front()[13] += .25f;
        EXPECT(Posed.Candidates.SharesOnCopy() && Posed.Objects.SharesOnCopy());
        const auto Changed = Publish(History,Posed,Mixed);
        EXPECT(Changed != Original && Publish(History,Posed,Mixed) == Changed);
        CheckFull(Posed,Changed);
        const auto RejectEdit = [&](const FScene& Invalid)
        {
            const auto BeforeEdit = History.Last;
            EXPECT(!CreateVirtualCasters(RHI,{Invalid,Rows,Mixed},Error,{},1,&History));
            EXPECT(!Error.empty() && History.Last == BeforeEdit);
        };
        auto Broken = Posed;
        Broken.Batches[RigidBatch].Count = 0;
        RejectEdit(Broken);
        Broken = Posed;
        Broken.Batches[SkinBatch].ObjectIndex = RigidObject;
        RejectEdit(Broken);
        Broken = Posed;
        Broken.QuantizationBounds.clear();
        RejectEdit(Broken);
        EXPECT(Publish(History,Posed,Mixed) == Changed);
        auto Moved = Posed;
        Moved.Objects[RigidObject].World[12] += .5f;
        const auto MovedKey = Publish(History,Moved,Mixed);
        EXPECT(MovedKey != Changed);
        CheckFull(Moved,MovedKey);
        EXPECT(Publish(Branch,*All,Mixed) == Original);
        EXPECT(Publish(Branch,*All,Skin) != Original);
        EXPECT(Publish(Branch,*All,Mixed) != Original);
    }
    // Two instances share a skinned mesh but have independent palettes.
    // Detach the immutable index table to force a full build as an oracle.
    // Equal cache revisions require equal bounds, triangle positions, LOD
    // intervals and all shadow-relevant material inputs on these small meshes.
    {
        const auto Pair = BuildScene(EScene::Pair);
        FVirtualCasterHistory History;
        const auto Publish = [&](FVirtualCasterHistory& Target, const FScene& Packet)
        {
            auto C = CreateVirtualCasters(RHI,{Packet,Rows},Error,{},1,&Target);
            EXPECT(C && Error.empty() && C->CacheRevision());
            return C->CacheRevision();
        };
        const auto CheckFull = [&](const FScene& Packet, std::uint64_t Expected)
        {
            auto Cold = Packet;
            Cold.Indices.front() = Packet.Indices.front();
            auto Fork = History;
            EXPECT(Publish(Fork,Cold) == Expected);
        };
        const auto Original = Publish(History,*Pair);
        auto Other = History;
        auto Edit = *Pair;
        Edit.Batches.back().Bones.front()[12] += .125f;
        const auto PoseKey = Publish(History,Edit);
        EXPECT(PoseKey != Original && Publish(History,Edit) == PoseKey);
        CheckFull(Edit,PoseKey);
        EXPECT(Publish(Other,*Pair) == Original);
        // Identical influence rows in two dirty batches must never share
        // a world-space product across distinct palettes or transforms.
        Edit.Batches.front().Bones.front()[13] += .125f;
        Edit.Batches.back().Bones.front()[13] -= .125f;
        const auto Dual = Publish(History,Edit);
        EXPECT(Dual != PoseKey);
        CheckFull(Edit,Dual);
        Edit.Objects[Edit.Batches.front().ObjectIndex].World[13] += .25f;
        const auto Moved = Publish(History,Edit);
        EXPECT(Moved != Dual);
        CheckFull(Edit,Moved);
        const auto Last = History.Last;
        auto Broken = Edit;
        Broken.Batches.back().Bones.front()[15] = 0;
        EXPECT(!CreateVirtualCasters(RHI,{Broken,Rows},Error,{},1,&History) && History.Last == Last);
        Broken = Edit;
        Broken.SkinVertices.front().Position[0] = std::numeric_limits<float>::infinity();
        EXPECT(!CreateVirtualCasters(RHI,{Broken,Rows},Error,{},1,&History) && History.Last == Last);
        // Reuse the same fine-LOD points in opaque and UV-masked sections.
        // Only edit draw offsets, keeping both source pools sealed for refit.
        {
            auto Split = Edit;
            const auto First = Split.Batches.front().First;
            Split.Candidates[First+1].Draw.IndexOffset = Pair->Candidates[First].Draw.IndexOffset;
            auto& Mask = Rows[Pair->Candidates[First+1].Draw.MaterialIndex];
            const auto SavedMask = Mask;
            Mask.Blend = ESurfaceBlend::Masked;
            Mask.Program.Silhouette.Coverage = "alpha*=step(0.5,uv0.x);";
            EXPECT(Split.SkinVertices.SharesOnCopy() && Split.Indices.SharesOnCopy());
            const auto Initial = Publish(History,Split);
            Split.Batches.front().Bones.front()[12] += .25f;
            Split.Batches.back().Bones.front()[12] -= .25f;
            const auto Refit = Publish(History,Split);
            EXPECT(Refit != Initial && Publish(History,Split) == Refit);
            CheckFull(Split,Refit);
            Mask = SavedMask;
            History.Last = Last;
        }
        Edit.SkinVertices.front().Position[0] += .125f;
        const auto MeshKey = Publish(History,Edit);
        EXPECT(MeshKey != Moved);
        CheckFull(Edit,MeshKey);
        const auto& Batch = Edit.Batches.back();
        for (auto I=Batch.First; I<Batch.First+Batch.Count; ++I) Edit.Candidates[I].HalfSize[0] += 1.f;
        const auto LodKey = Publish(History,Edit);
        EXPECT(LodKey != MeshKey);
        CheckFull(Edit,LodKey);
        auto& Sheet = Rows[Edit.Candidates.back().Draw.MaterialIndex];
        Sheet.Blend = ESurfaceBlend::Masked;
        Sheet.Program.Silhouette.Coverage = "alpha*=step(0.5,uv0.x);";
        const auto MaskedKey = Publish(History,Edit);
        EXPECT(MaskedKey != LodKey);
        CheckFull(Edit,MaskedKey);
        Sheet.Program.Silhouette = {};
        Sheet.Blend = ESurfaceBlend::Opaque;
        EXPECT(Publish(History,Edit) != MaskedKey);
        const auto BeforeRemoval = Publish(History,Edit);
        Edit.Candidates.resize(Batch.First);
        Edit.Batches.pop_back();
        const auto Removed = Publish(History,Edit);
        EXPECT(Removed != BeforeRemoval);
        CheckFull(Edit,Removed);
        EXPECT(Publish(History,*Pair) != Removed);
    }
    // Eight two-LOD objects, a one-level HLOD and one landscape.
    Check(Source, 108, 60, 156, 26, 1);
    Check({*All, Rows, 0}, 0, 0, 0, 0, 1);
    // Caster filtering precedes height lookup and LOD traversal. A hidden
    // primitive may cast, and a visible one may have no shadow geometry.
    auto IntentScene = *All;
    for (auto& Candidate : IntentScene.Candidates)
    {
        using P = Gameplay::ERenderParticipation;
        const bool Cast = (Candidate.VisibilityMask & Landscape) == 0;
        Candidate.Intent.Set(P::CastShadow, Cast);
        Candidate.Intent.Set(P::MainView, !Cast);
        Candidate.Intent.Set(P::Capture, !Cast);
        Candidate.Intent.Set(P::ReceiveShadow, !Cast);
    }
    Check({IntentScene, Rows, Landscape}, 0, 0, 0, 0, 1);
    Check({IntentScene, Rows, Instances}, 24, 12, 36, 6, 1);
    // Instance 1 inherits Override, instance 2 replaces it with Left.
    Rows[2].Blend = ESurfaceBlend::Translucent;
    Check({*All, Rows, Instances}, 18, 12, 30, 5, 1);
    Rows[2].Blend = ESurfaceBlend::Opaque;
    // Standalone shadows cannot evaluate instance coverage. A different
    // programmable caster must still import a usable table in both paths.
    {
        auto Mixed = Rows;
        for (auto& Row : Mixed) Row.Program.Silhouette = {"offset.y = uv0.x * .01;", {}, .01f};
        const auto Expected = CollectSilhouettes(Mixed);
        auto& Word = Mixed[2]; // Override is used by Dynamic and Instances, not Static.
        Word.Blend = ESurfaceBlend::Masked;
        Word.Program.Silhouette = {{}, "alpha *= float(GetInstanceWord() & 1u);", 0.f};
        EXPECT(Word.Program.Silhouette.IsValid() && CollectSilhouettes(Mixed).Inputs().InstanceWord);
        Reject({*All, Mixed, Instances});
        EXPECT(Error.find("GetInstanceWord") != std::string::npos);
        Check({*All, Mixed, Static}, 12, 6, 18, 3, 1, false, &Expected);
        auto NonCaster = *All;
        for (auto& Candidate : NonCaster.Candidates)
            if (Candidate.VisibilityMask & Dynamic)
                Candidate.Intent.Set(Gameplay::ERenderParticipation::CastShadow, false);
        Check({NonCaster, Mixed, Static | Dynamic}, 12, 6, 18, 3, 1, false, &Expected);
        Word.Blend = ESurfaceBlend::Translucent;
        Check({*All, Mixed, Instances}, 18, 12, 30, 5, 1, false, &Expected);
        Word.Blend = ESurfaceBlend::Opaque;
        Word.Program.Silhouette = Mixed[0].Program.Silhouette;
        Word.Program.Body = "surf.BaseColor = unpackUnorm4x8(GetInstanceWord()).rgb;";
        Check({*All, Mixed, Instances}, 24, 12, 36, 6, 1);
    }
    const auto Grid = BuildScene(EScene::Grid);
    Check({*Grid, Rows, Instances}, GridSize*12, GridSize*6, GridSize*18, GridSize*3, 64);
    // One bounded WPO across every supported caster factory and across
    // the entire grid. Equal programs should preserve static range merging.
    for (auto& Row : Rows) Row.Program.Silhouette = {"offset.y = sin(time + uv0.x);", {}, .25f};
    Check(Source, 108, 60, 156, 26, 1, true);
    Check({*Grid, Rows, Instances}, GridSize*12, GridSize*6, GridSize*18, GridSize*3, 64, true);
    // Sharing UV0 and world-space inputs cannot freeze a program's
    // time dependency, or suppress changes to a live material parameter.
    {
        FVirtualCasterHistory History;
        const auto Publish = [&](const FScene& Packet, bool Animated)
        {
            auto C = CreateVirtualCasters(RHI,{Packet,Rows,Instances},Error,{},1,&History);
            EXPECT(C && Error.empty());
            FRDGBuilder Draft(RDG);
            VirtualShadow::FPageGeometry Pages{};
            EXPECT(C->Import(Draft.View(), Pages));
            EXPECT(Pages.ClusterCount == 6 && Pages.IndexCount == 36 && Pages.Silhouettes);
            EXPECT(Pages.TimeInvariant == !Animated && Pages.AnimatedBounds.empty() == !Animated);
            return C->CacheRevision();
        };
        const auto Time = Publish(*All,true);
        EXPECT(Publish(*All,true) == Time);
        for (auto& Row : Rows)
        {
            Row.Program.Silhouette.WorldPositionOffset = "offset.y=GetValue(0).z+uv0.x*0.01;";
            Row.Values.resize(1);
        }
        const auto Fixed = Publish(*All,false);
        EXPECT(Fixed != Time && Publish(*All,false) == Fixed);
        for (auto& Row : Rows) Row.Values[0][2] = .1f;
        const auto Value = Publish(*All,false);
        EXPECT(Value != Fixed);
        auto Moved = *All;
        for (const auto& Candidate : All->Candidates)
            if (Candidate.VisibilityMask & Instances)
            {
                Moved.Objects[Candidate.Draw.ObjectIndex].World[12] += 1.f;
                break;
            }
        const auto NewPose = Publish(Moved,false);
        EXPECT(NewPose != Value && Publish(Moved,false) == NewPose);
        Moved.Indices.front() = All->Indices.front();
        EXPECT(Publish(Moved,false) == NewPose);
        for (auto& Row : Rows) Row.Values.clear();
    }
    // Static WPO keeps the program and its packed channels, but neither
    // elapsed time nor an unrelated temporal view invalidates these pages.
    for (std::size_t I=0; I<Rows.size(); ++I)
    {
        Rows[I].Program.Silhouette = {"offset.y=GetValue(5).z+GetUV(37).x*GetData(6).y*GetColor(12).x;", {}, .25f};
        Rows[I].Values.resize(6);
        Rows[I].Values[5][2] = .03f * static_cast<float>(I);
    }
    Check(Source, 108, 60, 156, 26, 1);
    EXPECT(Device.GetCounters().BlockingUploads == Before.BlockingUploads
           && Device.GetCounters().Readbacks == Before.Readbacks);
}
