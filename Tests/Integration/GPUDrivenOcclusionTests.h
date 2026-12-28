// Copyright (c) 2026 Maho Engine contributors.
#pragma once

void TestHierarchyRefit(FRun& Run, ISpatialAccelService& Spatial)
{
    // A same-count edit must work even while the provider refuses new
    // indices. A count change must call the provider and honor rejection.
    struct FIndexProbe final : ISpatialAccelService
    {
        explicit FIndexProbe(ISpatialAccelService& InService) : Service(InService) {}
        ISpatialAccelService& Service;
        unsigned Attempts = 0, Releases = 0;
        bool Refuse = false;
        ISpatialIndex* CreateIndex(const FSpatialIndexDesc& Description) override
        {
            ++Attempts;
            return Refuse ? nullptr : Service.CreateIndex(Description);
        }
        bool DestroyIndex(ISpatialIndex* Index) override
        {
            ++Releases;
            return Service.DestroyIndex(Index);
        }
        std::size_t GetIndexCount() const noexcept override { return Service.GetIndexCount(); }
    } Provider(Spatial);
    auto& View = Run.View;
    const auto Original = View.Scene;
    const auto Initial = Provider.GetIndexCount();
    using FTimer = std::chrono::steady_clock;
    const auto Start = FTimer::now();
    const auto OriginalTree = BuildHierarchy(Original, Provider);
    const auto BuildUs = std::chrono::duration<double, std::micro>(FTimer::now() - Start).count();
    EXPECT(OriginalTree && Provider.Attempts == 1 && Provider.Releases == 1 && Provider.GetIndexCount() == Initial);
    Provider.Refuse = true;
    EXPECT(BuildHierarchy(Original, Provider, OriginalTree) == OriginalTree);

    auto Sparse = std::make_shared<FScene>(*Original);
    Sparse->Objects.front().World[12] += 3.f;
    for (auto& C : Sparse->Candidates)
        if (C.Draw.ObjectIndex == 0) C.Center[0] += 3.f;
    const auto SparseTree = BuildHierarchy(Sparse, Provider, OriginalTree);
    EXPECT(SparseTree && SparseTree != OriginalTree);
    // Only the displaced object lies in this camera. Reusing stale ancestors
    // would reject both of its visible sections before the section cull.
    View.Scene = Sparse;
    View.Hierarchy = SparseTree;
    Run.Draw(Instances, {2}, 1, -3);

    auto Dense = std::make_shared<FScene>(*Original);
    for (auto& Item : Dense->Objects) Item.World[12] += 3.f;
    for (auto& C : Dense->Candidates) C.Center[0] += 3.f;
    const auto DenseTree = BuildHierarchy(Dense, Provider, SparseTree);
    EXPECT(DenseTree);
    auto Recolored = std::make_shared<FScene>(*Dense);
    for (auto& C : Recolored->Candidates)
        C.Draw.MaterialIndex = (C.Draw.MaterialIndex + 1) % static_cast<unsigned>(GridColors.size());
    const auto RecoloredTree = BuildHierarchy(Recolored, Provider, DenseTree);
    EXPECT(RecoloredTree && RecoloredTree != DenseTree);
    View.Scene = Recolored;
    View.Hierarchy = RecoloredTree;
    Run.Draw(Instances, {2 * GridSize}, 1, -3);
    Run.CheckGrid(0, 1);

    // A late failure, after earlier rows have moved, may not alter either
    // published tree. Negative extents must not be made positive implicitly.
    auto Bad = std::make_shared<FScene>(*Original);
    Bad->Candidates.back().HalfSize[0] = -1.f;
    EXPECT(!BuildHierarchy(Bad, Provider, DenseTree));
    Bad->Candidates.back().HalfSize[0] = std::numeric_limits<float>::infinity();
    EXPECT(!BuildHierarchy(Bad, Provider, DenseTree));
    View.Scene = Dense;
    View.Hierarchy = DenseTree;
    Run.Draw(Instances, {2 * GridSize}, 1, -3);
    Run.CheckGrid(0);

    // Timed calls exclude scene construction and GPU submission.
    constexpr unsigned Rounds = 32;
    const auto Measure = [&](const auto& A, const auto& BScene, auto Prior)
    {
        const auto Begin = FTimer::now();
        for (unsigned I = 0; I < Rounds; ++I)
        {
            Prior = BuildHierarchy((I & 1) ? A : BScene, Provider, Prior);
            EXPECT(Prior);
        }
        return std::chrono::duration<double, std::micro>(FTimer::now() - Begin).count() / Rounds;
    };
    const double SparseUs = Measure(Original, Sparse, OriginalTree);
    const double DenseUs = Measure(Original, Dense, OriginalTree);
    const double MaterialUs = Measure(Dense, Recolored, DenseTree);
    EXPECT(Provider.Attempts == 1 && Provider.Releases == 1 && Provider.GetIndexCount() == Initial);
    std::printf("GPUDriven TLAS rows=%zu build_us=%.2f rounds=%u sparse_us=%.2f dense_us=%.2f "
                "material_only_us=%.2f refit_index_creations=0\n",
                Original->Candidates.size(), BuildUs, Rounds, SparseUs, DenseUs, MaterialUs);

    // A different row count must repartition once. Test the one-leaf limit.
    auto Single = std::make_shared<FScene>(*Original);
    Single->Candidates.resize(1);
    Single->Batches.front().Count = 1;
    EXPECT(!BuildHierarchy(Single, Provider, DenseTree) && Provider.Attempts == 2);
    Provider.Refuse = false;
    const auto LeafTree = BuildHierarchy(Single, Provider, DenseTree);
    EXPECT(LeafTree && Provider.Attempts == 3 && Provider.Releases == 2);
    auto LeafMoved = std::make_shared<FScene>(*Single);
    LeafMoved->Candidates[0].Center[0] += 3.f;
    LeafMoved->Objects[0].World[12] += 3.f;
    View.Scene = LeafMoved;
    View.Hierarchy = BuildHierarchy(LeafMoved, Provider, LeafTree);
    EXPECT(View.Hierarchy && Provider.Attempts == 3 && Provider.GetIndexCount() == Initial);
    Run.Draw(Instances, {1}, 1, -3);

    // Submit the baseline again after every edit and the failed repartition.
    View.Scene = Original;
    View.Hierarchy = OriginalTree;
    Run.Draw(Instances, {2 * GridSize});
    Run.CheckGrid(0);
}

