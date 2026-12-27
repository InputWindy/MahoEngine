// Adapted from Maho2 VirtualShadowMap (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include "Projection.h"
#include <StreamingCore/PageAllocator.h>

namespace Maho::VirtualShadow::Detail
{
// Projected receiver bounds against a minimum-depth reverse-Z pyramid.
// At most a 4x4 block is needed. Missing/coarse coverage cannot reject.
inline bool Cull(const FReceiver& R, std::span<const FDepthLevel> Hzb)
{
    if (R.NearestDepth == 0) return false;
    const auto& V = R.ScreenRect;
    for (const auto& L : Hzb)
    {
        const auto Index = [](float Coord, unsigned Dim)
        {
            return std::min(Dim-1u,static_cast<unsigned>(Coord*double(Dim)));
        };
        const auto X = Index(V[0],L.Width), Y = Index(V[1],L.Height);
        const auto MaxX = Index(V[2],L.Width), MaxY = Index(V[3],L.Height);
        if (MaxX-X >= 4 || MaxY-Y >= 4) continue;
        for (auto J=Y; J<=MaxY; ++J)
            for (auto I=X; I<=MaxX; ++I)
            {
                const float D = L.Farthest[std::size_t{J}*L.Width+I];
                if (!(R.NearestDepth < D && D <= 1.f)) return false;
            }
        return true;
    }
    return false;
}

using FMarks = std::map<std::uint32_t,FPage>;

inline bool Mark(FMarks& Marks, const FShadowProjection& P, const FShaderFloat3& Point,
                 const FRequest& R, unsigned Limit)
{
    const auto V = Project(P.WorldToShadowUv,Point);
    if (!Finite(V)) return false;
    if (V[3] <= 0 || V[0]<0 || V[0]>V[3] || V[1]<0 || V[1]>V[3] || V[2]<0 || V[2]>V[3]) return true;
    std::uint32_t Mip = 0;
    if (!(P.Meta[3]&ClipmapBit) && R.ReceiverMasks)
    {
        const auto Pixel = std::max(Distance(Point,P.LightParams)*R.PixelScale, 1.e-4f);
        const float Footprint = Pixel * P.ShadowViewToClip[0] / V[3] * float(Resolution);
        if (!std::isfinite(Footprint)) return false;
        Mip = static_cast<unsigned>(std::clamp(std::log2(std::max(Footprint,1.f))
                     + P.Params[0]+P.Params[1], 0.f, float(Mips-1)));
    }
    const auto Dim = RootPages>>Mip;
    const auto Texel = [&](float N) { return std::min(Dim*PageSize-1u,static_cast<unsigned>(N/V[3]*(Dim*PageSize))); };
    const auto U = Texel(V[0]), W = Texel(V[1]);
    const auto X = U/PageSize, Y = W/PageSize;
    const auto D = R.Dilation;
    for (auto J=Y>D ? Y-D : 0u; J<=std::min(Dim-1,Y+D); ++J)
        for (auto I=X>D ? X-D : 0u; I<=std::min(Dim-1,X+D); ++I)
        {
            const auto Address = P.Meta[0] + Offset(Mip) + J*Dim + I;
            auto& Page = Marks[Address];
            if (Marks.size() > Limit) return false;
            Page.Address = Address;
            Page.Mip = Mip;
            if (R.ReceiverMasks && I==X && J==Y)
            {
                const auto Q = ((W>>6)&1u)*2u + ((U>>6)&1u);
                const auto Cell = ((W>>4)&3u)*4u + ((U>>4)&3u);
                Page.Mask[Q] |= 1u << Cell;
            }
        }
    return true;
}

inline bool MarkReceivers(const FRequest& R, FSnapshot& S, FStats& Stats, unsigned Limit)
{
    for (const auto& L : R.Occlusion)
        if (!L.Width || !L.Height || std::uint64_t{L.Width}*L.Height != L.Farthest.size()) return false;
    for (const auto& B : R.Invalidate)
    {
        if (!Finite(B.Min) || !Finite(B.Max)) return false;
        for (unsigned I=0; I<3; ++I) if (B.Min[I] > B.Max[I]) return false;
    }
    FMarks Marks;
    if (R.Receivers.size()>UINT32_MAX) return false;
    for (const auto& Receiver : R.Receivers)
    {
        const auto& Point = Receiver.Position;
        const auto& Rect = Receiver.ScreenRect;
        if (!Finite(Point) || !(Receiver.NearestDepth >= 0 && Receiver.NearestDepth <= 1)
            || (Receiver.NearestDepth > 0 && (!Finite(Rect) || !(0<=Rect[0] && Rect[0]<=Rect[2] && Rect[2]<=1
            && 0<=Rect[1] && Rect[1]<=Rect[3] && Rect[3]<=1)))) return false;
        if (Cull(Receiver,R.Occlusion)) { ++Stats.Occluded; continue; }
        if (R.Sun)
        {
            const auto& Base = S.Lights.front();
            const float DistanceRatio = Distance(Point,Base.LightParams) / R.Sun->NearRadius;
            const float Level = std::log2(std::max(1.e-8f,DistanceRatio)) + Base.Params[0] + Base.Params[1];
            if (!std::isfinite(Level)) return false;
            const auto Index = static_cast<unsigned>(std::clamp(Level,0.f,float(R.Sun->Levels-1)));
            if (!Mark(Marks,S.Lights[Index],Point,R,Limit)) return false;
        }
        for (std::size_t I=0; I<R.LocalLights.size(); ++I)
        {
            const auto Count = R.LocalLights[I].Type == ELocal::Point ? 6u : 1u;
            const auto Base = S.LocalIndices[I]-1u;
            if (Distance(Point,S.Lights[Base].LightParams) > R.LocalLights[I].Radius) continue;
            for (unsigned F=0; F<Count; ++F)
                if (!Mark(Marks,S.Lights[Base+F],Point,R,Limit)) return false;
        }
    }
    Stats.Requested = static_cast<unsigned>(Marks.size());
    S.Pages.reserve(Marks.size());
    for (const auto& Item : Marks) S.Pages.push_back(Item.second);
    return true;
}

// Key by the exact page transform. This remains stable for a page shared
// across clipmap scrolls. A changed light, depth range or projection index
// cannot silently reuse unrelated depth. No hash collision is accepted.
using FKey = std::tuple<std::uint32_t, std::uint32_t, FShaderMatrix4>;
struct FResident
{
    FKey Key{};
    std::uint64_t Revision = 0;
};

struct FPageCache
{
    Streaming::FBinaryHeapPageAllocator Allocator;
    std::map<FKey,unsigned> Mapping;
    std::vector<FResident> Slots;
    std::uint64_t Serial = 0;

