// Copyright (c) 2026 Maho Engine contributors.
// Included by GPUDrivenTests.cpp in its test namespace, after FRun.
#pragma once

namespace VariationTest
{
// Each cell has two separately bound sections. Its edges are on integer
// pixel boundaries, away from sample centers. Mirror Y to make the analytic
// reference independent of the readback origin. No GPU data builds the oracle.
struct FCards
{
    static_assert(Side == 128);
    std::vector<FMeshInstance> Items;
    std::vector<FPixel> Expected = std::vector<FPixel>(Side * Side, Clear);

    void Add(int X, int Y, int HalfW, int HalfH, double Z, unsigned A, unsigned B,
             unsigned Mask, unsigned Generation = 1)
    {
        constexpr std::array Palette{Red, Green, Blue, Yellow, Cyan};
        EXPECT(A < Materials.size() && B < Materials.size());
        auto& Item = Items.emplace_back();
        Item.Identity = {static_cast<unsigned>(Items.size()), Generation};
        Item.VisibilityMask = Mask;
        Item.LocalTransform.Position = {X / 64. - 1., Y / 64. - 1., Z};
        Item.LocalTransform.Scale = {float(HalfW) / (64.f * .36f), float(HalfH) / (64.f * .4f), 1.f};
        EXPECT(Item.OverrideMaterials.SetMaterial(0, Materials[A]));
        EXPECT(Item.OverrideMaterials.SetMaterial(1, Materials[B]));
        // Only the final near facade overlaps other cells.
        for (int J = std::max(0, Y-HalfH); J < std::min(int(Side), Y+HalfH); ++J)
            for (int I = std::max(0, X-HalfW); I < std::min(int(Side), X+HalfW); ++I)
                Expected[unsigned(J)*Side+unsigned(I)] = Palette[I < X ? A : B];
    }
};

using FPacket = std::shared_ptr<const FScene>;

struct FWorld
{
    FTestSceneStream Stream;
    std::unique_ptr<GPUDriven::IBackend> Backend = CreateBackend();
    FMeshAssetMeta Meta{};
    std::array<FStaticMeshLodPayload,1> Levels{MakeMesh<FStaticMeshLodPayload>(true)};
    std::uint64_t Revision = 0;
    FRenderProxy Proxy{};
    FRenderSceneSnapshot Snapshot;

    FWorld()
    {
        EXPECT(Backend && Stream.Scene);
        Meta.BoundsMin[0] = -.36f;
        Meta.BoundsMin[1] = -.4f;
        Meta.BoundsMax[0] = .36f;
        Meta.BoundsMax[1] = .4f;
        Meta.BoundingRadius = .54f;
        Meta.MaterialSlots = {{"Left", Left}, {"Right", Right}};
        Meta.Lods = {{0, 8, 12, 0, 1.f, {{0, 6, 0}, {6, 6, 1}}}};
        Proxy.Object = 47;
        Proxy.RelativeWorldAabb = {{-1.5f,-1.5f,0.f},{1.5f,1.5f,1.f}};
        Proxy.VisibilityMask = Instances | Foliage | Dynamic;
    }

    void Publish(const FCards& Cards, bool Trees = false)
    {
        const auto Set = [&](auto Group)
        {
            Group.Mesh = Mesh;
            Group.Instances = {InstanceStreamId, 0, static_cast<unsigned>(Cards.Items.size()), ++Revision};
            Proxy.Payload = Group;
        };
        if (Trees) Set(FFoliageProxy{});
        else Set(FInstancedStaticMeshProxy{});
        Snapshot = Stream.Publish({&Proxy, 1});
    }

    FPacket Build(const FCards& Cards) const
    {
        const FMeshInstanceStreamView Data{InstanceStreamId, Revision, Cards.Items};
        const FMeshSource Source{Mesh, 0, &Meta, Levels, {}};
        std::string Error;
        auto Packet = Backend->Build({Snapshot, {&Source,1}, {&Data,1}, {}, {}, Materials}, Error);
        if (!Packet) std::fprintf(stderr, "Variations scene build failed %s\n", Error.c_str());
        EXPECT(Packet && Packet->Batches.size() == 1 && Packet->Objects.size() == Cards.Items.size());
        EXPECT(Packet->Candidates.size() == 2 * Cards.Items.size());
        return Packet;
    }

    FPacket Move(const FCards& Cards, const FPacket& Before) const
    {
        std::vector<FMeshInstanceTransformChange> Changes;
        for (const auto& Item : Cards.Items)
            Changes.push_back({Proxy.Key(), Item.Identity, Item.LocalTransform});
        std::string Error;
        auto Packet = Backend->UpdateTransforms(*Before, Snapshot, Changes, Error);
        if (!Packet) std::fprintf(stderr, "Variations instance update failed %s\n", Error.c_str());
        EXPECT(Packet && Packet->SharesRigidLayout(*Before));
        return Packet;
    }
};

struct FChecks
{
    FRun& Run;
    unsigned Graphs = 0;
    unsigned Pairs = 0;

