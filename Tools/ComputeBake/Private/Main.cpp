// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeBake/Bake.h>

#include <charconv>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <utility>

namespace
{
using namespace Maho::ComputeField;

bool ReadIndex(std::istream& Row, std::uint32_t& Out)
{
    // Extraction into an unsigned integer would accept "-1" as a future step.
    std::string Token;
    if (!(Row >> Token)) return false;
    const auto End = Token.data() + Token.size();
    const auto Parse = std::from_chars(Token.data(), End, Out);
    return Parse.ec == std::errc{} && Parse.ptr == End;
}

bool Parse(std::istream& Input, FQuery& Query, std::size_t& Line)
{
    std::string Text;
    while (std::getline(Input, Text))
    {
        ++Line;
        std::istringstream Row(Text.substr(0, Text.find('#')));
        std::string Kind;
        if (!(Row >> Kind)) continue;
        if (Kind == "field" && Query.Initial.Cells.empty())
        {
            std::uint32_t W{}, H{};
            if (!ReadIndex(Row, W) || !ReadIndex(Row, H) || !ReadIndex(Row, Query.TargetStep)
                || Query.TargetStep > 1000000u) return false;
            Query.Initial = MakeField(W, H);
            if (Query.Initial.Cells.empty()) return false;
        }
        else if (Kind == "cell")
        {
            std::uint32_t X{}, Y{};
            FCell Cell;
            if (!ReadIndex(Row, X) || !ReadIndex(Row, Y) || !(Row >> Cell.Height >> Cell.Velocity)
                || X >= Query.Initial.Width || Y >= Query.Initial.Height) return false;
            Query.Initial.Cells[Y * Query.Initial.Width + X] = Cell;
        }
        else if (Kind == "impulse")
        {
            FImpulse E;
            if (!ReadIndex(Row, E.Step) || !ReadIndex(Row, E.X) || !ReadIndex(Row, E.Y)
                || !(Row >> E.Strength) || !IsValid(E, Query.Initial)) return false;
            Query.Impulses.push_back(E);
        }
        else return false;
        if (Row >> Kind) return false;
    }
    return Input.eof() && IsValid(Query.Initial);
}
}

int main(int Argc, char** Argv) try
{
    const bool Cache = Argc >= 4 && !std::string_view(Argv[3]).starts_with("--");
    const int Option = Cache ? 4 : 3;
    const std::string_view Mode = Argc > Option ? Argv[Option] : "";
    const bool Capture = Mode == "--checkpoint" && Argc == Option + 2;
    const bool Resume = Mode == "--resume" && Argc == Option + 3;
    if (Argc < 3 || (Argc != Option && !Capture && !Resume))
    {
        std::fprintf(stderr, "Usage: MahoComputeBake <input.wave> <output-directory> [ddc-directory] "
            "[--checkpoint STEP | --resume STEP file.mdata]\n"
            "Input lines: field WIDTH HEIGHT TARGET_STEP, cell X Y HEIGHT VELOCITY, impulse STEP X Y STRENGTH\n");
        return 2;
    }
    const std::filesystem::path InputPath(Argv[1]);
    std::ifstream Input(InputPath);
    auto Query = std::make_shared<FQuery>();
    std::size_t Line = 0;
    if (!Input || !Parse(Input, *Query, Line))
    {
        std::fprintf(stderr, "Cannot read field %s at line %zu\n", Argv[1], Line);
        return 2;
    }
    Maho::ComputeBake::FProduct Product;
    std::string Error;
    const auto Name = InputPath.stem().string();
    const std::filesystem::path CachePath = Cache ? Argv[3] : "";
    FCheckpoint From;
    if (Capture || Resume)
    {
        std::uint32_t Step{};
        std::istringstream Row(Argv[Option+1]);
        std::string Extra;
        if (!ReadIndex(Row,Step) || Row >> Extra || Step > Query->TargetStep)
        {
            std::fprintf(stderr,"Invalid checkpoint step\n");
            return 2;
        }
        if (Capture)
        {
            Query->TargetStep = Step;
            Maho::ComputeBake::FCheckpointProduct Saved;
            if (!Maho::ComputeBake::CookCheckpoint(Query, Name + "_state", Argv[2], CachePath, Saved, Error))
            {
                std::fprintf(stderr,"Checkpoint failed: %s\n",Error.c_str());
                return 1;
            }
            std::printf("checkpoint=%s step=%u advanced=%u\n",Saved.Source.string().c_str(),Step,Saved.AdvancedSteps);
            return 0;
        }
        // The requested step and prefix come from the source, never from an unverified file.
        std::ifstream File(Argv[Option+2],std::ios::binary|std::ios::ate);
        const std::streamoff Size = File.tellg();
        if (Size <= 0 || std::uint64_t(Size) > Query->Initial.Cells.size()*sizeof(FCell)+256u)
        {
            std::fprintf(stderr,"Invalid checkpoint length\n");
            return 1;
        }
        std::vector<std::byte> Bytes(static_cast<std::size_t>(Size));
        if (!File.seekg(0).read(reinterpret_cast<char*>(Bytes.data()),Size) || File.peek()!=EOF
            || !DecodeCheckpoint(Bytes,IdentifyCheckpoint(*Query, Step),From))
        {
            std::fprintf(stderr,"Incompatible checkpoint version, contents or prefix\n");
            return 1;
        }
    }
    if (!(Resume ? Maho::ComputeBake::Cook(Query,From,Name,Argv[2],CachePath,Product,Error)
                 : Maho::ComputeBake::Cook(Query,Name,Argv[2],CachePath,Product,Error)))
    {
        std::fprintf(stderr, "Field bake failed: %s\n", Error.c_str());
        return 1;
    }
    std::printf("asset=%s step=%u digest=%016llx executed=%zu height_hit=%d package_hit=%d package_rejected=%d advanced=%u\n",
        Product.Asset.string().c_str(), Product.Key.Step, static_cast<unsigned long long>(Product.Key.Digest),
        Product.Executed, int(Product.ReusedSource), int(Product.ReusedPackage), int(Product.RejectedPackage),
        Product.AdvancedSteps);
    return 0;
}
catch (const std::exception& E)
{
    std::fprintf(stderr, "Field bake failed: %s\n", E.what());
    return 1;
}
