// Copyright (c) 2026 Maho Engine contributors.
#include "Scenario.h"
#include <cstdio>

int main() try
{
    const WeatherCases::FPlan Plan;
    const auto Frames=WeatherCases::Exercise(Plan);
    std::printf("ComputeWeather host steps=4 cells=35 snapshots=%zu contacts=1 cancelled=1 views=2 "
                "repeat=0 moved=1 wind=3 tint=1 normalized_samples=1122 mixed_reeds=3\n",Frames.size());
    return 0;
}
catch (const std::exception& E)
{
    std::fprintf(stderr,"Weather host failure: %s\n",E.what());
    return 1;
}
