#include <ComputeSnow/SnowGraph.h>

#include <array>
#include <utility>

namespace Maho::ComputeSnow
{
using Compute::FContext;

FSnowGraph::FSnowGraph()
    : Previous(Plan.Input<FField>("Snow.Previous"))
    , Tracks(Plan.Input<FTracks>("Snow.Tracks"))
    , Particles(Plan.Input<FParticles>("Snow.Particles"))
    , Point(Plan.Input<FProbe>("Snow.Point"))
    , Camera(Plan.Input<FView>("Snow.Camera",true))
    , Hits(Plan.Add<FHits>("Snow.Hits",{Previous,Particles},[](FContext& Ctx)
      {
          FHits Out;
          return HitTest(Ctx.Read<FField>(0),Ctx.Read<FParticles>(1),Out) && Ctx.Write(std::move(Out));
      }))
    , Next(Plan.Add<FField>({"Snow.Next",1,Compute::EPolicy::Reusable,MaxCells*sizeof(float)},
          std::array<Compute::FPort,3>{Previous,Tracks,Hits},[](FContext& Ctx)
      {
          FField Out;
          return Advance(Ctx.Read<FField>(0),Ctx.Read<FTracks>(1),Ctx.Read<FHits>(2),Out)
              && Ctx.Write(std::move(Out));
      }))
    , Sample(Plan.Add<FCell>("Snow.Sample",{Next,Point},[](FContext& Ctx)
      {
          FCell Out;
          return Probe(Ctx.Read<FField>(0),Ctx.Read<FProbe>(1),Out) && Ctx.Write(Out);
      }))
    , Surface(Plan.Add<FSurface>("Snow.Displace",{Next},[](FContext& Ctx)
      {
          FSurface Out;
          return Displace(Ctx.Read<FField>(0),Out) && Ctx.Write(std::move(Out));
      }))
    , Material(Plan.Add<FMaterial>("Snow.Material",{Next},[](FContext& Ctx)
      {
          FMaterial Out;
          return Shade(Ctx.Read<FField>(0),Out) && Ctx.Write(std::move(Out));
      }))
    , Projection(Plan.Add<FProjection>("Snow.Project",{Surface,Camera},[](FContext& Ctx)
      {
          FProjection Out;
          return Project(Ctx.Read<FSurface>(0),Ctx.Read<FView>(1),Out) && Ctx.Write(std::move(Out));
      }))
{}
}