    void Reset(const FConfig& Config)
    {
        Mapping.clear();
        Serial = 0;
        Slots.assign(Config.PoolPagesXY*Config.PoolPagesXY, {});
        Allocator.Initialize(static_cast<unsigned>(Slots.size()), Config.RetainGraphs);
    }

    bool Plan(const FConfig& Config, const FRequest& R, FSnapshot& S,
              std::vector<FShaderMatrix4>& Draws, FStats& Stats)
    {
        if (++Serial >= (1ull<<56)) return false;
        if (!R.Invalidate.empty())
            for (auto& Slot : Slots)
            {
                if (!Slot.Revision) continue;
                for (const auto& B : R.Invalidate)
                    if (Intersects(std::get<2>(Slot.Key),B))
                    {
                        Slot.Revision = 0;
                        ++Stats.Invalidated;
                        break;
                    }
            }
        std::vector<FKey> Keys;
        Keys.reserve(S.Pages.size());
        // Touch the entire resident working set first. A miss must never
        // evict a requested hit merely because it sorts earlier by address.
        for (const auto& Page : S.Pages)
        {
            const unsigned Light = Page.Address/TableStride, Dim = RootPages>>Page.Mip;
            const auto Coord = Page.Address%TableStride - Offset(Page.Mip);
            const auto M = PageMatrix(S.Lights[Light].WorldToShadowUv, Dim, Coord%Dim, Coord/Dim);
            if (!Finite(M)) return false;
            const auto& Key = Keys.emplace_back(Light,Page.Mip,M);
            if (const auto It=Mapping.find(Key); It!=Mapping.end()) Allocator.Touch(It->second,Serial,Page.Mip);
        }
        for (unsigned I=0; I<S.Pages.size(); ++I)
        {
            auto& Page = S.Pages[I];
            const auto& Key = Keys[I];
            const auto It = Mapping.find(Key);
            unsigned Slot;
            if (It != Mapping.end()) Slot = It->second;
            else
            {
                Slot = Allocator.Allocate(Page.Mip,Serial,Page.Address);
                if (Slot == Streaming::KPageAllocatorInvalidPage) return false;
                const auto Erased = Mapping.erase(Slots[Slot].Key);
                Stats.Evicted += static_cast<unsigned>(Erased);
                Slots[Slot] = {Key,0};
                if (!Mapping.emplace(Key,Slot).second) return false;
            }
            auto& Resident = Slots[Slot];
            const bool Reuse = R.Revision && R.Revision == Resident.Revision;
            if (Reuse) ++Stats.Reused;
            else
            {
                S.Physical.push_back(Slot);
                Draws.push_back(std::get<2>(Key));
                Resident.Revision = R.Revision;
                ++Stats.Drawn;
            }
            Page.Entry = 0xc8000000u | (Reuse ? 1u<<26 : 0u) | (Slot%Config.PoolPagesXY)
                | ((Slot/Config.PoolPagesXY)<<10);
            Page.Flags = Reuse ? 1u : 1u | (R.Revision ? 4u : 2u);
        }
        Stats.Resident = static_cast<unsigned>(Mapping.size());
        return true;
    }
};
} // namespace Maho::VirtualShadow::Detail
