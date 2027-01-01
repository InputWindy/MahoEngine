// Copyright (c) 2026 Maho Engine contributors.
#include "Arguments.h"
#include <ComputeBake/Graph.h>
#include <cstdio>
#include <fstream>

namespace
{
using namespace Maho::Charge;

// Resume from the trusted source product. Runtime uses the published asset
// through VFS instead. Validate even on a hot hit of the requested output.
FCheckpoint ReadPrefix(const std::filesystem::path& File, FKey Key)
{
    std::ifstream Input(File, std::ios::binary | std::ios::ate);
    if (!Input) return {};
    const auto Size = static_cast<std::streamoff>(Input.tellg());
    if (Size <= 0 || static_cast<std::uint64_t>(Size) > MaxBytes) return {};
    std::vector<std::byte> Bytes(static_cast<std::size_t>(Size));
    Input.seekg(0);
    if (!Input.read(reinterpret_cast<char*>(Bytes.data()), static_cast<std::streamsize>(Size))) return {};
    return Key.Decode(Bytes);
}
}

int main(int Count, char** Args)
try
{
    using namespace Maho::Charge;
    using namespace Maho::ComputeBake;
    FRecipe Recipe;
    std::uint32_t Start{};
    if ((Count != 6 && Count != 9) || !ParseRecipe(Args, Recipe)
        || (Count == 9 && (std::string_view(Args[6]) != "--resume" || !Parse(Args[7],Start)
            || Start > Recipe.Step)))
    {
        std::fprintf(stderr, "Usage: ComputeFunctionBake <directory> <first> <count> <step> <feed> [--resume <step> <file.mdata>]\n");
        return 2;
    }
    FModel Model;
    const FKey Key{Recipe, Model.Revision};
    auto Prefix = Key;
    Prefix.Recipe.Step = Start;
    const auto Seed = Count == 9 ? ReadPrefix(Path(Args[8]),Prefix) : Model.Initial(Recipe);
    if (!Seed.Value || Seed.Version != Prefix.Version() || Seed.Step != Start)
    {
        std::fprintf(stderr, "Missing or incompatible replay prefix\n");
        return 1;
    }
    const TOutputCodec<FState> Codec{TypeTag, MaxBytes,
        [&](auto Bytes) { return Key.Decode(Bytes); },
        [&](const auto& Sample, auto& Bytes) { return Key.Encode(Sample, Bytes); },
        [&](const auto& Run) { return Model.Produced(Run); }};
    const auto Root = Path(Args[1]);
    unsigned Steps{};
    FDataProduct Product;
    std::string Error;
    if (!CookEvolution(Model.Plan, {Model.Next, Key.Version(), Recipe.Step}, Codec, Model.Previous, Seed, 256,
        [&](auto& Run, std::uint64_t) { ++Steps; return Model.Bind(Run, Recipe.Feed); },
        "Charge", Root, Root / "Cache", Product, Error))
    {
        std::fprintf(stderr, "Charge bake failed: %s\n", Error.c_str());
        return 1;
    }
    std::printf("binds=%u hit=%d package=%d step=%u rows=%u from=%u executed=%u\n",
        unsigned(Steps != 0), int(Product.ReusedSource), int(Product.ReusedPackage),
        Recipe.Step, Recipe.Count, Start, Steps);
    return 0;
}
catch (const std::exception& E)
{
    std::fprintf(stderr, "Charge bake failed: %s\n", E.what());
    return 1;
}
