// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <SpatialAccel/ISpatialAccel.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace Maho::SpatialDetail
{

/// @brief Stack-backed traversal stack avoiding heap allocations in hot queries (falls back to heap if > 128 deep).
template <typename T, std::size_t InlineCap = 128>
class TSmallStack
{
public:
    void Push(const T& Value)
    {
        if (InlineSize < InlineCap && Overflow.empty())
        {
            InlineBuf[InlineSize++] = Value;
        }
        else
        {
            Overflow.push_back(Value);
        }
    }

    [[nodiscard]] bool Empty() const noexcept { return InlineSize == 0 && Overflow.empty(); }

    [[nodiscard]] T Pop() noexcept
    {
        if (!Overflow.empty())
        {
            T Val = Overflow.back();
            Overflow.pop_back();
            return Val;
        }
        return InlineBuf[--InlineSize];
    }

private:
    std::array<T, InlineCap> InlineBuf{};
    std::size_t              InlineSize = 0;
    std::vector<T>           Overflow;
};

class CDynamicFatAabbTree final : public ISpatialIndex
{
public:
    explicit CDynamicFatAabbTree(const FSpatialIndexDesc& InDesc, std::string InName)
        : Name(std::move(InName))
        , Dimension(InDesc.Dimension)
        , FatMargin((std::isfinite(InDesc.LooseMarginHint) && InDesc.LooseMarginHint >= 0.0f) ? InDesc.LooseMarginHint : 0.25f)
        , DisplacementScale((std::isfinite(InDesc.LookAheadHint) && InDesc.LookAheadHint >= 0.0f) ? InDesc.LookAheadHint : 2.0f)
    {
        const std::uint32_t Cap = std::max<std::uint32_t>(InDesc.InitialCapacity, 16u);
        Nodes.reserve(Cap * 2u);
        Slots.reserve(Cap);
        LiveLeafNodes.reserve(Cap);
    }

    [[nodiscard]] std::string_view GetName() const noexcept override { return Name; }
    [[nodiscard]] ESpaceDimType    GetDimension() const noexcept override { return Dimension; }

    FSpatialProxyHandle Insert(const FAabb3& RawBounds, std::uint64_t UserData,
        std::uint64_t LayerBits) override
    {
        const FAabb3 Exact = NormalizeBounds(RawBounds);
        if (!Exact.IsValid())
        {
            return KInvalidSpatialProxy;
        }

        const FAabb3 Fat = ExpandFat(Exact, FVec3{});
        if (!Fat.IsValid())
        {
            return KInvalidSpatialProxy;
        }

        const std::uint32_t NodeIdx = AllocateNode();
        if (NodeIdx == KNullNode)
        {
            return KInvalidSpatialProxy;
        }

        std::uint32_t SlotIdx = 0;
        if (!FreeSlots.empty())
        {
            SlotIdx = FreeSlots.back();
            FreeSlots.pop_back();
        }
        else
        {
            if (Slots.size() >= static_cast<std::size_t>(KNullNode - 1u))
            {
                FreeNode(NodeIdx);
                return KInvalidSpatialProxy;
            }
            SlotIdx = static_cast<std::uint32_t>(Slots.size());
            Slots.emplace_back();
        }

        FProxySlot& Slot = Slots[SlotIdx];
        Slot.NodeIndex   = NodeIdx;
        Slot.bAlive      = true;
        const FSpatialProxyHandle Handle{ SlotIdx, Slot.Generation };

        FNode& N         = Nodes[NodeIdx];
        N.ExactBounds    = Exact;
        N.FatBounds      = Fat;
        N.UserData       = UserData;
        N.LayerBits      = LayerBits;
        N.ProxyHandle    = Handle;
        N.Parent         = KNullNode;
        N.Left           = KNullNode;
        N.Right          = KNullNode;
        N.Height         = 0;
        N.bAlive         = true;
        N.LiveListIndex  = static_cast<std::uint32_t>(LiveLeafNodes.size());
        LiveLeafNodes.push_back(NodeIdx);

        InsertLeaf(NodeIdx);
        ++LiveCount;
        return Handle;
    }

    ESpatialUpdateResult Update(FSpatialProxyHandle Handle, const FAabb3& RawBounds) override
    {
        const std::uint32_t NodeIdx = ResolveNode(Handle);
        if (NodeIdx == KNullNode)
        {
            return ESpatialUpdateResult::InvalidHandleOrBounds;
        }

        const FAabb3 NewExact = NormalizeBounds(RawBounds);
        if (!NewExact.IsValid())
        {
            return ESpatialUpdateResult::InvalidHandleOrBounds;
        }

        FNode& N = Nodes[NodeIdx];
        const FVec3 Displacement = NewExact.Center() - N.ExactBounds.Center();
        if (ContainsBox(N.FatBounds, NewExact))
        {
            N.ExactBounds = NewExact;
            ++UpdatesSkippedByLoose;
            return ESpatialUpdateResult::SkippedNoReinsert;
        }

        const FAabb3 NewFat = ExpandFat(NewExact, Displacement);
        if (!NewFat.IsValid())
        {
            return ESpatialUpdateResult::InvalidHandleOrBounds;
        }

        RemoveLeaf(NodeIdx);
        Nodes[NodeIdx].ExactBounds = NewExact;
        Nodes[NodeIdx].FatBounds = NewFat;
        InsertLeaf(NodeIdx);
        ++StructuralUpdates;
        return ESpatialUpdateResult::Reinserted;
    }

    bool SetLayerBits(FSpatialProxyHandle Handle, std::uint64_t LayerBits) override
    {
        const std::uint32_t NodeIdx = ResolveNode(Handle);
        if (NodeIdx == KNullNode) { return false; }
        Nodes[NodeIdx].LayerBits = LayerBits;
        return true;
    }

    bool Remove(FSpatialProxyHandle Handle) override
    {
        const std::uint32_t NodeIdx = ResolveNode(Handle);
        if (NodeIdx == KNullNode)
        {
            return false;
        }

        RemoveLeaf(NodeIdx);

        // Swap-remove from LiveLeafNodes in O(1).
        const std::uint32_t ListIdx = Nodes[NodeIdx].LiveListIndex;
        const std::uint32_t LastIdx = static_cast<std::uint32_t>(LiveLeafNodes.size() - 1u);
        if (ListIdx != LastIdx)
        {
            const std::uint32_t MovedNode = LiveLeafNodes[LastIdx];
            LiveLeafNodes[ListIdx]        = MovedNode;
            Nodes[MovedNode].LiveListIndex = ListIdx;
        }
        LiveLeafNodes.pop_back();

        FreeNode(NodeIdx);

        FProxySlot& Slot = Slots[Handle.Index];
        Slot.bAlive      = false;
        Slot.NodeIndex   = KNullNode;
        ++Slot.Generation;
        if (Slot.Generation == 0) { Slot.Generation = 1; }
        FreeSlots.push_back(Handle.Index);

        --LiveCount;
        ++RemovalVersion;
        return true;
    }

    void Clear() override
    {
        for (std::uint32_t I = 0; I < Slots.size(); ++I)
        {
            if (Slots[I].bAlive)
            {
                Slots[I].bAlive    = false;
                Slots[I].NodeIndex = KNullNode;
                ++Slots[I].Generation;
                if (Slots[I].Generation == 0) { Slots[I].Generation = 1; }
                FreeSlots.push_back(I);
            }
        }
        Nodes.clear();
        FreeNodes.clear();
        LiveLeafNodes.clear();
        Root                  = KNullNode;
        ++RemovalVersion;
        LiveCount             = 0;
        UpdatesSkippedByLoose = 0;
        StructuralUpdates     = 0;
        OriginShifts          = 0;
    }

    [[nodiscard]] bool IsValid(FSpatialProxyHandle Handle) const noexcept override
    {
        return ResolveNode(Handle) != KNullNode;
    }

    [[nodiscard]] bool GetBounds(FSpatialProxyHandle Handle, FAabb3& OutBounds) const noexcept override
    {
        const std::uint32_t NodeIdx = ResolveNode(Handle);
        if (NodeIdx == KNullNode) { return false; }
        OutBounds = Nodes[NodeIdx].ExactBounds;
        return true;
    }

    [[nodiscard]] bool GetUserData(FSpatialProxyHandle Handle, std::uint64_t& OutUserData) const noexcept override
    {
        const std::uint32_t NodeIdx = ResolveNode(Handle);
        if (NodeIdx == KNullNode) { return false; }
        OutUserData = Nodes[NodeIdx].UserData;
        return true;
    }

    bool ShiftOrigin(const FVec3d& OriginDelta) override
    {
        if (!OriginDelta.IsFinite())
        {
            return false;
        }
        const FVec3d Effective = (Dimension == ESpaceDimType::Space2D)
            ? FVec3d{ OriginDelta.X, OriginDelta.Y, 0.0 }
            : OriginDelta;

        const auto ShiftBox = [&](const FAabb3& B, FAabb3& Out) noexcept -> bool
        {
            Out.Min = {
                static_cast<float>(static_cast<double>(B.Min.X) - Effective.X),
                static_cast<float>(static_cast<double>(B.Min.Y) - Effective.Y),
                static_cast<float>(static_cast<double>(B.Min.Z) - Effective.Z)
            };
            Out.Max = {
                static_cast<float>(static_cast<double>(B.Max.X) - Effective.X),
                static_cast<float>(static_cast<double>(B.Max.Y) - Effective.Y),
                static_cast<float>(static_cast<double>(B.Max.Z) - Effective.Z)
            };
            return Out.IsValid();
        };

        // Pre-validate so partial shift never poisons tree.
        for (const FNode& N : Nodes)
        {
            if (!N.bAlive) { continue; }
            FAabb3 TestFat{};
            if (!ShiftBox(N.FatBounds, TestFat)) { return false; }
            if (N.IsLeaf())
            {
                FAabb3 TestExact{};
                if (!ShiftBox(N.ExactBounds, TestExact)) { return false; }
            }
        }

        for (FNode& N : Nodes)
        {
            if (!N.bAlive) { continue; }
            (void)ShiftBox(N.FatBounds, N.FatBounds);
            if (N.IsLeaf())
            {
                (void)ShiftBox(N.ExactBounds, N.ExactBounds);
            }
        }
        ++OriginShifts;
        return true;
    }

    void QueryAabb(const FAabb3& RawQuery, std::vector<std::uint64_t>& OutUserData,
        std::uint64_t LayerMask) const override
    {
        OutUserData.clear();
        if (Root == KNullNode || LayerMask == 0) { return; }
        const FAabb3 Query = NormalizeBounds(RawQuery);
        if (!Query.IsValid()) { return; }

        TSmallStack<std::uint32_t> Stack;
        Stack.Push(Root);
        while (!Stack.Empty())
        {
            const FNode& N = Nodes[Stack.Pop()];
            if (!IntersectsBox(N.FatBounds, Query)) { continue; }
            if (N.IsLeaf())
            {
                if ((N.LayerBits & LayerMask) != 0 && IntersectsBox(N.ExactBounds, Query))
                {
                    OutUserData.push_back(N.UserData);
                }
            }
            else
            {
                if (N.Left != KNullNode)  { Stack.Push(N.Left); }
                if (N.Right != KNullNode) { Stack.Push(N.Right); }
            }
        }
        std::sort(OutUserData.begin(), OutUserData.end());
    }

    void QuerySphere(const FVec3& Center, float Radius, std::vector<std::uint64_t>& OutUserData,
        std::uint64_t LayerMask) const override
    {
        OutUserData.clear();
        if (Root == KNullNode || LayerMask == 0 || !Center.IsFinite() || !std::isfinite(Radius) || Radius < 0.0f)
        {
            return;
        }
        // Widen before squaring so finite float radii and distances retain their range.
        const double RadiusSq = static_cast<double>(Radius) * Radius;

        TSmallStack<std::uint32_t> Stack;
        Stack.Push(Root);
        while (!Stack.Empty())
        {
            const FNode& N = Nodes[Stack.Pop()];
            if (BoxDistanceSqToPoint(N.FatBounds, Center) > RadiusSq) { continue; }
            if (N.IsLeaf())
            {
                if ((N.LayerBits & LayerMask) != 0 && BoxDistanceSqToPoint(N.ExactBounds, Center) <= RadiusSq)
                {
                    OutUserData.push_back(N.UserData);
                }
            }
            else
            {
                if (N.Left != KNullNode)  { Stack.Push(N.Left); }
                if (N.Right != KNullNode) { Stack.Push(N.Right); }
            }
        }
        std::sort(OutUserData.begin(), OutUserData.end());
    }

    void QueryFrustum(const FFrustum& Frustum, std::vector<std::uint64_t>& OutUserData,
        std::uint64_t LayerMask) const override
    {
        OutUserData.clear();
        if (Root == KNullNode || LayerMask == 0) { return; }

        TSmallStack<std::uint32_t> Stack;
        Stack.Push(Root);
        while (!Stack.Empty())
        {
            const FNode& N = Nodes[Stack.Pop()];
            if (!Frustum.IntersectsAabb(N.FatBounds)) { continue; }
            if (N.IsLeaf())
            {
                if ((N.LayerBits & LayerMask) != 0 && Frustum.IntersectsAabb(N.ExactBounds))
                {
                    OutUserData.push_back(N.UserData);
                }
            }
            else
            {
                if (N.Left != KNullNode)  { Stack.Push(N.Left); }
                if (N.Right != KNullNode) { Stack.Push(N.Right); }
            }
        }
        std::sort(OutUserData.begin(), OutUserData.end());
    }

    bool QueryRay(const FRay3& RawRay, FSpatialHit& OutHit, std::uint64_t LayerMask) const override
    {
        OutHit = {};
        if (Root == KNullNode || LayerMask == 0) { return false; }

        FRay3 Ray = RawRay;
        if (Dimension == ESpaceDimType::Space2D)
        {
            Ray.Origin.Z    = 0.0f;
            Ray.Direction.Z = 0.0f;
        }
        if (!ValidateRay(Ray)) { return false; }

        const float DirLen = Ray.Direction.Length();
        bool  bHit   = false;
        float BestT  = Ray.TMax;

        TSmallStack<std::uint32_t> Stack;
        Stack.Push(Root);
        while (!Stack.Empty())
        {
            const FNode& N = Nodes[Stack.Pop()];
            float FatT = 0.0f;
            if (!RaySlab(Ray, N.FatBounds, BestT, FatT)) { continue; }

            if (N.IsLeaf())
            {
                if ((N.LayerBits & LayerMask) == 0) { continue; }
                float ExactT = 0.0f;
                if (RaySlab(Ray, N.ExactBounds, BestT, ExactT))
                {
                    if (!bHit || ExactT < BestT || (ExactT == BestT && N.ProxyHandle < OutHit.Handle))
                    {
                        bHit             = true;
                        BestT            = ExactT;
                        OutHit.Handle    = N.ProxyHandle;
                        OutHit.UserData  = N.UserData;
                        OutHit.LayerBits = N.LayerBits;
                        OutHit.ParamT    = ExactT;
                        OutHit.Distance  = ExactT * DirLen;
                    }
                }
            }
            else
            {
                float Lt = 0.0f, Rt = 0.0f;
                const bool bL = (N.Left != KNullNode) && RaySlab(Ray, Nodes[N.Left].FatBounds, BestT, Lt);
                const bool bR = (N.Right != KNullNode) && RaySlab(Ray, Nodes[N.Right].FatBounds, BestT, Rt);
                if (bL && bR)
                {
                    // Push farther child first so nearer child pops first and prunes BestT earlier.
                    if (Lt < Rt) { Stack.Push(N.Right); Stack.Push(N.Left); }
                    else         { Stack.Push(N.Left);  Stack.Push(N.Right); }
                }
                else if (bL) { Stack.Push(N.Left); }
                else if (bR) { Stack.Push(N.Right); }
            }
        }
        return bHit;
    }

    void QueryRayAll(const FRay3& RawRay, std::vector<FSpatialHit>& OutHits,
        std::uint64_t LayerMask) const override
    {
        OutHits.clear();
        if (Root == KNullNode || LayerMask == 0) { return; }

        FRay3 Ray = RawRay;
        if (Dimension == ESpaceDimType::Space2D)
        {
            Ray.Origin.Z    = 0.0f;
            Ray.Direction.Z = 0.0f;
        }
        if (!ValidateRay(Ray)) { return; }

        const float DirLen = Ray.Direction.Length();

        TSmallStack<std::uint32_t> Stack;
        Stack.Push(Root);
        while (!Stack.Empty())
        {
            const FNode& N = Nodes[Stack.Pop()];
            float FatT = 0.0f;
            if (!RaySlab(Ray, N.FatBounds, Ray.TMax, FatT)) { continue; }

            if (N.IsLeaf())
            {
                if ((N.LayerBits & LayerMask) == 0) { continue; }
                float ExactT = 0.0f;
                if (RaySlab(Ray, N.ExactBounds, Ray.TMax, ExactT))
                {
                    FSpatialHit Hit{};
                    Hit.Handle    = N.ProxyHandle;
                    Hit.UserData  = N.UserData;
                    Hit.LayerBits = N.LayerBits;
                    Hit.ParamT    = ExactT;
                    Hit.Distance  = ExactT * DirLen;
                    OutHits.push_back(Hit);
                }
            }
            else
            {
                if (N.Left != KNullNode)  { Stack.Push(N.Left); }
                if (N.Right != KNullNode) { Stack.Push(N.Right); }
            }
        }

        std::sort(OutHits.begin(), OutHits.end(),
            [](const FSpatialHit& A, const FSpatialHit& B) noexcept
            {
                return (A.ParamT != B.ParamT) ? (A.ParamT < B.ParamT) : (A.Handle < B.Handle);
            });
    }

    void QuerySelfPairs(std::vector<std::pair<std::uint64_t, std::uint64_t>>& OutPairs,
        std::uint64_t LayerMask) const override
    {
        OutPairs.clear();
        if (Root == KNullNode || LiveLeafNodes.size() < 2u || LayerMask == 0)
        {
            return;
        }

        TSmallStack<std::uint32_t> Stack;
        for (const std::uint32_t LeafIdx : LiveLeafNodes)
        {
            const FNode& A = Nodes[LeafIdx];
            if ((A.LayerBits & LayerMask) == 0) { continue; }

            Stack.Push(Root);
            while (!Stack.Empty())
            {
                const std::uint32_t Cur = Stack.Pop();
                const FNode& B = Nodes[Cur];
                if (!IntersectsBox(A.ExactBounds, B.FatBounds)) { continue; }
                if (B.IsLeaf())
                {
                    if (Cur <= LeafIdx) { continue; }
                    if ((B.LayerBits & LayerMask) == 0) { continue; }
                    if (A.UserData == B.UserData) { continue; }
                    if (IntersectsBox(A.ExactBounds, B.ExactBounds))
                    {
                        const std::uint64_t Lo = std::min(A.UserData, B.UserData);
                        const std::uint64_t Hi = std::max(A.UserData, B.UserData);
                        OutPairs.emplace_back(Lo, Hi);
                    }
                }
                else
                {
                    if (B.Left != KNullNode)  { Stack.Push(B.Left); }
                    if (B.Right != KNullNode) { Stack.Push(B.Right); }
                }
            }
        }

        std::sort(OutPairs.begin(), OutPairs.end());
        OutPairs.erase(std::unique(OutPairs.begin(), OutPairs.end()), OutPairs.end());
    }

    [[nodiscard]] bool ExportHierarchy(std::vector<FSpatialBvhNode>& Out) const noexcept override try
    {
        std::vector<FSpatialBvhNode> Values;
        if (Root != KNullNode)
        {
            const auto Count = std::uint64_t{LiveCount} * 2 - 1;
            if (Count > UINT32_MAX || Count > Values.max_size()) return false;
            Values.reserve(static_cast<std::size_t>(Count));
            struct FVisit { std::uint32_t Source, Parent; };
            std::vector<FVisit> Work{{Root, KNullNode}};
            while (!Work.empty())
            {
                const auto [Source, Parent] = Work.back();
                Work.pop_back();
                const auto Next = static_cast<std::uint32_t>(Values.size());
                if (Source == KNullNode)
                {
                    Values[Parent].End = Next;
                    continue;
                }
                const auto& N = Nodes[Source];
                if (N.IsLeaf())
                {
                    Values.push_back({N.ExactBounds, Next + 1, N.ProxyHandle, N.UserData, N.LayerBits});
                    continue;
                }
                Values.push_back({N.FatBounds});
                Work.push_back({KNullNode, Next});
                Work.push_back({N.Right, KNullNode});
                Work.push_back({N.Left, KNullNode});
            }
            if (Values.size() != Count) return false;
        }
        Out.swap(Values);
        return true;
    }
    catch (...) { return false; }

    [[nodiscard]] FSpatialIndexStats GetStats() const noexcept override
    {
        FSpatialIndexStats S{};
        S.RemovalVersion        = RemovalVersion;
        S.LiveCount             = LiveCount;
        S.InternalNodeCount     = (LiveCount > 1u) ? (LiveCount - 1u) : 0u;
        S.MaxDepth              = (Root != KNullNode) ? static_cast<std::uint32_t>(Nodes[Root].Height + 1) : 0u;
        S.UpdatesSkippedByLoose = UpdatesSkippedByLoose;
        S.StructuralUpdates     = StructuralUpdates;
        S.OriginShifts          = OriginShifts;
        return S;
    }

private:
    static constexpr std::uint32_t KNullNode = 0xFFFFFFFFu;

    struct FProxySlot
    {
        std::uint32_t Generation = 1;
        std::uint32_t NodeIndex  = KNullNode;
        bool          bAlive     = false;
    };

    struct FNode
    {
        FAabb3              ExactBounds{};
        FAabb3              FatBounds{};
        std::uint64_t       UserData      = 0;
        std::uint64_t       LayerBits     = 1;
        FSpatialProxyHandle ProxyHandle{};
        std::uint32_t       Parent        = KNullNode;
        std::uint32_t       Left          = KNullNode;
        std::uint32_t       Right         = KNullNode;
        std::uint32_t       LiveListIndex = 0;
        std::int32_t        Height        = 0;
        bool                bAlive        = false;

        [[nodiscard]] bool IsLeaf() const noexcept { return Left == KNullNode; }
    };

    [[nodiscard]] std::uint32_t ResolveNode(FSpatialProxyHandle Handle) const noexcept
    {
        if (!Handle.IsValid() || Handle.Index >= Slots.size()) { return KNullNode; }
        const FProxySlot& Slot = Slots[Handle.Index];
        if (!Slot.bAlive || Slot.Generation != Handle.Generation) { return KNullNode; }
        return Slot.NodeIndex;
    }

    [[nodiscard]] FAabb3 NormalizeBounds(const FAabb3& In) const noexcept
    {
        if (Dimension == ESpaceDimType::Space2D)
        {
            return FAabb3{ { In.Min.X, In.Min.Y, 0.0f }, { In.Max.X, In.Max.Y, 0.0f } };
        }
        return In;
    }

    [[nodiscard]] FAabb3 ExpandFat(const FAabb3& Exact, const FVec3& Displacement) const noexcept
    {
        FAabb3 Fat = Exact.Expanded(FatMargin);
        const FVec3 D = Displacement * DisplacementScale;
        if (D.X < 0.0f) { Fat.Min.X += D.X; } else { Fat.Max.X += D.X; }
        if (D.Y < 0.0f) { Fat.Min.Y += D.Y; } else { Fat.Max.Y += D.Y; }
        if (Dimension == ESpaceDimType::Space2D)
        {
            Fat.Min.Z = 0.0f;
            Fat.Max.Z = 0.0f;
        }
        else
        {
            if (D.Z < 0.0f) { Fat.Min.Z += D.Z; } else { Fat.Max.Z += D.Z; }
        }
        return Fat;
    }

    [[nodiscard]] bool IntersectsBox(const FAabb3& A, const FAabb3& B) const noexcept
    {
        if (Dimension == ESpaceDimType::Space2D)
        {
            return A.Min.X <= B.Max.X && A.Max.X >= B.Min.X
                && A.Min.Y <= B.Max.Y && A.Max.Y >= B.Min.Y;
        }
        return A.Intersects(B);
    }

    [[nodiscard]] bool ContainsBox(const FAabb3& Outer, const FAabb3& Inner) const noexcept
    {
        if (Dimension == ESpaceDimType::Space2D)
        {
            return Inner.Min.X >= Outer.Min.X && Inner.Max.X <= Outer.Max.X
                && Inner.Min.Y >= Outer.Min.Y && Inner.Max.Y <= Outer.Max.Y;
        }
        return Outer.Contains(Inner);
    }

    [[nodiscard]] float BoxCost(const FAabb3& Box) const noexcept
    {
        if (Dimension == ESpaceDimType::Space2D)
        {
            return 2.0f * ((Box.Max.X - Box.Min.X) + (Box.Max.Y - Box.Min.Y));
        }
        return Box.HalfSurfaceArea();
    }

    [[nodiscard]] double BoxDistanceSqToPoint(const FAabb3& Box, const FVec3& P) const noexcept
    {
        const double Dx = static_cast<double>(P.X) - std::clamp(P.X, Box.Min.X, Box.Max.X);
        const double Dy = static_cast<double>(P.Y) - std::clamp(P.Y, Box.Min.Y, Box.Max.Y);
        if (Dimension == ESpaceDimType::Space2D) { return Dx * Dx + Dy * Dy; }
        const double Dz = static_cast<double>(P.Z) - std::clamp(P.Z, Box.Min.Z, Box.Max.Z);
        return Dx * Dx + Dy * Dy + Dz * Dz;
    }

    [[nodiscard]] bool ValidateRay(const FRay3& Ray) const noexcept
    {
        if (!Ray.Origin.IsFinite() || !Ray.Direction.IsFinite()
            || !std::isfinite(Ray.TMin) || !std::isfinite(Ray.TMax)
            || Ray.TMax < Ray.TMin)
        {
            return false;
        }
        // Reject zero-direction rays so they never report phantom hits.
        return Ray.Direction.LengthSq() > 1e-24f;
    }

    [[nodiscard]] bool RaySlab(const FRay3& Ray, const FAabb3& Box, float MaxT, float& OutT) const noexcept
    {
        float T0 = Ray.TMin;
        float T1 = MaxT;
        const int Axes = (Dimension == ESpaceDimType::Space2D) ? 2 : 3;
        const float Orig[3] = { Ray.Origin.X, Ray.Origin.Y, Ray.Origin.Z };
        const float Dir[3]  = { Ray.Direction.X, Ray.Direction.Y, Ray.Direction.Z };
        const float BMin[3] = { Box.Min.X, Box.Min.Y, Box.Min.Z };
        const float BMax[3] = { Box.Max.X, Box.Max.Y, Box.Max.Z };

        for (int A = 0; A < Axes; ++A)
        {
            if (std::abs(Dir[A]) <= 1e-12f)
            {
                if (Orig[A] < BMin[A] || Orig[A] > BMax[A])
                {
                    return false;
                }
                continue;
            }
            const float Inv = 1.0f / Dir[A];
            float Near = (BMin[A] - Orig[A]) * Inv;
            float Far  = (BMax[A] - Orig[A]) * Inv;
            if (Near > Far) { std::swap(Near, Far); }
            T0 = std::max(T0, Near);
            T1 = std::min(T1, Far);
            if (T0 > T1) { return false; }
        }
        OutT = T0;
        return true;
    }

    [[nodiscard]] std::uint32_t AllocateNode()
    {
        if (!FreeNodes.empty())
        {
            const std::uint32_t Idx = FreeNodes.back();
            FreeNodes.pop_back();
            Nodes[Idx] = FNode{};
            return Idx;
        }
        if (Nodes.size() >= static_cast<std::size_t>(KNullNode - 1u))
        {
            return KNullNode;
        }
        const std::uint32_t Idx = static_cast<std::uint32_t>(Nodes.size());
        Nodes.emplace_back();
        return Idx;
    }

    void FreeNode(std::uint32_t Idx)
    {
        Nodes[Idx].bAlive = false;
        Nodes[Idx].Parent = KNullNode;
        Nodes[Idx].Left   = KNullNode;
        Nodes[Idx].Right  = KNullNode;
        FreeNodes.push_back(Idx);
    }

    void InsertLeaf(std::uint32_t LeafIdx)
    {
        if (Root == KNullNode)
        {
            Root                = LeafIdx;
            Nodes[Root].Parent  = KNullNode;
            return;
        }

        const FAabb3 LeafBox = Nodes[LeafIdx].FatBounds;
        std::uint32_t Cur    = Root;

        // Descend strictly to a leaf (or balanced internal node with height <= 1) to prevent height>=3 skew.
        while (!Nodes[Cur].IsLeaf())
        {
            const std::uint32_t L = Nodes[Cur].Left;
            const std::uint32_t R = Nodes[Cur].Right;

            const float Area             = BoxCost(Nodes[Cur].FatBounds);
            const FAabb3 Combined        = FAabb3::Union(Nodes[Cur].FatBounds, LeafBox);
            const float CombinedArea     = BoxCost(Combined);
            const float CostHere         = 2.0f * CombinedArea;
            const float InheritanceCost  = 2.0f * (CombinedArea - Area);

            const auto ChildCost = [&](std::uint32_t Child) noexcept -> float
            {
                const FAabb3 U = FAabb3::Union(LeafBox, Nodes[Child].FatBounds);
                if (Nodes[Child].IsLeaf())
                {
                    return BoxCost(U) + InheritanceCost;
                }
                return (BoxCost(U) - BoxCost(Nodes[Child].FatBounds)) + InheritanceCost;
            };

            const float CostL = ChildCost(L);
            const float CostR = ChildCost(R);

            // Allow early stop only when height <= 1 so AVL balance invariant |Diff| <= 2 holds.
            if (Nodes[Cur].Height <= 1 && CostHere < CostL && CostHere < CostR)
            {
                break;
            }
            Cur = (CostL < CostR) ? L : R;
        }

        const std::uint32_t Sibling   = Cur;
        const std::uint32_t OldParent = Nodes[Sibling].Parent;
        const std::uint32_t NewParent = AllocateNode();

        Nodes[NewParent].Parent    = OldParent;
        Nodes[NewParent].FatBounds = FAabb3::Union(LeafBox, Nodes[Sibling].FatBounds);
        Nodes[NewParent].Height    = Nodes[Sibling].Height + 1;
        Nodes[NewParent].Left      = Sibling;
        Nodes[NewParent].Right     = LeafIdx;
        Nodes[NewParent].bAlive    = true;

        Nodes[Sibling].Parent = NewParent;
        Nodes[LeafIdx].Parent = NewParent;

        if (OldParent != KNullNode)
        {
            if (Nodes[OldParent].Left == Sibling) { Nodes[OldParent].Left  = NewParent; }
            else                                  { Nodes[OldParent].Right = NewParent; }
        }
        else
        {
            Root = NewParent;
        }

        RefitUpwards(NewParent);
    }

    void RemoveLeaf(std::uint32_t LeafIdx)
    {
        if (LeafIdx == Root)
        {
            Root = KNullNode;
            return;
        }

        const std::uint32_t Parent      = Nodes[LeafIdx].Parent;
        const std::uint32_t GrandParent = Nodes[Parent].Parent;
        const std::uint32_t Sibling     = (Nodes[Parent].Left == LeafIdx) ? Nodes[Parent].Right : Nodes[Parent].Left;

        if (GrandParent != KNullNode)
        {
            if (Nodes[GrandParent].Left == Parent) { Nodes[GrandParent].Left  = Sibling; }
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
        Nodes[LeafIdx].Parent = KNullNode;
    }

    void RefitUpwards(std::uint32_t Idx)
    {
        while (Idx != KNullNode)
        {
            Idx = Balance(Idx);
            const std::uint32_t L = Nodes[Idx].Left;
            const std::uint32_t R = Nodes[Idx].Right;
            Nodes[Idx].Height     = 1 + std::max(Nodes[L].Height, Nodes[R].Height);
            Nodes[Idx].FatBounds  = FAabb3::Union(Nodes[L].FatBounds, Nodes[R].FatBounds);
            Idx = Nodes[Idx].Parent;
        }
    }

    std::uint32_t Balance(std::uint32_t AIdx)
    {
        FNode& A = Nodes[AIdx];
        if (A.IsLeaf() || A.Height < 2)
        {
            return AIdx;
        }

        const std::uint32_t BIdx = A.Left;
        const std::uint32_t CIdx = A.Right;
        const std::int32_t  Diff = Nodes[CIdx].Height - Nodes[BIdx].Height;

        if (Diff > 1)
        {
            FNode& C = Nodes[CIdx];
            const std::uint32_t FIdx = C.Left;
            const std::uint32_t GIdx = C.Right;

            C.Left   = AIdx;
            C.Parent = A.Parent;
            A.Parent = CIdx;
            if (C.Parent != KNullNode)
            {
                if (Nodes[C.Parent].Left == AIdx) { Nodes[C.Parent].Left  = CIdx; }
                else                              { Nodes[C.Parent].Right = CIdx; }
            }
            else
            {
                Root = CIdx;
            }

            if (Nodes[FIdx].Height > Nodes[GIdx].Height)
            {
                C.Right = FIdx;
                A.Right = GIdx;
                Nodes[GIdx].Parent = AIdx;
                A.FatBounds = FAabb3::Union(Nodes[BIdx].FatBounds, Nodes[GIdx].FatBounds);
                A.Height    = 1 + std::max(Nodes[BIdx].Height, Nodes[GIdx].Height);
                C.FatBounds = FAabb3::Union(A.FatBounds, Nodes[FIdx].FatBounds);
                C.Height    = 1 + std::max(A.Height, Nodes[FIdx].Height);
            }
            else
            {
                C.Right = GIdx;
                A.Right = FIdx;
                Nodes[FIdx].Parent = AIdx;
                A.FatBounds = FAabb3::Union(Nodes[BIdx].FatBounds, Nodes[FIdx].FatBounds);
                A.Height    = 1 + std::max(Nodes[BIdx].Height, Nodes[FIdx].Height);
                C.FatBounds = FAabb3::Union(A.FatBounds, Nodes[GIdx].FatBounds);
                C.Height    = 1 + std::max(A.Height, Nodes[GIdx].Height);
            }
            return CIdx;
        }

        if (Diff < -1)
        {
            FNode& B = Nodes[BIdx];
            const std::uint32_t DIdx = B.Left;
            const std::uint32_t EIdx = B.Right;

            B.Left   = AIdx;
            B.Parent = A.Parent;
            A.Parent = BIdx;
            if (B.Parent != KNullNode)
            {
                if (Nodes[B.Parent].Left == AIdx) { Nodes[B.Parent].Left  = BIdx; }
                else                              { Nodes[B.Parent].Right = BIdx; }
            }
            else
            {
                Root = BIdx;
            }

            if (Nodes[DIdx].Height > Nodes[EIdx].Height)
            {
                B.Right = DIdx;
                A.Left  = EIdx;
                Nodes[EIdx].Parent = AIdx;
                A.FatBounds = FAabb3::Union(Nodes[CIdx].FatBounds, Nodes[EIdx].FatBounds);
                A.Height    = 1 + std::max(Nodes[CIdx].Height, Nodes[EIdx].Height);
                B.FatBounds = FAabb3::Union(A.FatBounds, Nodes[DIdx].FatBounds);
                B.Height    = 1 + std::max(A.Height, Nodes[DIdx].Height);
            }
            else
            {
                B.Right = EIdx;
                A.Left  = DIdx;
                Nodes[DIdx].Parent = AIdx;
                A.FatBounds = FAabb3::Union(Nodes[CIdx].FatBounds, Nodes[DIdx].FatBounds);
                A.Height    = 1 + std::max(Nodes[CIdx].Height, Nodes[DIdx].Height);
                B.FatBounds = FAabb3::Union(A.FatBounds, Nodes[EIdx].FatBounds);
                B.Height    = 1 + std::max(A.Height, Nodes[EIdx].Height);
            }
            return BIdx;
        }

        return AIdx;
    }

    std::string                Name;
    ESpaceDimType              Dimension         = ESpaceDimType::Space3D;
    float                      FatMargin         = 0.25f;
    float                      DisplacementScale = 2.0f;
    std::vector<FNode>         Nodes;
    std::vector<std::uint32_t> FreeNodes;
    std::vector<FProxySlot>    Slots;
    std::vector<std::uint32_t> FreeSlots;
    std::vector<std::uint32_t> LiveLeafNodes;
    std::uint32_t              Root                  = KNullNode;
    std::uint32_t              LiveCount             = 0;
    std::uint64_t              RemovalVersion        = 0;
    std::uint64_t              UpdatesSkippedByLoose = 0;
    std::uint64_t              StructuralUpdates     = 0;
    std::uint64_t              OriginShifts          = 0;
};

} // namespace Maho::SpatialDetail
