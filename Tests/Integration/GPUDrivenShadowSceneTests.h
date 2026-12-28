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
                           unsigned Total, unsigned Clusters, unsigned Repeat, bool ReadsTime = false)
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
        const auto Programs = CollectSilhouettes(SourceData.Surfaces);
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
    const auto Grid = BuildScene(EScene::Grid);
    Check({*Grid, Rows, Instances}, GridSize*12, GridSize*6, GridSize*18, GridSize*3, 64);
    // One bounded WPO across every supported caster factory and across
    // the entire grid. Equal programs should preserve static range merging.
    for (auto& Row : Rows) Row.Program.Silhouette = {"offset.y = sin(time + uv0.x);", {}, .25f};
    Check(Source, 108, 60, 156, 26, 1, true);
    Check({*Grid, Rows, Instances}, GridSize*12, GridSize*6, GridSize*18, GridSize*3, 64, true);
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
