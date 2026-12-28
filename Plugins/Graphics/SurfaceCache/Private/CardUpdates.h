// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <SurfaceCache/SurfaceCache.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <numeric>
#include <tuple>

namespace Maho::SurfaceCache::Detail
{
// Only inputs used by the current relight shader belong here. No graph handles,
// project spans or camera pointers survive a declaration.
struct FIllumination
{
    FShaderFloat3 ToSun{}, Sun{};
    FShaderMatrix4 Projection{};
    float Sky{}, Bias{}, Bounce{}, Distance{}, Tolerance{};
    bool Projected{};
    std::uint64_t ShadowRevision{};

    explicit FIllumination(const FRequest& R) noexcept
        : Sun(R.SunRadiance), Sky(R.SkyScale), Bounce(R.Bounce)
    {
        if (Sun!=FShaderFloat3{})
        {
            ToSun=R.ToSun;
            if (R.SunDepth.IsValid())
            {
                Projected=true;
                Projection=R.WorldToShadowUv;
                ShadowRevision=R.SunDepthRevision;
                Bias=R.ShadowBias;
            }
        }
        if (Bounce>0)
        {
            Distance=R.BounceDistance;
            Tolerance=R.DepthTolerance;
        }
    }
    bool operator==(const FIllumination&) const noexcept = default;
};

template<class T>
bool SameSnapshot(const std::shared_ptr<const T>& A,const std::shared_ptr<const T>& B) noexcept
{
    return A==B && !A.owner_before(B) && !B.owner_before(A);
}

struct FCardHistory
{
    std::shared_ptr<const FCapture> Capture;
    std::shared_ptr<const FSky> Sky;
    TLayers<FRHITextureHandle> Textures{};
    FIllumination Global;
    std::vector<FLight> Lights;
    std::vector<unsigned> Age; // zero = current, otherwise accepted updates deferred
    unsigned Cursor{};