void TestOcclusion(FRun& Run, const FHZBFeature& HZBPass)
{
    const auto Saved = Run.View;
    auto Spatial = GetSpatialAccelService();
    EXPECT(Spatial);
    const auto Initial = Spatial->GetIndexCount();
    auto Scene = std::make_shared<FScene>(*BuildScene(EScene::All));
    for (auto& C : Scene->Candidates)
    {
        if (C.VisibilityMask != Dynamic) continue;
        auto& Object = Scene->Objects[C.Draw.ObjectIndex];
        Object.World[0] = Object.World[5] = 4;
        Object.World[14] = .8f;
        C.Center[2] = .8f;
        C.HalfSize[0] = 1.44f;
        C.HalfSize[1] = 1.6f;
    }
    auto Hierarchy = BuildHierarchy(Scene, *Spatial);
    EXPECT(Hierarchy && Spatial->GetIndexCount() == Initial);
    auto& Device = Run.Assets.Device;
    const auto Desc = FOcclusion::Describe({Side,Side});
    EXPECT(Desc.Width == Side / 2 && Desc.MipLevels == 7);
    const auto Odd = FOcclusion::Describe({257,39});
    EXPECT(Odd.Width == 256 && Odd.Height == 32 && Odd.MipLevels == 9);
    constexpr FRHIExtent2D Grid{Side, Side};
    const auto PyramidBytes = FOcclusion::RequiredBytes(Grid);
    EXPECT(PyramidBytes == 5461 * 4);
    EXPECT(FOcclusion::RequiredBytes({1,1}) == 4);
    EXPECT(FOcclusion::RequiredBytes({257,39}) == 10927 * 4);
    EXPECT(!FOcclusion::RequiredBytes({0,1}));
    EXPECT(!FOcclusion::RequiredBytes({UINT32_MAX,UINT32_MAX}));
    struct FImages
    {
        IRHI& RHI;
        FRHITextureHandle A{}, B{};
        ~FImages()
        {
            if (A.IsValid()) RHI.DestroyTexture(A);
            if (B.IsValid()) RHI.DestroyTexture(B);
        }
    } Images{Device};
    Images.A = Device.CreateTexture(Desc);
    Images.B = Device.CreateTexture(Desc);
    EXPECT(Images.A.IsValid() && Images.B.IsValid());
    auto& View = Run.View;
    auto& Probe = *Run.Assets.Probe;
    View.Scene = Scene;
    View.Hierarchy = Hierarchy;
    FOcclusion H{};
    View.Occlusion = &H;
    const std::array Pyramids{Images.A, Images.B};
    {
        // Even equal graph-local handle indices cannot identify the writer.
        auto& RDG = *Run.Assets.Renderer.GetRDG();
        FRDGBuilder First(RDG), Second(RDG);
        FRDGTextureHandle Target{}, Prior{};
        EXPECT(H.Prepare(Pyramids, Grid, 1) && H.Import(First.View(), Grid, Target, Prior));
        EXPECT(H.Poll() == ERDGSubmitStatus::Pending && !H.Prepare(Pyramids, Grid, 1));
        EXPECT(!H.Import(Second.View(), Grid, Target, Prior));
        EXPECT(!H.MarkRecorded(Second.View(), {}, Target));
        First.Abort();
        EXPECT(H.Poll() == ERDGSubmitStatus::Invalid && !H.GetCommittedGraphId());
    }

    // Keep an object occluded, then remove the occluder. The previously
    // hidden object must reappear in the very same submission.
    FVisibility Raster{};
    FRenderAllocation Limit{.Feature = &HZBPass, .WorkItems = 0, .Bytes = PyramidBytes};
    const auto SavedBudget = Run.Budget;
    Run.Budget = {.Allocations = {&Limit, 1}};
    for (unsigned Mode : {0u, 1u})
    {
        View.Visibility = Mode ? &Raster : nullptr;
        H.Reset();
        EXPECT(H.Prepare(Pyramids, Grid, 7) && !H.Previous().IsValid());
        Run.Draw(Dynamic | Static, {4});
        const auto Accepted = H.GetCommittedGraphId();
        EXPECT(Accepted && H.Poll() == ERDGSubmitStatus::Accepted);
        EXPECT(!Probe.HasLate);
        EXPECT(Limit.Usage.OverTarget && Limit.Usage.Bytes == PyramidBytes
            && Limit.Usage.Charged == PyramidBytes / 4 && !Limit.Usage.Rejected);
        Run.Pixel(-.18f, Blue);
        // The padded pyramid shape alone cannot identify its depth grid.
        EXPECT(FOcclusion::Describe({Side-1,Side}).Width == Desc.Width);
        EXPECT(H.Prepare(Pyramids, {Side-1,Side}, 7) && !H.Previous().IsValid());
        EXPECT(H.Prepare(Pyramids, Grid, 7, true) && !H.Previous().IsValid() && H.Current() == Images.B);
        EXPECT(!H.Prepare({Images.A, Images.A}, Grid, 7) && !H.Current().IsValid());
        EXPECT(H.Prepare(Pyramids, Grid, 7));
        const auto Mismatched = Run.Tasks.Frame() + 1;
        EXPECT(Run.Tasks.Advance(Mismatched).Frame == Mismatched);
        EXPECT(!Run.Assets.Renderer.RenderFrame(Run.Tasks, {.RenderExtent = {Side-1, Side},
            .UserFrameData = &View, .Budget = Run.Budget}));
        EXPECT(!Limit.Usage.GraphId && Run.Assets.Renderer.GetLastError().find("Geometry.GPUResident") != std::string_view::npos);
        EXPECT(H.Prepare(Pyramids, Grid, 8));
        EXPECT(!H.Previous().IsValid() && H.Current() == Images.B);
        Limit.Bytes = PyramidBytes - 1;
        const auto Frame = Run.Tasks.Frame() + 1;
        EXPECT(Run.Tasks.Advance(Frame).Frame == Frame);
        EXPECT(!Run.Assets.Renderer.RenderFrame(Run.Tasks, {.UserFrameData = &View, .Budget = Run.Budget}));
        EXPECT(Limit.Usage.Rejected && !Limit.Usage.Charged);
        // Retry the old source after rejection. The first pyramid remains
        // usable and the budget must not count that input a second time.
        Limit.Bytes = PyramidBytes;
        EXPECT(H.Prepare({Images.B, Images.A}, Grid, 7));
        EXPECT(H.GetCommittedGraphId() == Accepted && H.Previous() == Images.A && H.Current() == Images.B);
        Run.Draw(Dynamic | Static, {2});
        EXPECT(!Limit.Usage.Rejected && Limit.Usage.Bytes == PyramidBytes);
        EXPECT(Probe.HasLate && Probe.Late == FCounts{});
        Run.Pixel(-.18f, Blue);
        EXPECT(H.Prepare(Pyramids, Grid, 7));
        EXPECT(H.GetCommittedGraphId() != Accepted && H.Previous() == Images.B && H.Current() == Images.A);
        Run.Draw(Static, {});
        EXPECT(Probe.HasLate && Probe.Late[0] == 2);
        Run.Pixel(-.18f, Red);
        Run.Pixel(.18f, Green);
        Run.Pixel(.9f, Clear);
    }
    Run.Budget = SavedBudget;

    // The projected static quad touches the two central 32-pixel tiles
    // on each axis. The tighter mip fits exactly inside the occluder.
    // A 64-pixel footprint would include clear pixels and miss this cull.
    auto Middle = std::make_shared<FScene>(*Scene);
    for (auto& C : Middle->Candidates)
    {
        if (C.VisibilityMask != Dynamic) continue;
        auto& M = Middle->Objects[C.Draw.ObjectIndex].World;
        M[0] = M[5] = 1.6f;
        C.HalfSize[0] = .36f * M[0];
        C.HalfSize[1] = .4f * M[5];
    }
    View.Hierarchy = {};
    View.Scene = Middle;
    View.Visibility = nullptr;
    EXPECT(H.Prepare(Pyramids, Grid, 1));
    Run.Draw(Dynamic | Static, {4});
    EXPECT(H.Prepare(Pyramids, Grid, 1));
    Run.Draw(Dynamic | Static, {2});
    EXPECT(Probe.HasLate && Probe.Late == FCounts{});
    Run.Pixel(-.18f, Blue);
    Run.Pixel(-.9f, Clear);

    // Shift the rear quad so it spans THREE tiles. The two front sections
    // cover the corners but leave a gap across the middle tile. Four taps
    // on the finer mip would miss the gap and wrongly discard the rear quad.
    auto Gap = std::make_shared<FScene>(*Scene);
    unsigned Front = 0;
    for (auto& C : Gap->Candidates)
    {
        if (C.VisibilityMask == Static)
        {
            C.Center[0] = Gap->Objects[C.Draw.ObjectIndex].World[12] = .2f;
        }
        if (C.VisibilityMask == Dynamic && C.HalfSize[3] == std::numeric_limits<float>::max() && ++Front == 2)
        {
            auto Moved = Gap->Objects[C.Draw.ObjectIndex];
            C.Center[0] = Moved.World[12] = .5f;
            C.Draw.ObjectIndex = static_cast<std::uint32_t>(Gap->Objects.size());
            Gap->Objects.push_back(Moved);
        }
    }
    EXPECT(Front == 2);
    View.Scene = Gap;
    EXPECT(H.Prepare(Pyramids, Grid, 2));
    Run.Draw(Dynamic | Static, {4});
    Run.Pixel(.25f, Green);
    EXPECT(H.Prepare(Pyramids, Grid, 2));
    Run.Draw(Dynamic | Static, {4});
    EXPECT(Probe.HasLate && Probe.Late == FCounts{});
    Run.Pixel(.25f, Green);

    View = Saved;
    View.Scene = BuildScene(EScene::Grid);
    View.Heights = {};
    TestHierarchyRefit(Run, *Spatial);
    EXPECT(Spatial->GetIndexCount() == Initial);
    Run.Draw(Instances, {GridSize}, 1, -1);
    Run.CheckGrid(-1);
    Run.Draw(Instances, {}, 1, 3);
    EXPECT(Device.GetCounters().ValidationErrors == 0);
    View = Saved;
}