    void Draw(const char* Case, unsigned Mask, unsigned Draws, const std::vector<FPixel>& Expected,
              float Offset = 0.f)
    {
        Run.Draw(Mask, {Draws}, 1.f, Offset);
        ++Graphs;
        EXPECT(Expected.size() == Side*Side && Run.Pixels.size() == Expected.size()*sizeof(FPixel));
        for (unsigned I = 0; I < Side*Side; ++I)
        {
            const auto* Bytes = Run.Pixels.data() + I*sizeof(FPixel);
            if (std::memcmp(Bytes, Expected[I].data(), sizeof(FPixel)) == 0) continue;
            std::fprintf(stderr, "Variations %s graph=%u pixel=(%u,%u) got=%u,%u,%u,%u expected=%u,%u,%u,%u\n",
                Case, Graphs, I%Side, I/Side, std::to_integer<unsigned>(Bytes[0]),
                std::to_integer<unsigned>(Bytes[1]), std::to_integer<unsigned>(Bytes[2]),
                std::to_integer<unsigned>(Bytes[3]), unsigned(Expected[I][0]), unsigned(Expected[I][1]),
                unsigned(Expected[I][2]), unsigned(Expected[I][3]));
            throw std::runtime_error("GPUDriven variations RGBA mismatch");
        }
    }
};

void Grove(FChecks& C, FVisibility& Compact)
{
    FWorld World;
    FCards Trees;
    std::array<bool,25> Seen{};
    for (int Y = 0; Y < 32; ++Y)
    {
        const unsigned Row = unsigned(std::min(Y, 31-Y));
        for (int X = 0; X < 32; ++X)
        {
            const auto A = unsigned(X)%5, B = Row%5;
            Seen[A*5+B] = true;
            Trees.Add(2+4*X, 2+4*Y, 1+(X&1), 1+int(Row&1), .5, A, B, Foliage);
        }
    }
    EXPECT(std::ranges::all_of(Seen, [](bool V){ return V; }));
    World.Publish(Trees, true);
    auto& View = C.Run.View;
    View = {};
    View.Scene = World.Build(Trees);
    C.Draw("foliage-direct", Foliage, 2048, Trees.Expected);
    const auto Direct = C.Run.Pixels;
    FVisibility Tiled{};
    View.Visibility = &Tiled;
    C.Draw("foliage-tiles", Foliage, 2048, Trees.Expected);
    EXPECT(Direct == C.Run.Pixels);
    View.Visibility = &Compact;
    C.Draw("foliage-compact", Foliage, 2048, Trees.Expected);
    EXPECT(Direct == C.Run.Pixels);
    C.Draw("foliage-cut", Foliage, 0, std::vector<FPixel>(Side*Side, Clear), 3.f);
    C.Draw("foliage-return", Foliage, 2048, Trees.Expected);
    EXPECT(Direct == C.Run.Pixels);
    View = {};
    std::printf("GPUDriven Variations foliage_cards=%zu material_slots=%zu pairs=%zu sections=2048 "
                "direct_tile_compact_equal=1 cut_return_equal=1\n", Trees.Items.size(), Materials.size(), Seen.size());
}

void City(FChecks& C, FVisibility& Compact)
{
    FWorld World;
    FCards Blocks;
    for (int Y = 0; Y < 8; ++Y)
        for (int X = 0; X < 12; ++X)
            Blocks.Add(20+8*X, 36+8*Y, 2, 1+X%3, .25, 1, unsigned(X)%5, Instances);
    const auto Skyline = Blocks.Expected;
    // A single near facade covers all 96 buildings. Removing it must
    // expose all 192 sections during the same graph's HZB retest.
    Blocks.Add(64, 64, 80, 80, .8, 2, 3, Dynamic);
    World.Publish(Blocks);
    auto& View = C.Run.View;
    View = {};
    View.Visibility = &Compact;
    View.Scene = World.Build(Blocks);
    C.Draw("city-open", Instances, 192, Skyline);
    const auto Open = C.Run.Pixels;
    constexpr FRHIExtent2D Extent{Side, Side};
    auto& Device = C.Run.Assets.Device;
    const auto Desc = FOcclusion::Describe(Extent);
    struct FImages
    {
        IRHI& Device;
        std::array<FRHITextureHandle,2> Handles{};
        ~FImages() { for (auto H : Handles) if (H.IsValid()) Device.DestroyTexture(H); }
    } Images{Device};
    for (auto& H : Images.Handles)
    {
        H = Device.CreateTexture(Desc);
        EXPECT(H.IsValid());
    }
    FOcclusion History{};
    View.Occlusion = &History;
    auto& Probe = *C.Run.Assets.Probe;
    EXPECT(History.Prepare(Images.Handles, Extent, 47) && !History.Previous().IsValid());
    C.Draw("city-enter", Instances | Dynamic, 194, Blocks.Expected);
    EXPECT(!Probe.HasLate && History.GetCommittedGraphId());
    EXPECT(History.Prepare(Images.Handles, Extent, 47) && History.Previous().IsValid());
    C.Draw("city-occluded", Instances | Dynamic, 2, Blocks.Expected);
    EXPECT(Probe.HasLate && Probe.Late == FCounts{});
    EXPECT(History.Prepare(Images.Handles, Extent, 47));
    C.Draw("city-reveal", Instances, 0, Skyline);
    EXPECT(Probe.HasLate && Probe.Late[0] == 192 && Open == C.Run.Pixels);
    EXPECT(History.Prepare(Images.Handles, Extent, 47, true) && !History.Previous().IsValid());
    C.Draw("city-reset", Instances, 192, Skyline);
    EXPECT(!Probe.HasLate && Open == C.Run.Pixels);
    View = {};
    std::printf("GPUDriven Variations city_blocks=96 initial_draws=194 occluded_draws=2 "
                "revealed_late_draws=192 reset_draws=192 reveal_equal=1\n");
}

void Crowd(FChecks& C, FVisibility& Compact)
{
    FWorld World;
    auto Spatial = GetSpatialAccelService();
    EXPECT(Spatial);
    const auto Initial = Spatial->GetIndexCount();
    // Refit while cardinality is unchanged. A changed layout is a true
    // rebuild, followed by a new epoch of stable instance identities.
    constexpr std::array Rows{8,8,8,8,8,8,6,10,8,8};
    FPacket Last;
    std::shared_ptr<const FHierarchy> Prior;
    auto& View = C.Run.View;
    View = {};
    View.Visibility = &Compact;
    unsigned Moves = 0, Epoch = 0;
    std::vector<std::byte> LastImage;
    for (unsigned Frame = 0; Frame < Rows.size(); ++Frame)
    {
        const int Count = Rows[Frame];
        const bool Update = Frame && Rows[Frame-1] == Count;
        if (!Update) ++Epoch;
        FCards People;
        for (int Y = 0; Y < Count; ++Y)
        {
            const int Row = std::min(Y, Count-1-Y);
            for (int X = 0; X < 16; ++X)
            {
                const int Step = ((unsigned(X+Row)+Frame)&1) ? 1 : -1;
                People.Add(4+8*X+Step, 64+8*Y-4*(Count-1), 2, 3,
                           .5, unsigned(X)%5, unsigned(Row+1)%5, Instances, Epoch);
            }
        }
        World.Publish(People);
        const auto Draws = static_cast<unsigned>(2*People.Items.size());
        Last = Update ? World.Move(People, Last) : World.Build(People);
        if (Update) Moves += static_cast<unsigned>(People.Items.size());
        Prior = BuildHierarchy(Last, *Spatial, Prior);
        EXPECT(Prior);
        View.Scene = Last;
        View.Hierarchy = Prior;
        View.Residency.bDeviceHierarchyTables = true;
        C.Draw("crowd-live", Instances, Draws, People.Expected);
        EXPECT(Frame == 0 || LastImage != C.Run.Pixels);
        LastImage = C.Run.Pixels;
        // Re-import the same source snapshot and partition independently.
        // Neither the live packet nor its previous tree is used as input.
        View.Scene = World.Build(People);
        View.Hierarchy = BuildHierarchy(View.Scene, *Spatial);
        View.Residency.bDeviceHierarchyTables = false;
        EXPECT(View.Hierarchy);
        C.Draw("crowd-reference", Instances, Draws, People.Expected);
        EXPECT(LastImage == C.Run.Pixels);
        ++C.Pairs;
    }
    EXPECT(Spatial->GetIndexCount() == Initial && Epoch == 4 && Moves == 768);
    View = {};
    std::printf("GPUDriven Variations crowd_frames=%zu transform_updates=%u "
                "layout_changes=%u instances_min=96 instances_max=160 rebuild_matches=%u\n",
                Rows.size(), Moves, Epoch-1, C.Pairs);
}
} // namespace VariationTest

void TestGPUDrivenVariations(FRun& Run)
{
    EXPECT(Run.Assets.Probe);
    const auto Saved = Run.View;
    FVisibility Compact{};
    Compact.bShadeBinning = true;
    VariationTest::FChecks Checks{Run};
    try
    {
        VariationTest::Grove(Checks, Compact);
        VariationTest::City(Checks, Compact);
        VariationTest::Crowd(Checks, Compact);
    }
    catch (...)
    {
        Run.View = Saved;
        throw;
    }
    Run.View = Saved;
    EXPECT(Checks.Graphs == 30 && Checks.Pairs == 10);
    EXPECT(Run.Assets.Device.GetCounters().ValidationErrors == 0);
    std::printf("GPUDriven Variations graphs=%u rgba_pixels_checked=%u rebuild_pairs=%u validation_errors=0\n",
                Checks.Graphs, Checks.Graphs*Side*Side, Checks.Pairs);
}
