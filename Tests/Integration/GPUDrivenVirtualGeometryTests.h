// Copyright (c) 2026 Maho Engine contributors.
// Included inside the GPUDriven integration host after FRun.
#pragma once

void TestNanoMeshPositionGrid(const FScene& Source, std::uint32_t Anchor)
{
    // The shared vertex is exactly half a step at precision 10. The small
    // page alone would use 11 bits of fractional precision. A local grid
    // would therefore produce two distinct coordinates on the common edge.
    FNanoMeshAsset Patch;
    Patch.Positions = {{1.f / 2048.f, 0, 0}, {.4f, -.4f, 0}, {.4f, .4f, 0}, {1600.f, .4f, 0}};
    Patch.Indices = {0, 1, 2, 0, 2, 3};
    Patch.TotalBounds = {{800, 0, 0}, 801};
    Patch.RootPageCount = 2;
    Patch.LodCount = 1;
    for (unsigned I = 0; I < 2; ++I)
    {
        auto& C = Patch.Clusters.emplace_back();
        auto& D = Patch.Pages.emplace_back();
        D.PageIndex = D.FirstCluster = C.PageIndex = I;
        D.FirstIndex = C.FirstIndex = 3 * I;
        D.IndexCount = C.IndexCount = 3;
        D.ClusterCount = D.bIsRootPage = 1;
        C.Bounds = I ? Patch.TotalBounds : FNanoBoundingSphere{{}, 1};
    }
    std::vector<std::byte> Wide;
    EXPECT(FNanoMeshCodec::Encode(Patch, Wide));
    FNanoMeshAsset Aligned;
    EXPECT(FNanoMeshCodec::Decode(Wide, Aligned));
    EXPECT(Aligned.Positions.size() == 6 && Aligned.Positions[0] == Aligned.Positions[3]
        && Aligned.Positions[2] == Aligned.Positions[4]);
    EXPECT(Aligned.Positions[0].X == 1.f / 1024.f);

    const FNanoSection Input{Anchor, &Aligned, 0.f, true};
    FScene Output;
    FVirtualTree Tree;
    std::string Error;
    EXPECT(BuildNanoMeshTree(Source, {&Input, 1}, Output, Tree, Error));
    const auto First = Source.Vertices.size();
    const auto Id = Output.VertexDomains.at(First);
    EXPECT(Output.VertexDomains.at(First + 3) == Id);
    FQuantizedPosition A, B;
    const auto& Bounds = Output.QuantizationBounds.at(Id);
    EXPECT(QuantizePosition(Output.Vertices.at(First).Position, Bounds, A));
    EXPECT(QuantizePosition(Output.Vertices.at(First + 3).Position, Bounds, B));
    EXPECT(A.X == B.X && A.Y == B.Y && A.Z == B.Z);
    // Valid file structure alone cannot guarantee GPU representability.
    // A bad sphere union or half-float overflow must fail before publication.
    const auto SavedSphere = Aligned.Clusters[1].Bounds;
    Aligned.Clusters[1].Bounds = Aligned.Clusters[0].Bounds;
    EXPECT(!BuildNanoMeshTree(Source, {&Input, 1}, Output, Tree, Error));
    EXPECT(!Error.empty() && Output.VertexDomains.back() == Id);
    Aligned.Clusters[1].Bounds = SavedSphere;
    const auto SavedUV = Aligned.UV0.front();
    Aligned.UV0.front().X = 65520.f;
    EXPECT(!BuildNanoMeshTree(Source, {&Input, 1}, Output, Tree, Error));
    EXPECT(!Error.empty() && Output.VertexDomains.back() == Id);
    Aligned.UV0.front() = SavedUV;
    const auto SavedNormal = Aligned.Normals.front();
    Aligned.Normals.front() = {1.e-6f, 0, 1};
    auto& Tangents = Aligned.Attributes.emplace_back();
    Tangents.AttributeType = ENanoAttributeType::Tangent;
    Tangents.InterpolationType = ENanoInterpolationType::TangentVec4;
    Tangents.ComponentCount = 4;
    for (std::size_t I = 0; I < Aligned.Positions.size(); ++I)
        Tangents.Data.insert(Tangents.Data.end(), {0.f, 0.f, 1.f, 1.f});
    EXPECT(FNanoMeshCodec::Validate(Aligned));
    EXPECT(!BuildNanoMeshTree(Source, {&Input, 1}, Output, Tree, Error));
    EXPECT(!Error.empty() && Output.VertexDomains.back() == Id);
    Aligned.Attributes.pop_back();
    Aligned.Normals.front() = SavedNormal;
    auto Limit = Source;
    Limit.QuantizationBounds.resize(UINT16_MAX);
    EXPECT(BuildNanoMeshTree(Limit, {&Input, 1}, Output, Tree, Error));
    EXPECT(Output.VertexDomains.back() == UINT16_MAX);
    Limit.QuantizationBounds.emplace_back();
    EXPECT(!BuildNanoMeshTree(Limit, {&Input, 1}, Output, Tree, Error));
    EXPECT(Output.VertexDomains.back() == UINT16_MAX && !Error.empty());

    // Recreate the previous NMC3 layout with a precision-11 block for
    // page zero and a precision-10 block for page one. The two page-zero
    // encodings have identical byte lengths. Copy its original descriptor,
    // local origin and checksum and update the enclosing metadata hash.
    Patch.Positions.back().X = 1.f;
    std::vector<std::byte> Small;
    EXPECT(FNanoMeshCodec::Encode(Patch, Small));
    std::vector<FNanoMeshPageDesc> Table;
    EXPECT(FNanoMeshCodec::DecodePageDirectory(Small, Table));
    const auto& D = Table.front();
    EXPECT(D.FileOffset == Aligned.Pages[0].FileOffset && D.DiskBytes == Aligned.Pages[0].DiskBytes);
    constexpr auto Prefix = FNanoMeshCodec::PrefixBytes;
    std::copy_n(Small.data() + 56, 4, Wide.data() + 56); // Header precision of page zero.
    std::copy_n(Small.data() + Prefix, 64, Wide.data() + Prefix);
    std::copy_n(Small.data() + D.FileOffset, D.DiskBytes, Wide.data() + D.FileOffset);
    const auto Hash = ComputeAssetHash64(Wide.data(), Prefix - 8)
        ^ ComputeAssetHash64(Wide.data() + Prefix, static_cast<std::size_t>(D.FileOffset - Prefix));
    for (unsigned I = 0; I < 8; ++I)
        Wide[Prefix - 8 + I] = static_cast<std::byte>((Hash >> (I * 8)) & 255u);
    FNanoMeshAsset Legacy;
    EXPECT(FNanoMeshCodec::Decode(Wide, Legacy));
    EXPECT(Legacy.Positions[0].X == 1.f / 2048.f && Legacy.Positions[3].X == 1.f / 1024.f);
}

