// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <SpatialAccel/ISpatialAccel.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace Maho::SpatialDetail
{

class CDynamicFatAabbTree final : public ISpatialTree
{
public:
    CDynamicFatAabbTree(ESpaceDimType InDimension, const FSpatialFatAabbConfig& InConfig, std::string InName)
        : Dimension(InDimension)
        , Config(InConfig)
        , Name(std::move(InName))
    {
        if (!std::isfinite(Config.FatMargin) || Config.FatMargin < 0.0f)
        {
            Config.FatMargin = 0.25f;
        }
        if (!std::isfinite(Config.DisplacementScale) || Config.DisplacementScale < 0.0f)
        {
            Config.DisplacementScale = 2.0f;
        }
    }

    [[nodiscard]] std::string_view GetName() const noexcept override { return Name; }
    [[nodiscard]] ESpaceDimType    GetDimension() const noexcept override { return Dimension; }

    std::uint32_t Insert(const FAabb3& RawBounds, std::uint64_t UserData) override
    {
        const FAabb3 Exact = NormalizeBounds(RawBounds);
        if (!Exact.IsValid())
        {
            return KSpatialInvalidHandle;
        }

        const std::uint32_t Leaf = AllocateNode();
        FNode& N        = Nodes[Leaf];
        N.ExactBounds   = Exact;
        N.FatBounds     = ExpandFat(Exact, FVec3{});
        N.UserData      = UserData;
        N.Height        = 0;
        N.bAlive        = true;
        N.Parent        = KNullNode;
        N.Left          = KNullNode;
        N.Right         = KNullNode;

        InsertLeaf(Leaf);
        ++LiveCount;
        ++StructuralUpdates;
        return Leaf;
    }

    bool Update(std::uint32_t ProxyId, const FAabb3& RawBounds) override
    {
        if (ProxyId >= Nodes.size() || !Nodes[ProxyId].bAlive || !Nodes[ProxyId].IsLeaf())
        {
            return false;
        }
        const FAabb3 Exact = NormalizeBounds(RawBounds);
        if (!Exact.IsValid())
        {
            return false;
        }

        FNode& N = Nodes[ProxyId];
        const FVec3 Displacement = Exact.Center() - N.ExactBounds.Center();
        N.ExactBounds = Exact;

        if (N.FatBounds.Contains(Exact))
        {
            ++UpdatesSkippedByFat;
            return false;
        }

        RemoveLeaf(ProxyId);
        N.FatBounds = ExpandFat(Exact, Displacement * Config.DisplacementScale);
        InsertLeaf(ProxyId);
        ++StructuralUpdates;
        return true;
    }

    bool Remove(std::uint32_t ProxyId) override
    {
        if (ProxyId >= Nodes.size() || !Nodes[ProxyId].bAlive || !Nodes[ProxyId].IsLeaf())
        {
            return false;
        }
        RemoveLeaf(ProxyId);
        FreeNode(ProxyId);
        --LiveCount;
        ++StructuralUpdates;
        return true;
    }

    void Clear() override
    {
        Nodes.clear();
        FreeList.clear();
        Root      = KNullNode;
        LiveCount = 0;
    }

    void ShiftOrigin(const FVec3& OriginDelta) override
    {
        if (!OriginDelta.IsFinite())
        {
            return;
        }
        const FVec3 Shift = (Dimension == ESpaceDimType::Space2D)
            ? FVec3{ OriginDelta.X, OriginDelta.Y, 0.0f }
            : OriginDelta;
        for (FNode& N : Nodes)
        {
            if (!N.bAlive)
            {
                continue;
            }
            N.ExactBounds.Min -= Shift;
            N.ExactBounds.Max -= Shift;
            N.FatBounds.Min   -= Shift;
            N.FatBounds.Max   -= Shift;
        }
        ++OriginShifts;
    }

    void QueryAabb(const FAabb3& RawQuery, std::vector<std::uint64_t>& OutUserData) const override
    {
        OutUserData.clear();
        if (Root == KNullNode)
        {
            return;
        }
        const FAabb3 Query = NormalizeBounds(RawQuery);
        if (!Query.IsValid())
        {
            return;
        }

        std::vector<std::uint32_t> Stack;
        Stack.reserve(64);
        Stack.push_back(Root);

        while (!Stack.empty())
        {
            const std::uint32_t Idx = Stack.back();
            Stack.pop_back();
            const FNode& N = Nodes[Idx];
            if (!Overlaps(N.FatBounds, Query))
            {
                continue;
            }
            if (N.IsLeaf())
            {
                if (Overlaps(N.ExactBounds, Query))
                {
                    OutUserData.push_back(N.UserData);
                }
            }
            else
            {
                if (N.Left != KNullNode)  { Stack.push_back(N.Left); }
                if (N.Right != KNullNode) { Stack.push_back(N.Right); }
            }
        }
        std::sort(OutUserData.begin(), OutUserData.end());
    }

    void QuerySphere(const FVec3& Center, float Radius, std::vector<std::uint64_t>& OutUserData) const override
    {
        OutUserData.clear();
        if (Root == KNullNode || !Center.IsFinite() || !(Radius >= 0.0f) || !std::isfinite(Radius))
        {
            return;
        }
        const float RadiusSq = Radius * Radius;
        const FVec3 Ext{ Radius, Radius, (Dimension == ESpaceDimType::Space2D) ? 0.0f : Radius };
        const FAabb3 Broad{ Center - Ext, Center + Ext };

        std::vector<std::uint32_t> Stack;
        Stack.reserve(64);
        Stack.push_back(Root);

        while (!Stack.empty())
        {
            const std::uint32_t Idx = Stack.back();
            Stack.pop_back();
            const FNode& N = Nodes[Idx];
            if (!Overlaps(N.FatBounds, Broad) || DistanceSqToBox(N.FatBounds, Center) > RadiusSq)
            {
                continue;
            }
            if (N.IsLeaf())
            {
                if (DistanceSqToBox(N.ExactBounds, Center) <= RadiusSq)
                {
                    OutUserData.push_back(N.UserData);
                }
            }
            else
            {
                if (N.Left != KNullNode)  { Stack.push_back(N.Left); }
                if (N.Right != KNullNode) { Stack.push_back(N.Right); }
            }
        }
        std::sort(OutUserData.begin(), OutUserData.end());
    }

    bool QueryRay(const FRay3& Ray, FSpatialHit& OutHit) const override
    {
        OutHit = FSpatialHit{};
        if (Root == KNullNode || !Ray.Origin.IsFinite() || !Ray.Direction.IsFinite()
            || Ray.TMax < Ray.TMin)
        {
            return false;
        }

        float BestT = Ray.TMax;
        bool  bHit  = false;

        std::vector<std::pair<std::uint32_t, float>> Stack;
        Stack.reserve(64);

        const float RootT = RaySlab(Ray, Nodes[Root].FatBounds, BestT);
        if (RootT < 0.0f)
        {
            return false;
        }
        Stack.emplace_back(Root, RootT);

        while (!Stack.empty())
        {
            const auto [Idx, Entry] = Stack.back();
            Stack.pop_back();
            if (Entry > BestT)
            {
                continue;
            }
            const FNode& N = Nodes[Idx];
            if (N.IsLeaf())
            {
                const float ExactT = RaySlab(Ray, N.ExactBounds, BestT);
                if (ExactT >= 0.0f && (!bHit || ExactT < BestT || (ExactT == BestT && Idx < OutHit.ProxyId)))
                {
                    BestT           = ExactT;
                    OutHit.ProxyId  = Idx;
                    OutHit.UserData = N.UserData;
                    OutHit.Distance = ExactT;
                    bHit            = true;
                }
            }
            else
            {
                const float TL = (N.Left != KNullNode)  ? RaySlab(Ray, Nodes[N.Left].FatBounds, BestT)  : -1.0f;
                const float TR = (N.Right != KNullNode) ? RaySlab(Ray, Nodes[N.Right].FatBounds, BestT) : -1.0f;
                if (TL >= 0.0f && TR >= 0.0f)
                {
                    if (TL <= TR)
                    {
                        Stack.emplace_back(N.Right, TR);
                        Stack.emplace_back(N.Left, TL);
                    }
                    else
                    {
                        Stack.emplace_back(N.Left, TL);
                        Stack.emplace_back(N.Right, TR);
                    }
                }
                else if (TL >= 0.0f)
                {
                    Stack.emplace_back(N.Left, TL);
                }
                else if (TR >= 0.0f)
                {
                    Stack.emplace_back(N.Right, TR);
                }
            }
        }
        return bHit;
    }

    void QuerySelfPairs(std::vector<std::pair<std::uint64_t, std::uint64_t>>& OutPairs) const override
    {
        OutPairs.clear();
        if (Root == KNullNode)
        {
            return;
        }
        std::vector<std::uint32_t> Stack;
        Stack.reserve(64);

        for (std::uint32_t Leaf = 0; Leaf < Nodes.size(); ++Leaf)
        {
            const FNode& A = Nodes[Leaf];
            if (!A.bAlive || !A.IsLeaf())
            {
                continue;
            }
            Stack.clear();
            Stack.push_back(Root);
            while (!Stack.empty())
            {
                const std::uint32_t Idx = Stack.back();
                Stack.pop_back();
                const FNode& B = Nodes[Idx];
                if (!Overlaps(A.ExactBounds, B.FatBounds))
                {
                    continue;
                }
                if (B.IsLeaf())
                {
                    if (Leaf < Idx && Overlaps(A.ExactBounds, B.ExactBounds))
                    {
                        const std::uint64_t Lo = std::min(A.UserData, B.UserData);
                        const std::uint64_t Hi = std::max(A.UserData, B.UserData);
                        OutPairs.emplace_back(Lo, Hi);
                    }
                }
                else
                {
                    if (B.Left != KNullNode)  { Stack.push_back(B.Left); }
                    if (B.Right != KNullNode) { Stack.push_back(B.Right); }
                }
            }
        }
        std::sort(OutPairs.begin(), OutPairs.end());
        OutPairs.erase(std::unique(OutPairs.begin(), OutPairs.end()), OutPairs.end());
    }

    [[nodiscard]] FSpatialTreeStats GetStats() const noexcept override
    {
        FSpatialTreeStats S{};
        S.LiveCount           = LiveCount;
        S.NodeCount           = static_cast<std::uint32_t>(Nodes.size() - FreeList.size());
        S.MaxDepth            = (Root != KNullNode) ? static_cast<std::uint32_t>(Nodes[Root].Height + 1) : 0u;
        S.UpdatesSkippedByFat = UpdatesSkippedByFat;
        S.StructuralUpdates   = StructuralUpdates;
        S.OriginShifts        = OriginShifts;
        return S;
    }

private:
    static constexpr std::uint32_t KNullNode = 0xFFFFFFFFu;

    struct FNode
    {
        FAabb3        ExactBounds{};
        FAabb3        FatBounds{};
        std::uint64_t UserData = 0;
        std::uint32_t Parent   = KNullNode;
        std::uint32_t Left     = KNullNode;
        std::uint32_t Right    = KNullNode;
        std::int32_t  Height   = -1;
        bool          bAlive   = false;

        [[nodiscard]] bool IsLeaf() const noexcept { return Left == KNullNode; }
    };

    [[nodiscard]] FAabb3 NormalizeBounds(const FAabb3& B) const noexcept
    {
        if (Dimension == ESpaceDimType::Space2D)
        {
            return { { B.Min.X, B.Min.Y, 0.0f }, { B.Max.X, B.Max.Y, 0.0f } };
        }
        return B;
    }

    [[nodiscard]] FAabb3 ExpandFat(const FAabb3& Exact, const FVec3& Displacement) const noexcept
    {
        const float Mz = (Dimension == ESpaceDimType::Space2D) ? 0.0f : Config.FatMargin;
        FAabb3 Fat{
            { Exact.Min.X - Config.FatMargin, Exact.Min.Y - Config.FatMargin, Exact.Min.Z - Mz },
            { Exact.Max.X + Config.FatMargin, Exact.Max.Y + Config.FatMargin, Exact.Max.Z + Mz }
        };
        if (Displacement.X < 0.0f) { Fat.Min.X += Displacement.X; } else { Fat.Max.X += Displacement.X; }
        if (Displacement.Y < 0.0f) { Fat.Min.Y += Displacement.Y; } else { Fat.Max.Y += Displacement.Y; }
        if (Dimension != ESpaceDimType::Space2D)
        {
            if (Displacement.Z < 0.0f) { Fat.Min.Z += Displacement.Z; } else { Fat.Max.Z += Displacement.Z; }
        }
        return Fat;
    }

    [[nodiscard]] float CostOf(const FAabb3& B) const noexcept
    {
        if (Dimension == ESpaceDimType::Space2D)
        {
            return 2.0f * ((B.Max.X - B.Min.X) + (B.Max.Y - B.Min.Y));
        }
        return 2.0f * B.HalfSurfaceArea();
    }

    [[nodiscard]] bool Overlaps(const FAabb3& A, const FAabb3& B) const noexcept
    {
        if (Dimension == ESpaceDimType::Space2D)
        {
            return A.Min.X <= B.Max.X && A.Max.X >= B.Min.X
                && A.Min.Y <= B.Max.Y && A.Max.Y >= B.Min.Y;
        }
        return A.Intersects(B);
    }

    [[nodiscard]] float DistanceSqToBox(const FAabb3& B, const FVec3& P) const noexcept
    {
        const float Dx = (P.X < B.Min.X) ? (B.Min.X - P.X) : ((P.X > B.Max.X) ? (P.X - B.Max.X) : 0.0f);
        const float Dy = (P.Y < B.Min.Y) ? (B.Min.Y - P.Y) : ((P.Y > B.Max.Y) ? (P.Y - B.Max.Y) : 0.0f);
        if (Dimension == ESpaceDimType::Space2D)
        {
            return Dx * Dx + Dy * Dy;
        }
        const float Dz = (P.Z < B.Min.Z) ? (B.Min.Z - P.Z) : ((P.Z > B.Max.Z) ? (P.Z - B.Max.Z) : 0.0f);
        return Dx * Dx + Dy * Dy + Dz * Dz;
    }

    [[nodiscard]] float RaySlab(const FRay3& Ray, const FAabb3& Box, float TMax) const noexcept
    {
        constexpr float KEps = 1e-12f;
        float T0 = Ray.TMin;
        float T1 = TMax;
        const int Axes = (Dimension == ESpaceDimType::Space2D) ? 2 : 3;

        const float Origin[3] = { Ray.Origin.X, Ray.Origin.Y, Ray.Origin.Z };
        const float Dir[3]    = { Ray.Direction.X, Ray.Direction.Y, Ray.Direction.Z };
        const float BMin[3]   = { Box.Min.X, Box.Min.Y, Box.Min.Z };
        const float BMax[3]   = { Box.Max.X, Box.Max.Y, Box.Max.Z };

        for (int A = 0; A < Axes; ++A)
        {
            if (std::abs(Dir[A]) <= KEps)
            {
                if (Origin[A] < BMin[A] || Origin[A] > BMax[A])
                {
                    return -1.0f;
                }
                continue;
            }
            const float Inv = 1.0f / Dir[A];
            float NearT = (BMin[A] - Origin[A]) * Inv;
            float FarT  = (BMax[A] - Origin[A]) * Inv;
            if (NearT > FarT) { std::swap(NearT, FarT); }
            T0 = std::max(T0, NearT);
            T1 = std::min(T1, FarT);
            if (T0 > T1)
            {
                return -1.0f;
            }
        }
        return (T0 <= T1) ? T0 : -1.0f;
    }

    std::uint32_t AllocateNode()
    {
        if (!FreeList.empty())
        {
            const std::uint32_t Idx = FreeList.back();
            FreeList.pop_back();
            Nodes[Idx] = FNode{};
            return Idx;
        }
        const std::uint32_t Idx = static_cast<std::uint32_t>(Nodes.size());
        Nodes.push_back(FNode{});
        return Idx;
    }

    void FreeNode(std::uint32_t Idx)
    {
        Nodes[Idx].bAlive = false;
        Nodes[Idx].Height = -1;
        Nodes[Idx].Parent = KNullNode;
        Nodes[Idx].Left   = KNullNode;
        Nodes[Idx].Right  = KNullNode;
        FreeList.push_back(Idx);
    }

    void InsertLeaf(std::uint32_t Leaf)
    {
        if (Root == KNullNode)
        {
            Root               = Leaf;
            Nodes[Leaf].Parent = KNullNode;
            return;
        }

        const FAabb3 LeafBox = Nodes[Leaf].FatBounds;
        std::uint32_t Index  = Root;
        while (!Nodes[Index].IsLeaf())
        {
            const std::uint32_t Left  = Nodes[Index].Left;
            const std::uint32_t Right = Nodes[Index].Right;

            const float Area         = CostOf(Nodes[Index].FatBounds);
            const FAabb3 Combined    = FAabb3::Union(Nodes[Index].FatBounds, LeafBox);
            const float CombinedArea = CostOf(Combined);
            const float Cost         = 2.0f * CombinedArea;
            const float Inheritance  = 2.0f * (CombinedArea - Area);

            auto ChildCost = [&](std::uint32_t Child) -> float
            {
                const FAabb3 U = FAabb3::Union(LeafBox, Nodes[Child].FatBounds);
                return Nodes[Child].IsLeaf()
                    ? (CostOf(U) + Inheritance)
                    : ((CostOf(U) - CostOf(Nodes[Child].FatBounds)) + Inheritance);
            };

            const float CostL = ChildCost(Left);
            const float CostR = ChildCost(Right);
            if (Cost < CostL && Cost < CostR)
            {
                break;
            }
            Index = (CostL < CostR) ? Left : Right;
        }

        const std::uint32_t Sibling   = Index;
        const std::uint32_t OldParent = Nodes[Sibling].Parent;
        const std::uint32_t NewParent = AllocateNode();
        Nodes[NewParent].Parent    = OldParent;
        Nodes[NewParent].FatBounds = FAabb3::Union(LeafBox, Nodes[Sibling].FatBounds);
        Nodes[NewParent].Height    = Nodes[Sibling].Height + 1;
        Nodes[NewParent].bAlive    = true;
        Nodes[NewParent].Left      = Sibling;
        Nodes[NewParent].Right     = Leaf;

        Nodes[Sibling].Parent = NewParent;
        Nodes[Leaf].Parent    = NewParent;

        if (OldParent != KNullNode)
        {
            if (Nodes[OldParent].Left == Sibling) { Nodes[OldParent].Left = NewParent; }
            else                                  { Nodes[OldParent].Right = NewParent; }
        }
        else
        {
            Root = NewParent;
        }

        RefitUpwards(NewParent);
    }

    void RemoveLeaf(std::uint32_t Leaf)
    {
        if (Leaf == Root)
        {
            Root = KNullNode;
            return;
        }
        const std::uint32_t Parent      = Nodes[Leaf].Parent;
        const std::uint32_t GrandParent = Nodes[Parent].Parent;
        const std::uint32_t Sibling     = (Nodes[Parent].Left == Leaf) ? Nodes[Parent].Right : Nodes[Parent].Left;

        if (GrandParent != KNullNode)
        {
            if (Nodes[GrandParent].Left == Parent) { Nodes[GrandParent].Left = Sibling; }
            else                                   { Nodes[GrandParent].Right = Sibling; }
            Nodes[Sibling].Parent = GrandParent;
            FreeNode(Parent);
            RefitUpwards(GrandParent);
        }
        else
        {
            Root                  = Sibling;
            Nodes[Sibling].Parent = KNullNode;
            FreeNode(Parent);
        }
        Nodes[Leaf].Parent = KNullNode;
    }

    void RefitUpwards(std::uint32_t Index)
    {
        while (Index != KNullNode)
        {
            Index = Balance(Index);
            const std::uint32_t Left  = Nodes[Index].Left;
            const std::uint32_t Right = Nodes[Index].Right;
            Nodes[Index].Height    = 1 + std::max(Nodes[Left].Height, Nodes[Right].Height);
            Nodes[Index].FatBounds = FAabb3::Union(Nodes[Left].FatBounds, Nodes[Right].FatBounds);
            Index = Nodes[Index].Parent;
        }
    }

    std::uint32_t Balance(std::uint32_t IA)
    {
        FNode& A = Nodes[IA];
        if (A.IsLeaf() || A.Height < 2)
        {
            return IA;
        }
        const std::uint32_t IB = A.Left;
        const std::uint32_t IC = A.Right;
        const std::int32_t Diff = Nodes[IC].Height - Nodes[IB].Height;

        if (Diff > 1)
        {
            const std::uint32_t IF = Nodes[IC].Left;
            const std::uint32_t IG = Nodes[IC].Right;

            Nodes[IC].Left   = IA;
            Nodes[IC].Parent = A.Parent;
            A.Parent         = IC;

            if (Nodes[IC].Parent != KNullNode)
            {
                if (Nodes[Nodes[IC].Parent].Left == IA) { Nodes[Nodes[IC].Parent].Left = IC; }
                else                                    { Nodes[Nodes[IC].Parent].Right = IC; }
            }
            else
            {
                Root = IC;
            }

            if (Nodes[IF].Height > Nodes[IG].Height)
            {
                Nodes[IC].Right  = IF;
                A.Right          = IG;
                Nodes[IG].Parent = IA;
                A.FatBounds      = FAabb3::Union(Nodes[IB].FatBounds, Nodes[IG].FatBounds);
                Nodes[IC].FatBounds = FAabb3::Union(A.FatBounds, Nodes[IF].FatBounds);
                A.Height         = 1 + std::max(Nodes[IB].Height, Nodes[IG].Height);
                Nodes[IC].Height = 1 + std::max(A.Height, Nodes[IF].Height);
            }
            else
            {
                Nodes[IC].Right  = IG;
                A.Right          = IF;
                Nodes[IF].Parent = IA;
                A.FatBounds      = FAabb3::Union(Nodes[IB].FatBounds, Nodes[IF].FatBounds);
                Nodes[IC].FatBounds = FAabb3::Union(A.FatBounds, Nodes[IG].FatBounds);
                A.Height         = 1 + std::max(Nodes[IB].Height, Nodes[IF].Height);
                Nodes[IC].Height = 1 + std::max(A.Height, Nodes[IG].Height);
            }
            return IC;
        }

        if (Diff < -1)
        {
            const std::uint32_t ID = Nodes[IB].Left;
            const std::uint32_t IE = Nodes[IB].Right;

            Nodes[IB].Left   = IA;
            Nodes[IB].Parent = A.Parent;
            A.Parent         = IB;

            if (Nodes[IB].Parent != KNullNode)
            {
                if (Nodes[Nodes[IB].Parent].Left == IA) { Nodes[Nodes[IB].Parent].Left = IB; }
                else                                    { Nodes[Nodes[IB].Parent].Right = IB; }
            }
            else
            {
                Root = IB;
            }

            if (Nodes[ID].Height > Nodes[IE].Height)
            {
                Nodes[IB].Right  = ID;
                A.Left           = IE;
                Nodes[IE].Parent = IA;
                A.FatBounds      = FAabb3::Union(Nodes[IC].FatBounds, Nodes[IE].FatBounds);
                Nodes[IB].FatBounds = FAabb3::Union(A.FatBounds, Nodes[ID].FatBounds);
                A.Height         = 1 + std::max(Nodes[IC].Height, Nodes[IE].Height);
                Nodes[IB].Height = 1 + std::max(A.Height, Nodes[ID].Height);
            }
            else
            {
                Nodes[IB].Right  = IE;
                A.Left           = ID;
                Nodes[ID].Parent = IA;
                A.FatBounds      = FAabb3::Union(Nodes[IC].FatBounds, Nodes[ID].FatBounds);
                Nodes[IB].FatBounds = FAabb3::Union(A.FatBounds, Nodes[IE].FatBounds);
                A.Height         = 1 + std::max(Nodes[IC].Height, Nodes[ID].Height);
                Nodes[IB].Height = 1 + std::max(A.Height, Nodes[IE].Height);
            }
            return IB;
        }

        return IA;
    }

    ESpaceDimType              Dimension;
    FSpatialFatAabbConfig      Config;
    std::string                Name;
    std::vector<FNode>         Nodes;
    std::vector<std::uint32_t> FreeList;
    std::uint32_t              Root                = KNullNode;
    std::uint32_t              LiveCount           = 0;
    std::uint64_t              UpdatesSkippedByFat = 0;
    std::uint64_t              StructuralUpdates   = 0;
    std::uint64_t              OriginShifts        = 0;
};

} // namespace Maho::SpatialDetail
