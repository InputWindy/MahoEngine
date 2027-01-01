// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeGraph/Graph.h>
#include <cstdio>

int main()
{
    using namespace Maho::Compute;
    FGraph G;
    const auto X = G.Input<int>("X");
    const auto Square = G.Map("Square", [](const int& I) { return I * I; }, X);
    std::string Error;
    if (!G.Compile(Error)) return 1;
    FInstance World;
    FRun R(G, World);
    if (!R.Bind(X,1,7) || !R.Require(Square) || !R.Execute() || !R.Commit()) return 2;
    const auto Value = R.Get<int>(Square);
    if (!Value || *Value != 49) return 3;
    std::puts("ComputeStandalone PASS square=49");
    return 0;
}