    explicit FCardHistory(const FRequest& R) : Capture(R.Capture), Sky(R.Sky), Global(R)
    {
        if (R.Resident) Textures=R.Resident->Textures;
        if (!R.Lights.empty()) Lights.assign(R.Lights.begin(),R.Lights.end());
    }
};

// Use the current capture's immutable object lookup for both the old and new
// light volumes. Moving and removing a light must also darken its old receivers.
inline void DirtyLight(const FCapture& A,const FLight& L,std::vector<unsigned>& Age)
{
    if (L.Radiance==FShaderFloat3{}) return;
    const auto Mark=[&](unsigned Object)
    {
        const auto& O=A.Objects[Object].Meta;
        for (unsigned I=O[2]; I<O[2]+O[1]; ++I)
        {
            if (Age[I]) continue;
            const auto& C=A.Cards[I];
            bool Outside=false;
            for (unsigned K=0; K<3; ++K)
            {
                // Enclose every possible position reconstructed by TRelight.
                const double Radius=std::abs(double(C.WorldAxisXExtentX[K]))*C.WorldAxisXExtentX[3]
                    +std::abs(double(C.WorldAxisYExtentY[K]))*C.WorldAxisYExtentY[3]
                    +std::abs(double(C.WorldAxisZ[K]))*C.CenterExtentZ[3]+L.Radius;
                const double Margin=(Radius+std::abs(double(C.WorldOrigin[K])))*1.e-5;
                if (std::abs(double(L.Position[K])-C.WorldOrigin[K])>Radius+Margin) { Outside=true; break; }
            }
            if (!Outside) Age[I]=1;
        }
    };
    if (!A.Lookup.Nodes())
    {
        for (unsigned I=0;I<A.Objects.size();++I) Mark(I);
        return;
    }
    const auto N=A.Lookup.Nodes();
    const auto Tree=A.Lookup.Packet().subspan(A.Objects.size()*(sizeof(FSurfaceCardSet)/4));
    const auto Ids=Tree.subspan(8ull*N);
    for (unsigned I=0;I<N;)
    {
        const auto* Node=Tree.data()+8*I;
        bool Outside=false;
        for (unsigned K=0;K<3;++K)
        {
            const auto P=double(L.Position[K]), R=double(L.Radius)*1.00001;
            if (P+R<std::bit_cast<float>(Node[K]) || P-R>std::bit_cast<float>(Node[K+4])) Outside=true;
        }
        if (Outside) { I=Node[3]; continue; }
        if (Node[7])
        {
            const auto First=Node[7]-1;
            for (auto J=First;J<First+8 && J<Ids.size();++J) Mark(Ids[J]);
        }
        ++I;
    }
}

inline bool SelectCards(const FRequest& R,const FCardHistory* Last,FCardHistory& Next,
                        unsigned Budget,std::vector<unsigned>& Order,FOutput& Out)
{
    const auto& A=*R.Capture;
    const auto N=unsigned(A.Cards.size());
    std::vector<unsigned> Hits;
    if (!R.Feedback.empty() && (!R.FeedbackSource || !R.FeedbackSource.use_count())) return false;
    if (!R.Feedback.empty() && SameSnapshot(R.FeedbackSource,R.Capture))
    {
        Hits.resize(N);
        for (const auto& V : R.Feedback)
        {
            if (V.Card>=N || V.Hits>UINT32_MAX-Hits[V.Card]) return false;
            Hits[V.Card]+=V.Hits;
        }
    }
    // Changed storage, capture layout or sky texture requires a complete
    // initialization. A tiled relight must never sample a previous bake.
    const bool Cold=!Last || Last->Textures!=Next.Textures || !SameSnapshot(Last->Capture,Next.Capture)
        || !SameSnapshot(Last->Sky,Next.Sky);
    if (Cold)
    {
        Order.resize(N);
        std::iota(Order.begin(),Order.end(),0u);
        Out.InvalidatedCards=N;
    }
    else
    {
        auto& Age=Next.Age;
        Next.Cursor=Last->Cursor;
        const bool All=Last->Global!=Next.Global || (Next.Global.Projected && !Next.Global.ShadowRevision);
        const bool LightsChanged=Last->Lights!=Next.Lights;
        if (!All && !LightsChanged && Last->Age.empty() && (!Budget || R.Bounce==0))
        {
            Out.Update=EUpdate::ReadOnly;
            return true;
        }
        Age=Last->Age;
        Age.resize(N);
        for (auto& V : Age) if (V) ++V;
        if (All)
        {
            for (auto& V : Age) if (!V) V=1;
        }
        else if (LightsChanged)
        {
            for (std::size_t I=0;I<(std::max)(Last->Lights.size(),Next.Lights.size());++I)
            {
                if (I<Last->Lights.size() && I<Next.Lights.size() && Last->Lights[I]==Next.Lights[I]) continue;
                if (I<Last->Lights.size()) DirtyLight(A,Last->Lights[I],Age);
                if (I<Next.Lights.size()) DirtyLight(A,Next.Lights[I],Age);
            }
            // Bounce taps read neighbouring cards. Keep direct-only relights
            // sparse, and reset the interdependent result before bouncing again.
            if (R.Bounce>0 && std::ranges::any_of(Age,[](unsigned V){return V==1;}))
                for (auto& V : Age) if (!V) V=1;
        }
        unsigned Mandatory=0;
        for (unsigned I=0;I<N;++I)
        {
            if (!Age[I]) continue;
            Order.push_back(I);
            Mandatory+=unsigned(Age[I]>R.MaxDeferredUpdates);
        }
        Out.InvalidatedCards=unsigned(Order.size());
        if (Order.empty() && R.Bounce>0 && Budget)
        {
            Order.resize(N);
            std::iota(Order.begin(),Order.end(),0u);
        }
        const auto Count=(std::max)(Mandatory,Budget);
        if (!Count) Order.clear();
        else if (Count<Order.size())
        {
            // Bound starvation of optional bounce samples under persistent
            // feedback pressure by rotating one reserved sample.
            const auto Priority=[&](unsigned I)
            {
                const auto& P=A.Cards[I].WorldOrigin;
                const FVec3 Delta{P[0]-R.Eye[0],P[1]-R.Eye[1],P[2]-R.Eye[2]};
                return std::tuple{Age[I]<=R.MaxDeferredUpdates,
                    Out.InvalidatedCards==0 && I!=Next.Cursor,
                    UINT32_MAX-(Hits.empty()?0u:Hits[I]),Delta.LengthSq(),(I+N-Next.Cursor)%N};
            };
            std::partial_sort(Order.begin(),Order.begin()+Count,Order.end(),
                [&](unsigned I,unsigned J){ return Priority(I)<Priority(J); });
            Order.resize(Count);
            Next.Cursor=(Next.Cursor+1)%N;
        }
        for (const auto Id : Order) Age[Id]=0;
        for (const auto V : Age)
        {
            if (!V) continue;
            ++Out.Binding.DeferredCards;
            Out.Binding.OldestDeferred=(std::max)(Out.Binding.OldestDeferred,V);
        }
        if (!Out.Binding.DeferredCards) Age.clear();
    }
    Out.RelitCards=unsigned(Order.size());
    Out.OverBudgetCards=Out.RelitCards>Budget ? Out.RelitCards-Budget : 0;
    Out.HistoryReset=Out.InvalidatedCards && Out.RelitCards;
    if (!Order.empty()) Out.FirstUpdated=Order.front();
    Out.Update=Cold ? EUpdate::Upload : (!Order.empty() ? EUpdate::Relight
        : (Out.Binding.DeferredCards ? EUpdate::Deferred : EUpdate::ReadOnly));
    return true;
}
} // namespace Maho::SurfaceCache::Detail
