// Copyright (c) 2026 Maho Engine contributors.
// Included inside the GPU Driven integration host. These checks need no device.
#pragma once

void TestNanoMeshCuts(const INanoMeshBuilder& Builder, const FNanoMeshAsset& Surface)
{
    using Index = std::uint32_t;
    EXPECT(Surface.HasHierarchy() && !Surface.Groups.empty());
    auto Linear = Surface;
    Linear.HierarchyNodes.clear();
    Linear.HierarchyRootCount = 0;
    const auto Compare = [&](FNanoHierarchyCullView View, const FMat4& Model)
    {
        std::vector<Index> Tree, Flat;
        EXPECT(TraverseNanoMeshHierarchy(Surface, View, Model, Tree));
        EXPECT(!TraverseNanoMeshHierarchy(Linear, View, Model, Flat));
        std::sort(Tree.begin(), Tree.end());
        EXPECT(Tree == Flat);
        return Tree;
    };
    FNanoHierarchyCullView View{};
    View.bOrthographic = true;
    const auto Identity = FMat4::Identity();
    EXPECT(NanoMeshInstanceScale(Identity) == 1.0);
    auto Invalid = Identity;
    Invalid.At(2,3) = .01f;
    EXPECT(std::isnan(NanoMeshInstanceScale(Invalid)));
    EXPECT(Compare(View, Invalid).empty());
    Invalid = Identity;
    Invalid.At(3,1) = std::numeric_limits<float>::infinity();
    EXPECT(std::isnan(NanoMeshInstanceScale(Invalid)));
    std::vector<Index> Ref;
    const auto First = Surface.Groups.front().MaxParentError;
    const auto Before = std::nextafter(First, 0.f);
    for (const float Threshold : {0.f, Before, First, 1.f, std::numeric_limits<float>::max()})
    {
        View.LodErrorThreshold = Threshold;
        Builder.SelectCut(Surface, Threshold, Ref);
        EXPECT(!Ref.empty() && Compare(View, Identity) == Ref);
    }
    View.LodErrorThreshold = 0;
    {
        auto Broken = Surface;
        auto& Root = Broken.HierarchyNodes.front();
        EXPECT(!Root.IsLeaf());
        const auto CheckMalformed = [&]()
        {
            std::vector<Index> Result{UINT32_MAX}, Expected{UINT32_MAX};
            EXPECT(!TraverseNanoMeshHierarchy(Linear, View, Identity, Expected));
            EXPECT(!TraverseNanoMeshHierarchy(Broken, View, Identity, Result));
            EXPECT(Result == Expected && Result.size() > 1);
        };
        Root.ChildrenStartIndex = 0;
        Root.NumChildren = 1;
        CheckMalformed();
        Root.ChildrenStartIndex = 1;
        Root.NumChildren = UINT32_MAX;
        CheckMalformed();
        Root = Surface.HierarchyNodes.front();
        Root.ChildrenStartIndex = static_cast<Index>(Broken.HierarchyNodes.size());
        CheckMalformed();
    }
    View.LodErrorThreshold = First;
    auto Scaled = Identity;
    Scaled.At(1, 1) = 2.f;
    Builder.SelectCut(Surface, First * .5f, Ref);
    EXPECT(Compare(View, Scaled) == Ref);

    // Frustum tests must apply to individual leaves and use the same
    // transform as their parents. Also exercise rotation, shear and perspective.
    EXPECT(NanoMeshInstanceScale(Scaled) == 2.0);
    Scaled.At(0, 1) = .75f;
    EXPECT(NanoMeshInstanceScale(Scaled) > 2.0);
    for (const bool Ortho : {true, false})
    {
        View.bOrthographic = Ortho;
        View.CameraPos = {0, 0, -3};
        View.ViewProj.At(1, 1) = 0;
        View.ViewProj.At(0, 1) = -1;
        for (const float D : {-10.f, -.6f, 0.f, .3f, 3.f})
        {
            View.FrustumPlanes[0] = {1, 0, 0, D};
            const auto Visible = Compare(View, Scaled);
            if (D == -10.f) EXPECT(Visible.empty());
            if (D == 3.f) EXPECT(!Visible.empty());
        }
    }
    View.LodErrorThreshold = std::numeric_limits<float>::quiet_NaN();
    EXPECT(Compare(View, Identity).empty());
    Builder.SelectCut(Surface, std::numeric_limits<float>::infinity(), Ref);
    EXPECT(Ref.empty());

    // Two isolated UV-mapped strips. All vertices lie on the outer
    // boundary. Strips can simplify only when their edges are independent.
    std::vector<FVec3> Positions;
    std::vector<FVec2> UV;
    std::vector<Index> Indices;
    for (Index Strip = 0; Strip < 2; ++Strip)
    {
        for (Index J = 0; J <= 16; ++J)
        {
            const auto I = static_cast<Index>(Positions.size());
            const float U = J / 16.f;
            for (float V : {0.f, 1.f})
            {
                Positions.emplace_back(16.f + U, V + 4.f * Strip, 2.f);
                UV.emplace_back(U, V);
            }
            if (J < 16) Indices.insert(Indices.end(), {I,I+2,I+1, I+1,I+2,I+3});
        }
    }
    const FNanoMeshBuildInput In{Positions, {}, UV, Indices, "Nano.Cards", {}};
    FNanoMeshBuildOptions Config{};
    Config.MaxClusterVertices = 12;
    Config.MaxClusterTriangles = 16;
    Config.MinClustersPerGroup = 32;
    Config.MaxClustersPerGroup = 32;
    FNanoMeshAsset Cards;
    EXPECT(Builder.BuildClusterHierarchy(In, Config, Cards));
    EXPECT(Cards.LodCount == 1 && Cards.Indices.size() == Indices.size());
    Config.bSimplifyOpenEdges = true;
    EXPECT(Builder.BuildClusterHierarchy(In, Config, Cards));
    EXPECT(Cards.LodCount > 1 && FNanoMeshCodec::Validate(Cards));
    for (const auto& Cluster : Cards.Clusters)
    {
        EXPECT(Cluster.SelfError < Cluster.ParentError);
        if (Cluster.GroupId != KNanoMeshInvalidGroup)
            EXPECT(Cards.Groups.at(Cluster.GroupId).MaxParentError == Cluster.ParentError);
        if (Cluster.GeneratingGroupId != KNanoMeshInvalidGroup)
            EXPECT(Cards.Groups.at(Cluster.GeneratingGroupId).MaxParentError == Cluster.SelfError);
        const auto Corners = std::span(Cards.Indices).subspan(Cluster.FirstIndex, Cluster.IndexCount);
        std::vector<Index> Used(Corners.begin(), Corners.end());
        std::sort(Used.begin(), Used.end());
        EXPECT(static_cast<std::size_t>(std::unique(Used.begin(), Used.end()) - Used.begin())
               <= Config.MaxClusterVertices);
    }
    for (const auto& C : Surface.Clusters)
    {
        for (Index Id : {C.GroupId, C.GeneratingGroupId})
        {
            if (Id == KNanoMeshInvalidGroup) continue;
            const auto& Bound = Surface.Groups.at(Id).Bounds;
            for (auto V : std::span(Surface.Indices).subspan(C.FirstIndex, C.IndexCount))
                EXPECT((Surface.Positions.at(V) - Bound.Center).Length() <= Bound.Radius + 1.e-6f);
        }
    }
    Builder.SelectCut(Cards, .001f, Ref);
    std::array<float,2> Area{};
    Index Count = 0;
    for (const auto Slot : Ref)
    {
        const auto& Cluster = Cards.Clusters[Slot];
        Count += Cluster.IndexCount;
        for (Index I = 0; I < Cluster.IndexCount; I += 3)
        {
            FVec3 P[3];
            for (Index K = 0; K < 3; ++K)
            {
                const auto Id = Cards.Indices[Cluster.FirstIndex + I + K];
                P[K] = Cards.Positions[Id];
                const auto& Tex = Cards.UV0[Id];
                EXPECT(std::abs(Tex.X - (P[K].X - 16.f)) < 1.e-4f);
                EXPECT(std::abs(Tex.Y - (P[K].Y > 2.f ? P[K].Y - 4.f : P[K].Y)) < 1.e-4f);
            }
            const float Signed = (P[1]-P[0]).Cross(P[2]-P[0]).Z;
            EXPECT(Signed > 0.f);
            Area[P[0].Y > 2.f ? 1u : 0u] += .5f * Signed;
        }
    }
    EXPECT(Count < Indices.size());
    EXPECT(std::abs(Area[0] - 1.f) < 1.e-4f && std::abs(Area[1] - 1.f) < 1.e-4f);
    std::size_t NextCount = 0;
    for (const auto& C : Cards.Clusters) if (C.LodLevel == 1) NextCount += C.IndexCount;
    EXPECT(NextCount > 0 && NextCount < Indices.size());
    Config.MinLevelReduction = static_cast<float>(double(Indices.size() - NextCount) / double(Indices.size()));
    EXPECT(Builder.BuildClusterHierarchy(In, Config, Cards) && Cards.LodCount > 1);
    Config.MinLevelReduction = std::nextafter(Config.MinLevelReduction, 1.f);
    EXPECT(Builder.BuildClusterHierarchy(In, Config, Cards) && Cards.LodCount == 1);
    Config.MinLevelReduction = 1.f;
    EXPECT(Builder.BuildClusterHierarchy(In, Config, Cards) && Cards.LodCount == 1);
    {
        const float F = std::numeric_limits<float>::max();
        const std::array Points{FVec3{F,0,0},FVec3{F,1,0},FVec3{F,0,1},FVec3{-F,0,0}};
        const std::array<Index,3> Face{0,1,2};
        const FNanoMeshBuildInput Huge{Points, {}, {}, Face, "Nano.Range", {}};
        EXPECT(!Builder.BuildClusterHierarchy(Huge, Config, Cards) && !Cards.IsValid());
    }
    Config.MinLevelReduction = std::numeric_limits<float>::quiet_NaN();
    EXPECT(!Builder.BuildClusterHierarchy(In, Config, Cards) && !Cards.IsValid());
}
