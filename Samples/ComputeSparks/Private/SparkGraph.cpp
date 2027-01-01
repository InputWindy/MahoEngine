#include <ComputeSparks/SparkGraph.h>

#include <array>
#include <utility>

namespace Maho::ComputeSparks
{
namespace
{
using Compute::FContext;
using Compute::FGraph;
using Compute::FPort;
using Compute::TResourceRef;

TResourceRef<FDataSet> AddRows(FGraph& G, FPort Recipe, FPort Window)
{
    const std::array<FPort,2> Inputs{Recipe,Window};
    const Compute::FKernelDesc Desc{"Sparks.Evaluate",KernelRevision,
        Compute::EPolicy::Reusable, MaxRows*sizeof(FSource)};
    return G.Add<FDataSet>(Desc,Inputs,[](FContext& Context)
    {
        FDataSet Result;
        return Evaluate(Context.Read<FRecipe>(0), Context.Read<FWindow>(1),Result)
            && Context.Write(std::move(Result));
    });
}

template<auto Expand>
bool Project(FContext& Context)
{
    FBatch Result;
    return Expand(Context.Read<FDataSet>(0),Context.Read<FCamera>(1),Context.Read<FSize>(2),Result)
        && Context.Write(std::move(Result));
}
}

FSparkGraph::FSparkGraph()
    : Recipe(Plan.Input<FRecipe>("Sparks.Recipe"))
    , Window(Plan.Input<FWindow>("Sparks.Window"))
    , Camera(Plan.Input<FCamera>("Sparks.Camera",true))
    , DiscSize(Plan.Input<FSize>("Sparks.DiscSize"))
    , RibbonSize(Plan.Input<FSize>("Sparks.RibbonSize"))
    , Rows(AddRows(Plan,Recipe,Window))
    , Discs(Plan.Add<FBatch>("Sparks.Discs",{Rows,Camera,DiscSize},Project<FaceCamera>,KernelRevision))
    , Ribbons(Plan.Add<FBatch>("Sparks.Ribbons",{Rows,Camera,RibbonSize},Project<FollowVelocity>,KernelRevision))
{}
}
