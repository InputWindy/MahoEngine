// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "Probe.h"

namespace DuneView
{
// The reference takes final metres from the simulation directly. No read of
// the shader's rest and delta streams, no dependency on generated positions.
// Affine orthographic projections make the pixel-centre depth test exact
// except for quantization, fixed-point edge rules and nearly edge-on faces.
template<unsigned W,unsigned H,bool Reverse,class FRead>
void CheckDepth(const char* Name,const FPatch& Patch,const Sand::FField& Field,
                const FShaderMatrix4& M,FRead Read)
{
    struct FPoint { float X,Y,Z; };
    const auto Project=[&](unsigned I)
    {
        const auto& P=Patch.Mesh.Vertices[I].Position;
        const auto X=unsigned(std::lround((P[0]+1)/Spacing));
        const auto Y=unsigned(std::lround((P[1]+1)/Spacing));
        const float Z=P[2]>0 ? Base+Vertical*Field.Cells.at(X+Grid*Y).Height : 0;
        const auto Transform=[&](unsigned K){ return M[K]*P[0]+M[K+4]*P[1]+M[K+8]*Z+M[K+12]; };
        return FPoint{(Transform(0)+1)*(.5f*W)-.5f,(Transform(1)+1)*(.5f*H)-.5f,Transform(2)};
    };
    constexpr float Clear=Reverse ? 0.f : 1.f;
    std::vector<float> Expected(W*H,Clear);
    for (unsigned I=0; I<Patch.GroundIndices; I+=3)
    {
        const auto& Indices=Patch.Mesh.Indices;
        const auto A=Project(Indices[I]), B=Project(Indices[I+1]), C=Project(Indices[I+2]);
        const float D=(B.X-A.X)*(C.Y-A.Y)-(B.Y-A.Y)*(C.X-A.X);
        if (std::abs(D)<1.e-6f) continue;
        const int X0=std::max(0,int(std::ceil(std::min({A.X,B.X,C.X}))));
        const int X1=std::min(int(W)-1,int(std::floor(std::max({A.X,B.X,C.X}))));
        const int Y0=std::max(0,int(std::ceil(std::min({A.Y,B.Y,C.Y}))));
        const int Y1=std::min(int(H)-1,int(std::floor(std::max({A.Y,B.Y,C.Y}))));
        for (int Y=Y0; Y<=Y1; ++Y)
        for (int X=X0; X<=X1; ++X)
        {
            const float U=((X-A.X)*(C.Y-A.Y)-(Y-A.Y)*(C.X-A.X))/D;
            const float V=((Y-A.Y)*(B.X-A.X)-(X-A.X)*(B.Y-A.Y))/D;
            if (U<-.00001f || V<-.00001f || U+V>1.00001f) continue;
            const float Z=A.Z+U*(B.Z-A.Z)+V*(C.Z-A.Z);
            auto& Out=Expected[unsigned(Y)*W+unsigned(X)];
            Out=Reverse ? std::max(Out,Z) : std::min(Out,Z);
        }
    }
    unsigned Covered=0, Failed=0;
    for (unsigned I=0; I<W*H; ++I)
    {
        Covered+=Expected[I]!=Clear;
        const float Actual=Read(I);
        Failed+=!(std::abs(Actual-Expected[I])<.001f);
    }
    std::printf(" %s=%u/%u",Name,Covered,Failed);
    Require(Covered>W*H/5 && Failed<Covered/1000,std::string(Name)+" projection differs from simulation");
}

void Check(const FFrame& Result,const FPatch& Patch,const Sand::FField& Field,const FShaderMatrix4& Projection)
{
    CheckDepth<Width,Height,true>("primary",Patch,Field,Projection,[&](unsigned I){return Result.ViewZ(I);});
    CheckDepth<Tile,Tile,true>("top",Patch,Field,FVertexObjectData::Identity,[&](unsigned I){return Result.TopZ(I);});
    CheckDepth<Tile,Tile,false>("cascade",Patch,Field,Light,[&](unsigned I){return Result.SunZ(I);});
    const auto* V=Result.Words.data()+2*Pixels+2*Samples;
    const auto* Counters=V+Samples;
    const auto Correct=unsigned(std::count(V,Counters,1u));
    std::printf(" vsm=%u/%u issued=%u requested=%u missed=%u incomplete=%u\n",
        Correct,Samples,Counters[0],Counters[1],Counters[4],Counters[5]);
    Require(Counters[0] && Counters[1] && !Counters[4] && !Counters[5] && Correct>Samples*99/100,
        "virtual depth did not separate samples above and below the surface");
}

void Compare(const FFrame& Dry,const FFrame& Wet,const FFrame& Stamped,const FFrame& Dust)
{
    unsigned Darker=0, Cloud=0, Stamp=0, Shadow=0;
    const auto Red=[](std::uint32_t BGRA){return int((BGRA>>16)&255u);};
    for (unsigned I=0; I<Pixels; ++I)
    {
        if (Dry.ViewZ(I)>0 && Red(Dry.Words[I])-Red(Wet.Words[I])>30) ++Darker;
        if (Red(Dust.Words[I])-Red(Stamped.Words[I])>8) ++Cloud;
        Stamp+=std::abs(Dry.ViewZ(I)-Stamped.ViewZ(I))>.015f;
        Require(Dry.ViewZ(I)==Wet.ViewZ(I) && Stamped.ViewZ(I)==Dust.ViewZ(I),
            "colour change wrote primary depth");
    }
    for (unsigned I=0; I<Samples; ++I)
    {
        Shadow+=std::abs(Dry.SunZ(I)-Stamped.SunZ(I))>.01f;
        Require(Dry.SunZ(I)==Wet.SunZ(I) && Stamped.SunZ(I)==Dust.SunZ(I)
            && Dry.TopZ(I)==Wet.TopZ(I) && Stamped.TopZ(I)==Dust.TopZ(I),
            "colour change wrote capture or shadow depth");
    }
    constexpr auto Center=(Tile/2)*Tile+Tile/2;
    std::printf("wet=%u stamp=%u shadow=%u dust=%u\n",Darker,Stamp,Shadow,Cloud);
    Require(Darker>Pixels/5 && Cloud>100 && Stamp>100 && Shadow>100
        && Dry.TopZ(Center)-Stamped.TopZ(Center)>.12f,"missing rain, print, caster change or dust");
}
} // namespace DuneView
