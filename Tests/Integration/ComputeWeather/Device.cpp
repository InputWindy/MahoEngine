// Copyright (c) 2026 Maho Engine contributors.
#include "Scenario.h"
#include "../ComputeDeform/Fixture.h"
#include <EntryPoint.h>
#include <algorithm>
#include <cstdio>

namespace WeatherCases
{
using DeformCases::Side;
using DeformCases::FPixel;
using Maho::GPUDriven::FSurface;
using Maho::FShaderFloat4;
using Maho::FShaderMatrix4;
using FPixels=std::vector<FPixel>;

FSurface BuildProgram(const FPlan& Plan)
{
    using namespace Maho;
    using E=EMaterialInput;
    FMaterialSource Base{.Name="Weather.Reed"};
    Base.Inputs={{"Wetland",E::Float4},{"Breeze",E::Float},{"Tint",E::Float}};
    std::string Block, Error;
    if (!Plan.Appearance->EmitGLSL({{"Packing",1,"localCell.y"},{"Depth",1,"localCell.z"},
            {"Wave",1,"localCell.w"},{"Tint",1,"localTint"}},
            {"surf.BaseColor.r","surf.BaseColor.g","surf.BaseColor.b"},Block,Error)) throw std::runtime_error(Error);
    Base.Surface="vec4 localCell=GetValue(Wetland);\nfloat localTint=GetValue(Tint);\n"+Block;
    if (!Plan.Deformation->EmitGLSL({{"Velocity",1,"localCell.x"},{"Packing",1,"localCell.y"},
            {"Depth",1,"localCell.z"},{"Wave",1,"localCell.w"},{"Along",1,"uv0.y"},{"Wind",1,"localWind"}},
            {"offset.x","offset.z"},Block,Error)) throw std::runtime_error(Error);
    const std::array<Maho::Geometry::FDeformation,1> Steps{{
        {"vec4 localCell=GetValue(Wetland);\nfloat localWind=GetValue(Breeze);\n"+
            Block,.375f}
    }};
    FMaterialSourceError Why;
    auto Compiled=Geometry::CompileDeformedSurface(Base,Steps,Why);
    if (!Compiled) throw std::runtime_error(Why.Message());
    const auto* Wind=Compiled->Find("Breeze");
    const auto* Tint=Compiled->Find("Tint");
    const auto* Both=Compiled->Find("Wetland");
    Check(Wind && Wind->Position && !Wind->Surface && Tint && !Tint->Position && Tint->Surface &&
          Both && Both->Position && Both->Surface,"material dependencies");
    FSurface Surface;
    Surface.Model=GPUDriven::ESurfaceModel::Unlit;
    Surface.Program=std::move(*Compiled);
    return Surface;
}

FSurface Bind(FSurface Row,const FFrame& Frame)
{
    const auto& Cell=Frame.Cell;
    Check(Row.Bind("Wetland",FShaderFloat4{Cell.Velocity,Cell.Packing,Cell.Depth,Cell.Wave}) &&
          Row.Bind("Breeze",FShaderFloat4{Frame.Wind,0,0,0}) &&
          Row.Bind("Tint",FShaderFloat4{Frame.Tint,0,0,0}),"bind inputs");
    return Row;
}

// Plane root fixed in X, with linear lateral displacement to the tip. The
// camera scales/translates X. The independent light projection stays fixed.
void Verify(const FFrame& Frame,const FPixels& Pixels,unsigned Number)
{
    Check(Pixels.size()==Side*Side,"inspection dimensions");
    unsigned Count=0,ShadowCount=0;
    constexpr float Half=.5f*Side;
    for (unsigned Y=0; Y<Side; ++Y)
    for (unsigned X=0; X<Side; ++X)
    {
        const auto& Pixel=Pixels[Y*Side+X];
        const float U=(X+.5f)/Half-1;
        const float V=(Y+.5f)/Half-.5f;
        const auto& P=Frame.Projection;
        const float CameraX=P.Root+(P.Tip-P.Root)*V;
        const float CameraEdge=std::abs(U-CameraX)-.5f*Frame.Camera.Scale;
        const float LightEdge=std::abs(U-Frame.Stem.Lean*V)-.5f;
        const bool Row=V>=0 && V<1;
        const bool Seen=Pixel.Depth>0;
        const bool Cast=Pixel.Shadow<1;
        // Coverage is exact outside a 1/128-pixel band around analytic edges.
        // At the boundary use the delivered sample and verify all its channels.
        const auto Covered=[Row](float Edge,bool Hit)
        {
            return Row ? std::abs(Edge)*Half<=1.f/128 || Hit==(Edge<0) : !Hit;
        };
        bool Good=Covered(CameraEdge,Seen) && Covered(LightEdge,Cast) &&
            std::abs(Pixel.Depth-(Seen?P.Z:0.f))<1.e-5f &&
            std::abs(Pixel.Shadow-(Cast?P.Z:1.f))<1.e-5f;
        for (unsigned I=0; I<4; ++I)
        {
            const auto Expected=Seen?(I==3?255:int(std::lround(Frame.Color[I]*255))):0;
            Good &= std::abs(int((Pixel.Color>>(8*I))&255u)-Expected)<=1;
        }
        if (!Good)
        {
            std::fprintf(stderr,"weather frame=%u xy=%u,%u rgb=%08x depth=%g light=%g expected_z=%g "
                "edges=(%g,%g) lean=%g\n",Number,X,Y,Pixel.Color,Pixel.Depth,Pixel.Shadow,
                P.Z,CameraEdge,LightEdge,Frame.Stem.Lean);
            throw std::runtime_error("weather raster mismatch");
        }
        if (Seen) ++Count;
        if (Cast) ++ShadowCount;
    }
    Check(Count==static_cast<unsigned>(1024*Frame.Camera.Scale) && ShadowCount==1024,"projected area");
}

void Compare(const FPixels& A,const FPixels& B,bool Color,bool Depth,bool Shadow)
{
    bool ColorDelta=false,DepthDelta=false,ShadowDelta=false;
    for (unsigned I=0; I<Side*Side; ++I)
    {
        ColorDelta |= A[I].Color!=B[I].Color;
        DepthDelta |= A[I].Depth!=B[I].Depth;
        ShadowDelta |= A[I].Shadow!=B[I].Shadow;
    }
    Check(ColorDelta==Color && DepthDelta==Depth && ShadowDelta==Shadow,"pixel influence mismatch");
}

class FTest final : public Maho::FEngineBase
{
    int OnRun() override try
    {
        const FPlan Plan;
        const auto Frames=Exercise(Plan);
        const auto Program=BuildProgram(Plan);
        DeformCases::FFixture Fixture;
        Fixture.Initialize(WorkerPool(),TaskSystem());
        std::vector<FPixels> Result;
        for (unsigned I=0; I<Frames.size(); ++I)
        {
            const auto& Frame=Frames[I];
            const auto& View=Frame.Camera;
            if (!I || Frame.Cell!=Frames[I-1].Cell || Frame.Wind!=Frames[I-1].Wind || Frame.Tint!=Frames[I-1].Tint)
                Fixture.SetSurface(Bind(Program,Frame));
            const FShaderMatrix4 Projection{View.Scale,0,0,0, 0,1,0,0, 0,0,1,0, View.Shift,0,0,1};
            auto Pixels=Fixture.Draw(0.f,I==2 || I==3,Projection);
            Check(Fixture.DrawCount==1,"expected one visible sheet");
            Verify(Frame,Pixels,I);
            Result.push_back(std::move(Pixels));
        }
        Compare(Result[0],Result[1],true,true,true);    // pressure and fresh wave
        Compare(Result[2],Result[3],true,true,false);   // moving only the camera
        Compare(Result[1],Result[4],true,true,true);    // wind changes covered pixels
        Compare(Result[4],Result[5],true,false,false);  // tint affects no caster
        Compare(Result[0],Result[6],true,true,true);    // neighbouring wave
        Compare(Result[7],Result[8],true,true,true);    // same step with and without rain
        Compare(Result[0],Result[9],false,false,false);
        Compare(Result[10],Result[11],true,true,true);
        Compare(Result[11],Result[12],true,true,true);
        auto Device=Maho::GetRHI();
        Check(Device && !Device->GetCounters().ValidationWarnings && !Device->GetCounters().ValidationErrors,
              "weather validation diagnostics");
        std::printf("ComputeWeather steps=4 views=2 frames=%zu pixels=%zu depth=1 shadow=1 "
                    "wind=1 tint=1 replay=1\n",Result.size(),Result.size()*Side*Side);
        return 0;
    }
    catch (const std::exception& E)
    {
        std::fprintf(stderr,"Weather device failure: %s\n",E.what());
        return 1;
    }
};
}
MAHO_IMPLEMENT_ENGINE(::WeatherCases::FTest)
