// Copyright (c) 2026 Maho Engine contributors.
#pragma once

// Include with GPUDrivenTests.cpp's grid fixture. Compare against a full
// reverse preorder scan, independently of the parent links or page directory.
void TestIncrementalHierarchyRefit(ISpatialAccelService& Spatial)
{
    const auto Grid = BuildScene(EScene::Grid);
    const auto Base = BuildHierarchy(Grid, Spatial);
    constexpr auto Page = TSceneRows<FCandidate>::PageSize;
    const auto Count = Grid->Candidates.size();
    EXPECT(Base && Count > 4*Page && Base->Topology->Parents.size() == Base->Nodes.size());
    EXPECT(Base->Topology->Parents.front() == UINT32_MAX);
    const auto Original = *Base->Storage;
    const auto Check = [&](const std::shared_ptr<const FScene>& Scene, const auto& Prior)
    {
        const auto Next = BuildHierarchy(Scene, Spatial, Prior);
        EXPECT(Next && Next->Scene == Scene && Next->Topology == Prior->Topology);
        auto Reference = *Prior->Storage;
        std::vector<bool> Dirty(Reference.size());
        std::size_t Moved = 0;
        for (std::size_t I = 0; I < Count; ++I)
        {
            const auto& A = Prior->Scene->Candidates[I];
            const auto& B = Scene->Candidates[I];
            bool Different = false;
            for (unsigned Axis = 0; Axis < 3; ++Axis)
                Different |= A.Center[Axis] != B.Center[Axis] || A.HalfSize[Axis] != B.HalfSize[Axis];
            if (!Different) continue;
            ++Moved;
            const auto Leaf = Next->Topology->Leaves[I];
            const auto Box = FAabb3::FromCenterExtent({B.Center[0], B.Center[1], B.Center[2]},
                {B.HalfSize[0], B.HalfSize[1], B.HalfSize[2]});
            Reference[Leaf].Min = {Box.Min.X, Box.Min.Y, Box.Min.Z};
            Reference[Leaf].Max = {Box.Max.X, Box.Max.Y, Box.Max.Z};
            Dirty[Leaf] = true;
        }
        std::size_t Active = 0;
        for (std::size_t I = Reference.size(); I-- > 0;)
        {
            auto& N = Reference[I];
            if (N.Candidate != UINT32_MAX) continue;
            const auto LeftIndex = I+1, RightIndex = std::size_t{Reference[LeftIndex].End};
            EXPECT(Base->Topology->Parents[LeftIndex] == I && Base->Topology->Parents[RightIndex] == I);
            if (!Dirty[LeftIndex] && !Dirty[RightIndex]) continue;
            ++Active;
            for (unsigned Axis = 0; Axis < 3; ++Axis)
            {
                const auto Min = std::min(Reference[LeftIndex].Min[Axis], Reference[RightIndex].Min[Axis]);
                const auto Max = std::max(Reference[LeftIndex].Max[Axis], Reference[RightIndex].Max[Axis]);
                if (N.Min[Axis] != Min || N.Max[Axis] != Max) Dirty[I] = true;
                N.Min[Axis] = Min;
                N.Max[Axis] = Max;
            }
        }
        EXPECT(Next->Refit.ChangedLeaves == Moved);
        EXPECT(Next->Refit.InternalVisits == (Next->Refit.Dense ? Count-1 : Active));
        EXPECT(Next->Nodes.size() == Reference.size());
        EXPECT(!std::memcmp(Next->Nodes.data(), Reference.data(), Next->Nodes.size_bytes()));
        EXPECT((Next->Storage == Prior->Storage) == (Moved == 0));
        return Next;
    };

    // Three distinct pages, several instances, and a pair of adjacent
    // sections. Check a branched history and a skipped publication too.
    auto Sparse = std::make_shared<FScene>(*Grid);
    Sparse->Candidates.EditPage(0)[0].Center[0] += 3.f;
    Sparse->Candidates.EditPage(0)[1].Center[0] += 3.f;
    Sparse->Candidates.EditPage(1)[0].HalfSize[1] += .5f;
    Sparse->Candidates.EditPage(3)[5].Center[2] -= 2.f;
    const auto A = Check(Sparse, Base);
    EXPECT(!A->Refit.Dense && A->Refit.ChangedLeaves == 4 && A->Refit.ComparedRows == 3*Page);
    EXPECT(A->Refit.InternalVisits > 0 && A->Refit.InternalVisits < Count-1);
    auto Metadata = std::make_shared<FScene>(*Grid);
    Metadata->Candidates.EditPage(0)[0].VisibilityMask ^= 1u;
    const auto B = Check(Metadata, Base);
    EXPECT(B->Refit.ComparedRows == Page && !B->Refit.InternalVisits);
    const auto C = Check(Metadata, A);
    EXPECT(C->Refit.ChangedLeaves == 4);
    // Release a sibling, not the parent. Its bounds differ from the
    // source. Holding just Storage must also prevent recycling.
    auto Sibling = Check(Sparse, C);
    auto Held = Sibling->Storage;
    Sibling.reset();
    const auto Fresh = Check(Sparse, C);
    EXPECT(Fresh->Refit.CopiedBytes == Fresh->Nodes.size_bytes());
    Held.reset();
    const auto Recycled = Check(Grid, Fresh);
    EXPECT(Recycled->Refit.CopiedBytes > 0 && Recycled->Refit.CopiedBytes < Fresh->Nodes.size_bytes());
    EXPECT(!std::memcmp(Recycled->Nodes.data(), C->Nodes.data(), C->Nodes.size_bytes()));
    std::printf("GPUDriven refit cold_bytes=%zu recycled_bytes=%zu\n",
                Fresh->Refit.CopiedBytes, Recycled->Refit.CopiedBytes);
    const auto Shared = Check(std::make_shared<FScene>(*Grid), Base);
    EXPECT(!Shared->Refit.ComparedRows);

    auto Reordered = std::make_shared<FScene>(*Grid);
    std::swap(Reordered->Candidates.front(), Reordered->Candidates.back());
    const auto D = Check(Reordered, Base);
    EXPECT(D->Refit.ChangedLeaves == 2 && D->Refit.ComparedRows == Count);
    auto Dense = std::make_shared<FScene>(*Grid);
    for (auto& Candidate : Dense->Candidates) Candidate.Center[2] += 10.f;
    const auto E = Check(Dense, D);
    EXPECT(E->Refit.Dense && E->Refit.ChangedLeaves == Count);
    auto Invalid = std::make_shared<FScene>(*Grid);
    Invalid->Candidates.back().HalfSize[0] = -1.f;
    EXPECT(!BuildHierarchy(Invalid, Spatial, E));
    Check(Grid, E);
    EXPECT(!std::memcmp(Base->Nodes.data(), Original.data(), Base->Nodes.size_bytes()));

    auto Smaller = std::make_shared<FScene>(*Grid);
    Smaller->Candidates.resize(Count-3);
    const auto Removed = BuildHierarchy(Smaller, Spatial, Base);
    EXPECT(Removed && Removed->Topology != Base->Topology && Removed->Topology->Leaves.size() == Count-3);
    const auto Added = BuildHierarchy(Grid, Spatial, Removed);
    EXPECT(Added && Added->Topology != Removed->Topology && Added->Topology->Leaves.size() == Count);
    Check(Sparse, Added);
    std::printf("GPUDriven incremental refit rows=%zu compared=%u changed=%u sparse_internal=%u "
                "dense_internal=%u shared_compared=%u copy_bytes=%zu\n",
        Count, A->Refit.ComparedRows, A->Refit.ChangedLeaves, A->Refit.InternalVisits,
        E->Refit.InternalVisits, Shared->Refit.ComparedRows, A->Nodes.size_bytes());
}

void TestIncrementalHierarchyRefit()
{
    auto Spatial = GetSpatialAccelService();
    EXPECT(Spatial);
    TestIncrementalHierarchyRefit(*Spatial);
}
