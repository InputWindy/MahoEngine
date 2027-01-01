// Copyright (c) 2026 Maho Engine contributors.
#include "Arguments.h"
#include "Initial.h"
#include <ComputeBake/Graph.h>
#include <cstdio>

int main(int Count, char** Args) try
{
    using namespace Maho;
    using namespace Maho::ComputeDunes;
    FRecipe Recipe;
    if (Count != 4 || !ParseRecipe(Args, Recipe))
    {
        std::fprintf(stderr, "Usage: ComputeDunesBake <output-root> <crest-x 0..16> <wet-percent 0..100>\n");
        return 2;
    }
    Compute::FGraph Plan;
    const auto Input = Plan.Input<FRecipe>("Dunes.Recipe");
    const auto Initial = Plan.Map("Dunes.Generate", Generate, Input);
    std::string Error;
    if (!Plan.Compile(Error, {.Recording = false}))
    {
        std::fprintf(stderr, "Dune plan rejected: %s\n", Error.c_str());
        return 1;
    }

    const auto Version = Identify(Recipe);
    const ComputeBake::TOutputDemand<FField> Demand{Initial, Version, 0};
    const ComputeBake::TOutputCodec<FField> Codec{TypeTag, InitialBytes,
        [Recipe](std::span<const std::byte> Bytes) { return Decode(Recipe, Bytes); },
        [Recipe](const FInitial& Value, std::vector<std::byte>& Bytes) { return Encode(Recipe, Value, Bytes); },
        [Input](const Compute::FRun& Run)
        {
            const auto Actual = Run.Get<FRecipe>(Input);
            return Actual ? Identify(*Actual) : Compute::FRevision{};
        }};
    const auto Bind = [&](Compute::FRun& Run)
    {
        return Run.BindSample<FRecipe>(Input, {std::make_shared<const FRecipe>(Recipe), Version, 0}, {0, 0});
    };
    ComputeBake::FDataProduct Product;
    const std::filesystem::path Root(Args[1]);
    if (!ComputeBake::CookOutput(Plan, Demand, Codec, Bind, "Dunes", Root, Root / "Cache", Product, Error))
    {
        std::fprintf(stderr, "Dune bake failed: %s\n", Error.c_str());
        return 1;
    }
    std::printf("dunes version=%016llx source_hit=%d package_hit=%d\n",
        static_cast<unsigned long long>(Version), int(Product.ReusedSource), int(Product.ReusedPackage));
    return 0;
}
catch (const std::exception& Error)
{
    std::fprintf(stderr, "Dune bake failed: %s\n", Error.what());
    return 1;
}