void TestVirtualGeometry(FRun& Run)
{
    auto& Device = Run.Assets.Device;
    const auto DrawChecked = [&](const char* Step, std::uint32_t Mask, FCounts Expected,
                                 float Scale = 1, float Offset = 0)
    {
        try { Run.Draw(Mask, Expected, Scale, Offset); }
        catch (...)
        {
            std::fprintf(stderr, "NanoMesh %s failed, mask=%u expected=%u candidates=%zu\n",
                Step, Mask, Expected[0], Run.View.Scene->Candidates.size());
            throw;
        }
    };
    const auto Source = BuildScene(EScene::All);
    EXPECT(Source->QuantizationBounds.size() == 2 && Source->VertexDomains.size() == Source->Vertices.size());
    const auto SameDomains = [](const FScene& A, const FScene& B)
    {
        return std::ranges::equal(A.QuantizationBounds, B.QuantizationBounds,
            [](const auto& X, const auto& Y) { return X.Min == Y.Min && X.Extent == Y.Extent; });
    };
    std::string Error;
    FVirtualTree Tree;
    EXPECT(BuildVirtualTree(*Source, Tree, Error));
    EXPECT(Tree.Instances.size() == 7 && !Tree.Parents.empty());
    // All sections of the static test mesh are one-sided planar +Z quads.
    for (auto& C : Tree.Clusters)
        if (Source->Candidates[C.Candidate].VisibilityMask == Static) C.Cone = {0, 0, 1, 0};
    std::uint32_t Root = KVirtualRoot;
    for (const auto& Item : Tree.Instances)
    {
        const auto& Node = Tree.Nodes.at(Item.Root);
        const auto Candidate = Tree.Clusters.at(Node.FirstCluster).Candidate;
        if (Source->Candidates.at(Candidate).VisibilityMask == Static) Root = Item.Root;
    }
    EXPECT(Root < Tree.Nodes.size());
    const auto Page = Tree.Nodes[Root].RefinementPage;
    const auto Branch = Tree.Nodes[Root].FirstChild;
    EXPECT(Page < Tree.Parents.size() && Branch < Tree.Nodes.size());
    // Exercise multi-child BFS as well as a three-level parent chain.
    auto Leaf = Tree.Nodes[Branch];
    EXPECT(Leaf.ClusterCount == 2 && Leaf.ChildCount == 0);
    Tree.Nodes[Branch].ClusterCount = 0;
    Tree.Nodes[Branch].FirstChild = static_cast<std::uint32_t>(Tree.Nodes.size());
    Tree.Nodes[Branch].ChildCount = 2;
    Leaf.ClusterCount = 1;
    Tree.Nodes.push_back(Leaf);
    ++Leaf.FirstCluster;
    Tree.Nodes.push_back(Leaf);

    constexpr std::uint64_t FirstRevision = 0x0000000300000001ull;
    FVirtualGeometry Geometry;
    EXPECT(PrepareVirtualGeometry(*Source, Tree, {}, FirstRevision, Geometry, Error));
    const auto Base = Geometry.Scene;
    EXPECT(Base && Base->Candidates.size() < Source->Candidates.size());
    EXPECT(Base->Indices.size() < Source->Indices.size());
    const auto Bytes = Geometry.FeedbackBytes;
    struct FReadback
    {
        IRHI& Device;
        FRHIBufferHandle Buffer;
        ~FReadback()
        {
            if (Buffer.IsValid() && Device.IsInitialized() && Device.GetDeviceFault() == ERHIDeviceFault::None)
                Device.DestroyBuffer(Buffer);
        }
    } Back{Device, Device.CreateBuffer({Bytes, ERHIBufferUsage::TransferDst,
        ERHIMemoryUsage::GpuToCpu, "Nano.Readback"})};
    EXPECT(Back.Buffer.IsValid());

    auto& View = Run.View;
    const auto Saved = View;
    const auto Activate = [&]
    {
        EXPECT(Geometry.FeedbackBytes == Bytes);
        Geometry.FeedbackDestination = Back.Buffer;
        View.Scene = Geometry.Scene;
        View.VirtualGeometry = &Geometry;
        View.Heights = {&Run.Assets.HeightImage, 1};
    };
    Activate();
    std::vector<std::uint32_t> Words(static_cast<std::size_t>(Bytes / sizeof(std::uint32_t)));
    const auto Read = [&]
    {
        // FRun::Draw has already completed the graphics-queue color read.
        EXPECT(Device.ReadbackBuffer(Back.Buffer, std::as_writable_bytes(std::span(Words))));
    };
    DrawChecked("initial pinned root", Static, {1});
    Run.Pixel(-.18f, Yellow);
    Run.Pixel(.18f, Yellow);
    Read();
    std::vector<std::uint32_t> Pages;
    EXPECT(PlanVirtualPages(Geometry, Words, 1, 0, Pages, Error) && Pages.empty());
    EXPECT(PlanVirtualPages(Geometry, Words, 1, 1, Pages, Error));
    EXPECT(Pages.size() == 1 && Pages[0] == Page);
    const auto Previous = Pages;

    // Corrupt child links or duplicate installs must not discard the old cut.
    auto Broken = Tree;
    Broken.Nodes[Root].FirstChild = Root;
    EXPECT(!PrepareVirtualGeometry(*Source, Broken, Pages, FirstRevision + 1, Geometry, Error));
    const std::array Duplicate{Page, Page};
    EXPECT(!PrepareVirtualGeometry(*Source, Tree, Duplicate, FirstRevision + 1, Geometry, Error));
    EXPECT(Geometry.Scene == Base);
    EXPECT(PrepareVirtualGeometry(*Source, Tree, Pages, FirstRevision + 1, Geometry, Error));
    EXPECT(Geometry.Scene->Candidates.size() > Base->Candidates.size());
    EXPECT(!PlanVirtualPages(Geometry, Words, 1, 1, Pages, Error) && Pages == Previous);
    Activate();
    DrawChecked("first refinement", Static, {2});
    Run.Pixel(-.18f, Red);
    Run.Pixel(.18f, Green);
    Read();
    EXPECT(PlanVirtualPages(Geometry, Words, 1, 1, Pages, Error) && Pages == Previous);
    DrawChecked("non-virtual skin", Skin, {0, 2, 0, 0});
    Run.Pixel(-.66f, Red);
    DrawChecked("screen-size reselection", Static, {1}, .5f);
    Run.Pixel(0.f, Yellow);
    View.LodScale = 2;
    DrawChecked("virtual view LOD scale", Static, {2}, .5f);
    Run.Pixel(-.09f, Red);
    Run.Pixel(.09f, Green);
    View.LodScale = 1;
    // Orthographic shadow views can use an arbitrary eye. Only their
    // parallel projection axis determines the side facing the viewer.
    Geometry.Eye = {0, 0, -100};
    DrawChecked("parallel front-facing", Static, {2});
    Run.Pixel(-.18f, Red);
    Geometry.Eye = {0, 0, 100};
    View.ViewProjection[10] = -1;
    View.ViewProjection[14] = 1;
    DrawChecked("reversed parallel back-facing", Static, {});
    Run.Pixel(0.f, Clear);
    View.ViewProjection[10] = 0;
    View.ViewProjection[14] = .5f;
    DrawChecked("ambiguous parallel depth", Static, {2});
    Geometry.Eye = {};
    View.ViewProjection = FVertexObjectData::Identity;
    DrawChecked("offscreen feedback", Static, {}, 1.f, 3.f);
    Run.Pixel(0.f, Clear);
    Read();
    EXPECT(PlanVirtualPages(Geometry, Words, 0, 1, Pages, Error) && Pages.empty());
    EXPECT(PrepareVirtualGeometry(*Source, Tree, Pages, FirstRevision + 2, Geometry, Error));
    Activate();
    DrawChecked("eviction", Static, {1});
    Run.Pixel(.18f, Yellow);

    // The cluster queue must retain every entry across many workgroups.
    const auto Grid = BuildScene(EScene::Grid);
    EXPECT(BuildVirtualTree(*Grid, Tree, Error));
    EXPECT(Tree.Instances.size() == GridSize && Tree.Parents.size() == GridSize);
    Pages.resize(Tree.Parents.size());
    for (std::uint32_t I = 0; I < Pages.size(); ++I) Pages[I] = I;
    EXPECT(PrepareVirtualGeometry(*Grid, Tree, Pages, FirstRevision + 3, Geometry, Error));
    View.Scene = Geometry.Scene;
    View.VirtualGeometry = &Geometry;
    View.Heights = {};
    DrawChecked("large fully resident grid", Instances, {2 * GridSize});
    Run.CheckGrid(0);
    DrawChecked("large translated grid", Instances, {GridSize}, 1.f, 1.f);
    Run.CheckGrid(1);
    // Build actual cluster LODs and page payloads from a tessellated patch.
    // The same typed RDG passes must render the coarse cut, request the
    // finer pages, and replace every coarse cluster after the publication.
    std::vector<FVec3> Positions, Normals;
    std::vector<FVec2> UV;
    std::vector<std::uint32_t> Indices;
    constexpr std::uint32_t Cells = 16, Pitch = Cells + 1;
    for (std::uint32_t Y = 0; Y < Pitch; ++Y)
    {
        for (std::uint32_t X = 0; X < Pitch; ++X)
        {
            const float U = static_cast<float>(X) / Cells, V = static_cast<float>(Y) / Cells;
            Positions.emplace_back((U - .5f) * .72f, (V - .5f) * .8f, .05f + .02f * ((X + Y) & 1u));
            Normals.emplace_back(0.f, 0.f, 1.f);
            UV.emplace_back(U, V);
            if (X == Cells || Y == Cells) continue;
            const auto A = X + Y * Pitch;
            Indices.insert(Indices.end(), {A, A+1, A+Pitch, A+Pitch, A+1, A+Pitch+1});
        }
    }
    const FNanoMeshBuildInput Input{Positions, Normals, UV, Indices, "Nano.Patch", {}};
    FNanoMeshBuildOptions Options{};
    Options.MaxClusterTriangles = 8;
    Options.MinClustersPerGroup = 4;
    Options.MaxClustersPerGroup = 8;
    Options.MaxClustersPerPage = 3;
    Options.bAllowGroupsToSpanPages = true;
    Options.MaxLodLevels = 2;
    const auto Cook = CreateNanoMeshBuilder();
    FNanoMeshAsset Built;
    EXPECT(Cook && Cook->BuildClusterHierarchy(Input, Options, Built));
    TestNanoMeshCuts(*Cook, Built);
    EXPECT(Built.LodCount == 2 && Built.Pages.size() > Built.RootPageCount && !Built.HierarchyNodes.empty());
    std::vector<std::byte> BytesV3;
    EXPECT(FNanoMeshCodec::Encode(Built, BytesV3));
    Options.TaskSystem = &Run.Tasks;
    EXPECT(Cook->BuildClusterHierarchy(Input, Options, Built));
    std::vector<std::byte> Parallel;
    EXPECT(FNanoMeshCodec::Encode(Built, Parallel) && Parallel == BytesV3);
    const std::atomic<bool> Cancelled{true};
    Options.CancellationFlag = &Cancelled;
    EXPECT(!Cook->BuildClusterHierarchy(Input, Options, Built) && Built.Clusters.empty());
    std::vector<FNanoMeshPageDesc> Directory;
    EXPECT(FNanoMeshCodec::DecodePageDirectory(BytesV3, Directory));
    for (const auto& D : Directory)
    {
        const auto Block = std::span(BytesV3).subspan(static_cast<std::size_t>(D.FileOffset),
                                                     static_cast<std::size_t>(D.DiskBytes));
        FNanoMeshPageData DecodedPage;
        EXPECT(FNanoMeshCodec::DecodePage(D, Block, DecodedPage));
        EXPECT(!FNanoMeshCodec::DecodePage(D, Block.first(Block.size()-1), DecodedPage));
    }
    EXPECT(!FNanoMeshCodec::Decode(std::span(BytesV3).first(BytesV3.size()-1), Built));
    EXPECT(FNanoMeshCodec::Decode(BytesV3, Built) && Directory.size() == Built.Pages.size());
    // Reject a corrupt descriptor before allocating any cold payload, and
    // reject malformed expanded windows before exposing them to the GPU.
    const auto TableBytes = static_cast<std::size_t>(FNanoMeshCodec::MetadataBytes(BytesV3));
    FNanoMeshAsset Tables;
    EXPECT(TableBytes > FNanoMeshCodec::PrefixBytes && TableBytes < BytesV3.size());
    Parallel[TableBytes - 1] ^= std::byte{1};
    EXPECT(!FNanoMeshCodec::DecodeMetadata(std::span(Parallel).first(TableBytes), Parallel.size(), Tables));
    EXPECT(Tables.Clusters.empty() && Tables.Positions.empty());
    auto Invalid = Built;
    Invalid.Clusters.back().FirstIndex = 0;
    EXPECT(!FNanoMeshCodec::Validate(Invalid));
    Invalid = Built;
    Invalid.Positions.front().X = std::numeric_limits<float>::quiet_NaN();
    EXPECT(!FNanoMeshCodec::Validate(Invalid));
    std::uint32_t Anchor = KVirtualRoot;
    for (std::uint32_t I = 0; I < Source->Candidates.size(); ++I)
        if (Source->Candidates[I].VisibilityMask == Cluster) Anchor = I;
    const FNanoSection Binding{Anchor, &Built, 0.f, false};
    TestNanoMeshPositionGrid(*Source, Anchor);
    FScene Expanded;
    EXPECT(FNanoMeshCodec::Validate(Built));
    const auto Mapped = BuildNanoMeshTree(*Source, {&Binding, 1}, Expanded, Tree, Error);
    if (!Mapped) std::fprintf(stderr, "NanoMesh failed at candidate %u, pages %zu: %s\n",
                              Anchor, Built.Pages.size(), Error.c_str());
    EXPECT(Mapped);
    {
        // Feed the same decoded section to both paths. The light's selection
        // sees the entire resident DAG, independent of camera page demand.
        std::vector<FSurface> Rows;
        for (const auto& Material : Source->Materials) Rows.emplace_back(FSurface{Material});
        auto Shadow = CreateVirtualCasters(Device.ResourceAccess(),{*Source,Rows,Cluster},Error,{&Binding,1});
        EXPECT(Shadow && Error.empty());
        FRDGBuilder Draft(*Run.Assets.Renderer.GetRDG());
        VirtualShadow::FPageGeometry Packet;
        EXPECT(Shadow->Import(Draft.View(),Packet));
        EXPECT(Packet.ClusterCount==Built.Clusters.size() && Packet.IndexCount==Built.Indices.size());
        Draft.Abort();
    }
    EXPECT(Expanded.QuantizationBounds.size() == Source->QuantizationBounds.size() + 1);
    EXPECT(Expanded.VertexDomains.size() == Expanded.Vertices.size());
    const auto Domain = static_cast<std::uint16_t>(Source->QuantizationBounds.size());
    EXPECT(std::ranges::all_of(std::span(Expanded.VertexDomains).subspan(Source->Vertices.size()),
        [&](auto Id) { return Id == Domain; }));
    EXPECT(Tree.SourcePages.size() + Built.RootPageCount == Directory.size());
    for (const auto& D : Tree.SourcePages)
    {
        EXPECT(D.Candidate == Anchor && D.AssetPage < Directory.size());
        EXPECT(D.Offset == Directory[D.AssetPage].FileOffset && D.Bytes == Directory[D.AssetPage].DiskBytes);
    }
    std::vector<std::uint32_t> Fine, CoarseCut;
    Cook->SelectCut(Built, 0.f, Fine);
    Cook->SelectCut(Built, 1.e20f, CoarseCut);
    EXPECT(!CoarseCut.empty() && Fine.size() > CoarseCut.size());
    EXPECT(PrepareVirtualGeometry(Expanded, Tree, {}, FirstRevision + 4, Geometry, Error));
    FReadback Native{Device, Device.CreateBuffer({Geometry.FeedbackBytes, ERHIBufferUsage::TransferDst,
        ERHIMemoryUsage::GpuToCpu, "Nano.PatchReadback"})};
    EXPECT(Native.Buffer.IsValid());
    Geometry.FeedbackDestination = Native.Buffer;
    View.Scene = Geometry.Scene;
    View.Heights = {&Run.Assets.HeightImage, 1};
    View.VirtualGeometry = &Geometry;
    DrawChecked("decoded NMC3 roots", Cluster, {static_cast<std::uint32_t>(CoarseCut.size())});
    Run.Pixel(.18f, Yellow);
    Words.resize(static_cast<std::size_t>(Geometry.FeedbackBytes / sizeof(std::uint32_t)));
    EXPECT(Device.ReadbackBuffer(Native.Buffer, std::as_writable_bytes(std::span(Words))));
    EXPECT(PlanVirtualPages(Geometry, Words, UINT32_MAX, UINT32_MAX, Pages, Error));
    EXPECT(Pages.size() == Tree.SourcePages.size());
    EXPECT(PrepareVirtualGeometry(Expanded, Tree, Pages, FirstRevision + 5, Geometry, Error));
    EXPECT(SameDomains(Expanded, *Geometry.Scene));
    EXPECT(Geometry.Scene->VertexDomains.size() == Geometry.Scene->Vertices.size());
    for (const auto& C : Geometry.Scene->Candidates)
    {
        if (C.VisibilityMask != Cluster) continue;
        for (auto I : std::span(Geometry.Scene->Indices).subspan(C.Draw.IndexOffset, C.IndexCount))
            EXPECT(Geometry.Scene->VertexDomains.at(C.Draw.VertexOffset + I) == Domain);
    }
    View.Scene = Geometry.Scene;
    DrawChecked("decoded NMC3 fine cut", Cluster, {static_cast<std::uint32_t>(Fine.size())});
    Run.Pixel(.18f, Yellow);
    auto BiasedTree = Tree;
    for (auto& Cut : BiasedTree.Cuts)
    {
        if (Cut.Group != KVirtualRoot) Cut.MinSize = .5f;
        if (Cut.GeneratedBy != KVirtualRoot) Cut.MaxSize = .5f;
    }
    EXPECT(PrepareVirtualGeometry(Expanded, BiasedTree, Pages, FirstRevision + 6, Geometry, Error));
    View.Scene = Geometry.Scene;
    Geometry.FeedbackDestination = Native.Buffer;
    const auto ClusterWork = [&]
    {
        EXPECT(Device.ReadbackBuffer(Native.Buffer, std::as_writable_bytes(std::span(Words))));
        return Words.at(3);
    };
    DrawChecked("cooked base LOD scale", Cluster, {static_cast<std::uint32_t>(CoarseCut.size())});
    const auto CoarseWork = ClusterWork();
    View.LodScale = 2;
    DrawChecked("cooked fine LOD scale", Cluster, {static_cast<std::uint32_t>(Fine.size())});
    const auto FineWork = ClusterWork();
    EXPECT(CoarseWork >= CoarseCut.size() && CoarseWork < FineWork && FineWork <= Built.Clusters.size());
    View.LodScale = 1;
    // Publication must reject a split anchor instead of using different
    // projection metrics on either side of a DAG replacement boundary.
    auto BadAnchor = Expanded;
    BadAnchor.Candidates[Tree.Clusters.front().Candidate].Center[0] += .25f;
    EXPECT(!PrepareVirtualGeometry(BadAnchor, BiasedTree, Pages, FirstRevision + 7, Geometry, Error));
    EXPECT(View.Scene == Geometry.Scene);
    {
        // Both sides must agree exactly, even before any optional pages
        // arrive. A one-ULP gap drops geometry; overlap draws it twice.
        const auto Packet = Geometry.Packet;
        const auto Reject = [&](const FVirtualTree& Bad)
        {
            EXPECT(!PrepareVirtualGeometry(Expanded, Bad, {}, FirstRevision + 7, Geometry, Error));
            EXPECT(!Error.empty() && Geometry.Packet == Packet && View.Scene == Geometry.Scene);
        };
        auto Bad = BiasedTree;
        const auto Child = std::ranges::find_if(Bad.Cuts, [](const auto& C) { return C.Group != KVirtualRoot; });
        EXPECT(Child != Bad.Cuts.end());
        Child->MinSize = std::nextafter(.5f, 1.f);
        Reject(Bad);
        Child->MinSize = std::nextafter(.5f, 0.f);
        Reject(Bad);
        Child->MinSize = .5f;
        Child->MaxSize = 1.f; // No finer replacement to take over.
        Reject(Bad);
        Child->MaxSize = std::numeric_limits<float>::max();
        const auto Parent = std::ranges::find(Bad.Cuts, Child->Group, &FVirtualCut::GeneratedBy);
        EXPECT(Parent != Bad.Cuts.end());
        Parent->MinSize = 0.f; // Excludes zero at the root.
        Reject(Bad);
        Parent->MinSize = -1.f;
        for (auto& C : Bad.Cuts)
            if (C.GeneratedBy == Child->Group)
            {
                C.GeneratedBy = KVirtualRoot;
                C.MaxSize = std::numeric_limits<float>::max();
            }
        Reject(Bad);
    }
    Geometry.FeedbackDestination = {};
    // A new stream opens a subrange in VFS. Its first publication must not
    // touch the cold tail, even if those bytes are absent from the file.
    const auto AcquireFiles = [] { return GetService<IVirtualFileSystem>(); };
    auto Files = AcquireFiles();
    EXPECT(Files);
    const auto Mount = Files->MountMemory("/NanoStreaming");
    EXPECT(Mount.IsValid());
    constexpr std::size_t Prefix = 37;
    std::vector<std::byte> Container(Prefix, std::byte{0x55});
    Container.insert(Container.end(), BytesV3.begin(), BytesV3.end());
    const FVirtualFile File{Anchor, "/NanoStreaming/Patch", Prefix, BytesV3.size(), 0.f};
    const auto ColdStart = static_cast<std::size_t>(Directory[Built.RootPageCount].FileOffset);
    EXPECT(Files->WriteFile(File.Path, std::span(Container).first(Prefix + ColdStart)));
    FVirtualStreaming Stream;
    FVirtualStreamStats Stats{};
    FVirtualGeometry Streamed;
    const auto Finish = [&](FTaskHandle Job, EVirtualStreamStatus Expected)
    {
        EXPECT(Job.IsValid());
        Run.Tasks.Wait(Job);
        const auto Status = Stream.Poll(Streamed, Stats, Error);
        if (Status != Expected) std::fprintf(stderr, "Nano stream status %u, expected %u: %s\n",
            unsigned(Status), unsigned(Expected), Error.c_str());
        EXPECT(Status == Expected);
        EXPECT(Stream.Poll(Streamed, Stats, Error) == EVirtualStreamStatus::Idle);
    };
    constexpr auto Published = EVirtualStreamStatus::Published;
    constexpr auto Failed = EVirtualStreamStatus::Failed;
    auto Revision = FirstRevision + 6;
    const auto Opening = Stream.Open(Run.Tasks, AcquireFiles(), Source, {&File, 1}, ++Revision);
    EXPECT(!Stream.Open(Run.Tasks, AcquireFiles(), Source, {&File, 1}, Revision + 1).IsValid());
    Finish(Opening, Published);
    EXPECT(Stats.ReadBytes == ColdStart && Stats.Reads == 2 + Built.RootPageCount);
    EXPECT(Stats.Installs == Built.RootPageCount && !Stats.ResidentPages);
    EXPECT(Stats.ConvertedBytes == Stats.PinnedBytes && Stats.PoolBytes >= Stats.PinnedBytes);
    EXPECT(SameDomains(Expanded, *Streamed.Scene));
    EXPECT(Streamed.Scene->Vertices.empty() && Streamed.Scene->SkinVertices.empty()
        && Streamed.Scene->Indices.empty()); // Ordinary geometry stays in the immutable base.
    const auto LowCut = Streamed.Scene;
    const auto DrawStream = [&](std::uint32_t Visible)
    {
        Streamed.FeedbackDestination = Native.Buffer;
        View.Scene = Streamed.Scene;
        View.VirtualGeometry = &Streamed;
        DrawChecked("stream publication", Cluster, {Visible});
        Run.Pixel(.18f, Yellow);
        EXPECT(Device.ReadbackBuffer(Native.Buffer, std::as_writable_bytes(std::span(Words))));
    };
    const auto Submit = [&](FVirtualStreamBudget Budget = {UINT32_MAX, UINT32_MAX})
    {
        return Stream.Update(Run.Tasks, AcquireFiles(), Words, ++Revision, Budget);
    };
    DrawStream(static_cast<std::uint32_t>(CoarseCut.size()));
    Finish(Submit(), Failed); // Short range read.
    EXPECT(Streamed.Scene == LowCut);
    Container.back() ^= std::byte{1};
    EXPECT(Files->WriteFile(File.Path, Container));
    Finish(Submit(), Failed); // Valid size, wrong page checksum.
    EXPECT(Streamed.Scene == LowCut);
    Container.back() ^= std::byte{1};
    EXPECT(Files->WriteFile(File.Path, Container));
    Finish(Submit({UINT32_MAX, UINT32_MAX, 1}), Failed);
    EXPECT(Streamed.Scene == LowCut && !Stats.Reads);
    const auto Cancel = Submit();
    Stream.Cancel();
    Finish(Cancel, EVirtualStreamStatus::Cancelled);
    EXPECT(Streamed.Scene == LowCut);
    Finish(Submit({UINT32_MAX, 1}), Published);
    EXPECT(Stats.Installs == 1 && Stats.ResidentPages == 1 && Stats.Reads == 1);
    EXPECT(Stats.ConvertedBytes == Stats.GeometryBytes - Stats.PinnedBytes && !Stats.RelocatedPages);
    const auto FirstPageBytes = Stats.ConvertedBytes;
    const auto Part = Streamed.Scene;
    Finish(Submit(), Failed); // Feedback belongs to the previous publication.
    EXPECT(Streamed.Scene == Part && !Stats.Reads);
    DrawStream(static_cast<std::uint32_t>(CoarseCut.size()));
    Finish(Submit(), Published);
    EXPECT(Stats.ResidentPages == Tree.SourcePages.size() && Stats.Installs + 1 == Stats.ResidentPages);
    EXPECT(Stats.ConvertedBytes + FirstPageBytes + Stats.PinnedBytes == Stats.GeometryBytes);
    DrawStream(static_cast<std::uint32_t>(Fine.size()));
    const auto WarmCut = Streamed.Scene;
    Finish(Submit(), Published);
    EXPECT(Streamed.Scene == WarmCut && !Stats.Installs && !Stats.ReadBytes && !Stats.Uninstalls);
    DrawStream(static_cast<std::uint32_t>(Fine.size()));
    EXPECT(Stats.PinnedBytes > 0 && Stats.GeometryBytes > Stats.PinnedBytes);
    EXPECT(!Stats.ConvertedBytes && !Stats.RelocatedPages && Stats.PoolBytes >= Stats.GeometryBytes);
    const auto Full = Streamed;
    const auto FullBytes = Stats.GeometryBytes;
    EXPECT(FullBytes == 16ull * Built.Positions.size() + 4ull * Built.Indices.size());
    const auto HighWater = Stats.PoolBytes;
    const auto& Uploads = *Run.Assets.Probe;
    const auto CoreUpload = [&]
    {
        EXPECT(Uploads.TangentUploadBytes == 0 || Uploads.VertexUploadBytes == 2 * Uploads.TangentUploadBytes);
        return Uploads.VertexUploadBytes - Uploads.TangentUploadBytes + Uploads.IndexUploadBytes;
    };
    // Both flight slots have the full cut. A third draw and a no-op
    // revision must not generate any resident writes or new buffers.
    DrawStream(static_cast<std::uint32_t>(Fine.size()));
    EXPECT(!Uploads.ResidentBuffersCreated && !Uploads.ResidentUploadBytes);

    // One slot keeps seeing removals, the other sees a newly decoded page
    // return at the same address. A slot must compare its own strong page
    // identity, even when the intervening eviction skipped that slot.
    std::uint64_t Uploaded = 0;
    constexpr unsigned Cycles = 4;
    for (unsigned Round = 0; Round < Cycles; ++Round)
    {
        Finish(Submit({0, 0}), Published);
        EXPECT(!Stats.Installs && !Stats.ConvertedBytes && !Stats.ResidentPages && Stats.Uninstalls);
        EXPECT(Stats.PoolBytes == HighWater && !Stats.RelocatedPages);
        DrawStream(static_cast<std::uint32_t>(CoarseCut.size()));
        EXPECT(!Uploads.VertexUploadBytes && !Uploads.IndexUploadBytes && !Uploads.GeometryUploadWindows);
        Finish(Submit({UINT32_MAX, 1}), Published);
        EXPECT(Stats.Reads == 1 && Stats.Installs == 1 && Stats.ConvertedBytes == FirstPageBytes);
        EXPECT(Stats.PoolBytes == HighWater && !Stats.RelocatedPages);
        DrawStream(static_cast<std::uint32_t>(CoarseCut.size()));
        EXPECT(Uploads.GeometryUploadWindows == 1);
        EXPECT(CoreUpload() == Stats.ConvertedBytes && !Uploads.VertexDecodeUploadBytes);
        EXPECT(SameDomains(*LowCut, *Streamed.Scene));
        Uploaded += CoreUpload();
    }
    std::printf("Nano stream core: full=%llu bytes, one-page=%llu bytes, %u eviction/install pairs GPU=%llu bytes\n",
        static_cast<unsigned long long>(FullBytes), static_cast<unsigned long long>(FirstPageBytes),
        Cycles, static_cast<unsigned long long>(Uploaded));
    // The old cut still renders even after its windows were recycled.
    const auto Latest = Streamed;
    Streamed = Full;
    DrawStream(static_cast<std::uint32_t>(Fine.size()));
    Streamed = Latest;
    DrawStream(static_cast<std::uint32_t>(CoarseCut.size()));
    Finish(Submit(), Published);
    EXPECT(Stats.GeometryBytes == FullBytes && Stats.ConvertedBytes + FirstPageBytes + Stats.PinnedBytes == FullBytes);
    DrawStream(static_cast<std::uint32_t>(Fine.size()));
    Finish(Submit({UINT32_MAX, UINT32_MAX, 0, 0}), Published); // Roots exceed the budget by design.
    EXPECT(!Stats.Reads && Stats.PinnedBytes && Stats.GeometryBytes == Stats.PinnedBytes);
    EXPECT(Stats.PoolBytes == Stats.PinnedBytes && !Stats.ConvertedBytes);
    EXPECT(!Stats.Installs && !Stats.ResidentPages && Stats.Uninstalls == Tree.SourcePages.size());
    DrawStream(static_cast<std::uint32_t>(CoarseCut.size()));
    DrawChecked("streamed ordinary skin", Skin, {0, 2, 0, 0});
    Run.Pixel(-.66f, Red);

    // Two independent VFS payloads with identical topology and different
    // vertex bytes. Visibility masks, not synthetic feedback, steer demand.
    // A stale wide page makes the clear pixel on the narrow patch turn yellow.
    auto Narrow = Built;
    for (auto& P : Narrow.Positions) P.X *= .25f;
    for (auto& C : Narrow.Clusters)
    {
        C.Bounds.Center.X *= .25f;
        C.ParentBounds.Center.X *= .25f;
    }
    for (auto& Group : Narrow.Groups) Group.Bounds.Center.X *= .25f;
    Narrow.TotalBounds.Center.X *= .25f;
    std::vector<std::byte> NarrowBytes;
    EXPECT(FNanoMeshCodec::Encode(Narrow, NarrowBytes));
    auto PairScene = std::make_shared<FScene>(*Source);
    constexpr std::uint32_t NarrowMask = 1u << 28;
    auto Second = PairScene->Candidates[Anchor];
    Second.VisibilityMask = NarrowMask;
    auto& RigidBatch = PairScene->Batches[Second.Batch];
    const auto SecondId = RigidBatch.First + RigidBatch.Count;
    PairScene->Candidates.insert(PairScene->Candidates.begin() + SecondId, Second);
    constexpr std::uint32_t SharedMask = 1u << 27;
    Second.VisibilityMask = SharedMask;
    PairScene->Candidates.insert(PairScene->Candidates.begin() + SecondId + 1, Second);
    RigidBatch.Count += 2;
    for (auto& Batch : PairScene->Batches) if (Batch.First >= SecondId) Batch.First += 2;
    {
        // Two sections sharing one object, one asset and its physical pages
        // still have separate projection words and replacement groups.
        auto Other = Binding;
        Other.Candidate = SecondId + 1;
        const std::array Sections{Binding, Other};
        FScene SharedScene;
        FVirtualTree SharedTree;
        FVirtualGeometry Shared;
        EXPECT(BuildNanoMeshTree(*PairScene, Sections, SharedScene, SharedTree, Error));
        EXPECT(PrepareVirtualGeometry(SharedScene, SharedTree, {}, ++Revision, Shared, Error));
        const auto Packet = Shared.Packet;
        const auto Count = Built.Clusters.size();
        EXPECT(SharedTree.Cuts.size() == 2 * Count && SharedTree.GroupCount > 0);
        // Keep both sides and thresholds intact, but swap their owners.
        for (std::size_t I = 0; I < Count; ++I)
            std::swap(SharedTree.Cuts[I].GeneratedBy, SharedTree.Cuts[Count + I].GeneratedBy);
        EXPECT(!PrepareVirtualGeometry(SharedScene, SharedTree, {}, ++Revision, Shared, Error));
        EXPECT(!Error.empty() && Shared.Packet == Packet);
    }
    const FVirtualFile NarrowFile{SecondId, "/NanoStreaming/Narrow", 0, NarrowBytes.size(), 0.f};
    EXPECT(Files->WriteFile(NarrowFile.Path, NarrowBytes));
    auto SharedFile = File;
    SharedFile.Candidate = SecondId + 1;
    const std::array PairFiles{SharedFile, NarrowFile, File}; // Deliberately opposite to candidate order.
    Finish(Stream.Open(Run.Tasks, AcquireFiles(), PairScene, PairFiles, ++Revision), Published);
    EXPECT(Stats.Installs == 2 * Built.RootPageCount && Stats.Reads == 4 + Stats.Installs);
    const auto PairBase = Streamed.Scene;
    EXPECT(PairBase->QuantizationBounds.size() == Source->QuantizationBounds.size() + 2);
    EXPECT(PairBase->QuantizationBounds[Domain].Extent[0] > PairBase->QuantizationBounds[Domain+1].Extent[0]);
    FReadback PairFeedback{Device, Device.CreateBuffer({Streamed.FeedbackBytes, ERHIBufferUsage::TransferDst,
        ERHIMemoryUsage::GpuToCpu, "Nano.PairReadback"})};
    EXPECT(PairFeedback.Buffer.IsValid());
    Words.resize(static_cast<std::size_t>(Streamed.FeedbackBytes / sizeof(std::uint32_t)));
    const auto DrawPair = [&](std::uint32_t LayerMask, std::size_t Count)
    {
        EXPECT(SameDomains(*PairBase, *Streamed.Scene));
        Streamed.FeedbackDestination = PairFeedback.Buffer;
        View.Scene = Streamed.Scene;
        View.VirtualGeometry = &Streamed;
        DrawChecked("streaming window replacement", LayerMask, {static_cast<std::uint32_t>(Count)});
        Run.Pixel(0.f, Yellow);
        Run.Pixel(.18f, LayerMask == NarrowMask ? Clear : Yellow);
        EXPECT(Device.ReadbackBuffer(PairFeedback.Buffer, std::as_writable_bytes(std::span(Words))));
    };
    const auto OptionalCount = static_cast<std::uint32_t>(Tree.SourcePages.size());
    const auto PairLimit = FullBytes + Stats.PinnedBytes / 2;
    const FVirtualStreamBudget OneSet{OptionalCount, UINT32_MAX, 64ull << 20, PairLimit};
    DrawPair(Cluster, CoarseCut.size());
    Finish(Submit(OneSet), Published);
    EXPECT(Stats.Installs == OptionalCount && Stats.PoolBytes == PairLimit);
    const auto WideCut = Streamed;
    DrawPair(Cluster, Fine.size());
    DrawPair(NarrowMask, CoarseCut.size());
    Finish(Submit(), Published); // Retain the first set and append the second.
    EXPECT(Stats.Installs == OptionalCount && Stats.ResidentPages == 2 * OptionalCount);
    DrawPair(NarrowMask, Fine.size());
    Finish(Submit({OptionalCount, 0, 0, PairLimit}), Published);
    EXPECT(!Stats.ReadBytes && !Stats.ConvertedBytes && Stats.PoolBytes == PairLimit);
    EXPECT(Stats.RelocatedPages == OptionalCount && Stats.Uninstalls == OptionalCount);
    const auto NarrowCut = Streamed;
    DrawPair(NarrowMask, Fine.size());
    EXPECT(Uploads.GeometryUploadWindows == OptionalCount);
    DrawPair(Cluster, CoarseCut.size());
    Finish(Submit(OneSet), Published); // Replace every window with different bytes at the same offsets.
    EXPECT(Stats.Installs == OptionalCount && Stats.Uninstalls == OptionalCount && !Stats.RelocatedPages);
    DrawPair(Cluster, Fine.size());
    EXPECT(Uploads.GeometryUploadWindows == OptionalCount);
    EXPECT(CoreUpload() == Stats.ConvertedBytes && !Uploads.VertexDecodeUploadBytes);
    Streamed = NarrowCut;
    DrawPair(NarrowMask, Fine.size());
    Streamed = WideCut;
    DrawPair(SharedMask, Fine.size()); // A different binding resolves the same physical pages.
    Streamed = NarrowCut;
    DrawPair(NarrowMask, Fine.size());
    EXPECT(Files->Unmount(Mount));

    // A wider authored envelope keeps tight cooked nodes and clusters
    // conservative. Actual programmable motion is checked by TestAnimatedSurface.
    for (auto& Candidate : Expanded.Candidates)
        for (unsigned Axis = 0; Axis < 3; ++Axis) Candidate.HalfSize[Axis] += 1.f;
    Expanded.MaterialDisplacements.resize(Expanded.Materials.size());
    Expanded.MaterialDisplacements[Source->Candidates.at(Anchor).Draw.MaterialIndex] = .125f;
    EXPECT(PrepareVirtualGeometry(Expanded, Tree, Pages, ++Revision, Geometry, Error));
    const auto Spatial = GetService<ISpatialAccelService>();
    EXPECT(Spatial);
    const auto Bvh = BuildHierarchy(Geometry.Scene, *Spatial);
    EXPECT(Bvh);
    FVisibility Raster;
    View.Scene = Geometry.Scene;
    View.VirtualGeometry = &Geometry;
    View.Hierarchy = Bvh;
    View.Visibility = &Raster;
    DrawChecked("wind BVH plus visibility", Cluster, {static_cast<std::uint32_t>(Fine.size())});
    Run.Pixel(.18f, Yellow);

    // A small patch in a loose, valid anchor bound is behind an occluder
    // covering only the middle of the screen. The anchor sees clear pixels.
    // Each decoded sphere is fully hidden. Compare both policies on the
    // same geometry, then remove the occluder and verify the late pass.
    struct FHistoryImages
    {
        IRHI& RHI;
        FRHITextureHandle A, B;
        ~FHistoryImages()
        {
            if (A.IsValid()) RHI.DestroyTexture(A);
            if (B.IsValid()) RHI.DestroyTexture(B);
        }
    };
    const auto Pyramid = FOcclusion::Describe({Side, Side});
    FHistoryImages Images{Device, Device.CreateTexture(Pyramid), Device.CreateTexture(Pyramid)};
    EXPECT(Images.A.IsValid() && Images.B.IsValid());
    const auto FineDraws = static_cast<std::uint32_t>(Fine.size());
    for (bool Perspective : {false, true})
    {
        auto Patch = *Source;
        auto& Bounds = Patch.Candidates[Anchor];
        Bounds.HalfSize[0] = Bounds.HalfSize[1] = .95f;
        Bounds.HalfSize[2] = .05f;
        auto& World = Patch.Objects[Bounds.Draw.ObjectIndex].World;
        World[0] = .19f;
        World[4] = .02f; // Shear, nonuniform scale, no rigid-transform assumption.
        World[5] = .17f;
        World[10] = .13f;
        const float Scale = Perspective ? 1.12f : 1.6f;
        for (auto& C : Patch.Candidates)
        {
            if (C.VisibilityMask != Dynamic) continue;
            auto& M = Patch.Objects[C.Draw.ObjectIndex].World;
            M[0] = M[5] = Scale;
            M[14] = C.Center[2] = .8f;
            C.HalfSize[0] = .36f * Scale;
            C.HalfSize[1] = .4f * Scale;
        }
        FScene PatchScene;
        FVirtualTree PatchTree;
        EXPECT(BuildNanoMeshTree(Patch, {&Binding, 1}, PatchScene, PatchTree, Error));
        FVirtualGeometry Tight, Box;
        EXPECT(PrepareVirtualGeometry(PatchScene, PatchTree, Pages, ++Revision, Tight, Error));
        auto LooseTree = PatchTree;
        for (auto& C : LooseTree.Clusters) C.SphereRadius = 0;
        EXPECT(PrepareVirtualGeometry(PatchScene, LooseTree, Pages, ++Revision, Box, Error));
        View.Visibility = nullptr;
        View.Hierarchy = {};
        View.ViewProjection = FVertexObjectData::Identity;
        if (Perspective)
        {
            View.ViewProjection[10] = 0;
            View.ViewProjection[11] = -1;
            View.ViewProjection[14] = .35f;
            View.ViewProjection[15] = 1.5f; // A translated camera, w = 1.5 - z.
        }
        FOcclusion History;
        const std::array Pyramids{Images.A, Images.B};
        EXPECT(History.Prepare(Pyramids, {Side, Side}, 0));
        View.Occlusion = &History;
        View.Scene = Box.Scene;
        View.VirtualGeometry = &Box;
        DrawChecked("seed sphere comparison", Dynamic | Cluster, {FineDraws + 2});
        EXPECT(History.Prepare(Pyramids, {Side, Side}, 0));
        DrawChecked("anchor only", Dynamic | Cluster, {FineDraws + 2});
        Run.Pixel(-.18f, Blue);
        View.Scene = Tight.Scene;
        View.VirtualGeometry = &Tight;
        if (Perspective) { View.Hierarchy = BuildHierarchy(View.Scene, *Spatial); EXPECT(View.Hierarchy); }
        EXPECT(History.Prepare(Pyramids, {Side, Side}, 0));
        DrawChecked("tight cluster sphere", Dynamic | Cluster, {2});
        EXPECT(Uploads.HasLate && !Uploads.Late[0]);
        Run.Pixel(-.18f, Blue);
        EXPECT(History.Prepare(Pyramids, {Side, Side}, 0));
        DrawChecked("sphere disocclusion", Cluster, {});
        EXPECT(Uploads.HasLate && Uploads.Late[0] == FineDraws);
        Run.Pixel(0.f, Yellow);
        EXPECT(History.Prepare(Pyramids, {Side, Side}, 0, true));
        DrawChecked("seed sphere fallback", Dynamic | Cluster, {FineDraws + 2});
        EXPECT(History.Prepare(Pyramids, {Side, Side}, 0));
        if (Perspective) View.ViewProjection[8] = .1f; // Off-axis projection.
        else
        {
            PatchScene.MaterialDisplacements.assign(PatchScene.Materials.size(),0.f);
            PatchScene.MaterialDisplacements[Source->Candidates.at(Anchor).Draw.MaterialIndex]=.001f;
            EXPECT(PrepareVirtualGeometry(PatchScene, PatchTree, Pages, ++Revision, Tight, Error));
            View.Scene=Tight.Scene;
            View.VirtualGeometry=&Tight;
            View.Visibility=&Raster;
        }
        DrawChecked("sphere fallback", Dynamic | Cluster, {FineDraws + 2});
        Run.Pixel(-.18f, Blue);
        View.Occlusion = nullptr;
    }
    std::printf("Nano HZB: orthographic and perspective draws %u -> 2, disocclusion=%u\n",
        FineDraws + 2, FineDraws);
    View = Saved;
}
