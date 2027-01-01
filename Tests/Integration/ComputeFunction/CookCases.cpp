// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeBake/Graph.h>
#include <ComputeFunction/Charge.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>

namespace
{
using namespace Maho;
using namespace Maho::Compute;
using namespace Maho::ComputeBake;
namespace Fs = std::filesystem;

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "ComputeFunctionCook line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

std::string Read(const Fs::path& Path)
{
    std::ifstream File(Path, std::ios::binary);
    return {std::istreambuf_iterator<char>(File), std::istreambuf_iterator<char>()};
}

bool Transitions(const Fs::path& Root)
{
    using namespace Maho::Charge;
    const FModel Model;
    const FRecipe Request{239,37,6,7};
    const FKey Key{Request,Model.Revision};
    auto Prefix = Request;
    Prefix.Step = 5;
    const auto Seed = Model.Replay(Prefix);
    CHECK(Seed.Value && Seed.Step == 5);
    std::string Error;
    unsigned Encoded = 0, Verified = 0;
    const TOutputCodec<FState> Codec{TypeTag,MaxBytes,
        [&](auto Bytes) { return Key.Decode(Bytes); },
        [&](const auto& Sample, auto& Bytes) { ++Encoded; return Key.Encode(Sample,Bytes); },
        [&](const FRun& Run) { ++Verified; return Model.Produced(Run); }};
    const auto Cache = Root/"Cache";
    FDataProduct Product;
    TOutputDemand<FState> Demand{Model.Next,Key.Version(),Request.Step};
    Demand.PreviousStep = Seed.Step;
    auto Single = [&](std::int32_t Feed, const TOutputCodec<FState>& Format)
    {
        return CookOutput(Model.Plan,Demand,Format,[&](FRun& Run)
        {
            return Run.AdvanceFrom(Seed.Step) && Run.BindSample(Model.Previous,Seed,{Seed.Step,0})
                && Model.Bind(Run,Feed);
        },"One",Root,Cache,Product,Error);
    };
    // Same domain, range, step and program. Changing only the feed must be
    // caught before encoding. The first wrong request must not poison the cache.
    CHECK(!Single(8,Codec) && Verified==1 && Encoded==0 && !Error.empty());
    CHECK(!Fs::exists(Root/"Content"/"One.masset") && !Fs::exists(Root/"Source"/"One.mdata"));
    CHECK(Single(7,Codec) && Verified==2 && Encoded==1 && !Product.ReusedSource);
    const auto Bytes = Read(Product.Source);
    const auto Runtime = Read(Product.Asset);
    CHECK(!Bytes.empty() && !Runtime.empty());
    CHECK(Single(7,Codec) && Product.ReusedSource && Verified==2);
    const auto Loaded = Key.Decode(std::as_bytes(std::span(Bytes)));
    const auto Expected = Model.Replay(Request);
    CHECK(Loaded.Value && Expected.Value && Loaded.Value->size()==Request.Count);
    for (unsigned I=0;I<Request.Count;++I)
        CHECK((*Loaded.Value)[I].Data[0]==(*Expected.Value)[I].Data[0]);

    auto Missing = Codec;
    Missing.Identify = {};
    CHECK(!Single(7,Missing));
    Demand.PreviousStep=4;
    CHECK(!Single(7,Codec));
    Demand.PreviousStep=5;
    // Source metadata written by the older protocol cannot authorize reuse.
    auto Meta = Product.Source;
    Meta += ".meta";
    std::ofstream(Meta,std::ios::binary | std::ios::trunc)
        << R"({"reflectedTypeName":"Charge.Checkpoint","compression":"None"})";
    CHECK(!Single(8,Codec) && Verified==3 && Encoded==1);
    CHECK(Read(Product.Asset)==Runtime && Read(Product.Source)==Bytes);
    CHECK(Single(7,Codec) && !Product.ReusedSource && Verified==4 && Encoded==2);

    Demand.PreviousStep.reset();
    const auto Start = Model.Initial(Request);
    auto Cook = [&](std::int32_t Feed, std::uint64_t Budget)
    {
        return CookEvolution(Model.Plan,Demand,Codec,Model.Previous,Start,Budget,
            [&](FRun& Run,std::uint64_t) { return Model.Bind(Run,Feed); },
            "Multiple",Root,Cache,Product,Error);
    };
    CHECK(!Cook(8,6) && Encoded==2 && !Fs::exists(Root/"Content"/"Multiple.masset"));
    CHECK(!Cook(7,5) && Cook(7,6) && !Product.ReusedSource && Encoded==3 && Read(Product.Source)==Bytes);
    CHECK(Cook(7,6) && Product.ReusedSource && !Cook(7,5));
    CHECK(Read(Product.Source)==Bytes);
    return true;
}

// Reproduce the original mislabelled prefix including its warm reuse and
// continuation. Even an early wrong feed followed by the correct final input
// changes the chain. No encoded bytes may be produced on either mismatch.
bool PrefixIdentity(const Fs::path& Root)
{
    using namespace Maho::Charge;
    const FModel Model;
    const FRecipe Request{239,37,5,7};
    const FKey Key{Request,Model.Revision};
    unsigned Encodes{}, Binds{};
    const TOutputCodec<FState> Codec{TypeTag,MaxBytes,
        [&](auto B) { return Key.Decode(B); },
        [&](const FCheckpoint& Sample,auto& B) { ++Encodes; return Key.Encode(Sample,B); },
        [&](const FRun& Run) { return Model.Produced(Run); }};
    FDataProduct Product;
    std::string Error;
    auto Cook = [&](unsigned WrongSteps)
    {
        return CookEvolution(Model.Plan,{Model.Next,Key.Version(),Request.Step},Codec,Model.Previous,
            Model.Initial(Request),Request.Step,[&](FRun& Run,std::uint64_t Step)
            {
                ++Binds;
                return Model.Bind(Run,Step<=WrongSteps ? 8 : 7);
            },"Prefix",Root,Root/"Cache",Product,Error);
    };
    CHECK(!Cook(5) && !Cook(1) && !Encodes && !Fs::exists(Root/"Content"/"Prefix.masset"));
    CHECK(Cook(0) && Encodes==1 && !Product.ReusedSource);
    const auto Calls=Binds;
    CHECK(Cook(0) && Product.ReusedSource && Encodes==1 && Binds==Calls);
    const auto Source=Read(Product.Source);
    auto Loaded=Key.Decode(std::as_bytes(std::span(Source)));
    auto Expected=Model.Replay(Request);
    const std::int32_t Future[]{12,-8,3};
    for (const unsigned Step : {5u,8u})
    {
        if (Step==8) CHECK(Model.Advance(Loaded,Future) && Model.Advance(Expected,Future));
        CHECK(Loaded.Value && Expected.Value && Loaded.Version==Expected.Version && Loaded.Step==Step);
        CHECK(Loaded.Value->size()==Request.Count);
        for (unsigned I=0; I<Request.Count; ++I)
            CHECK((*Loaded.Value)[I].Data[0]==(*Expected.Value)[I].Data[0]);
    }
    return true;
}

bool Timeless(const Fs::path& Root)
{
    FGraph Graph;
    const auto Count=Graph.Input<unsigned>("Count");
    const auto Twice=Graph.Map("Twice",[](unsigned X){return X*2;},Count);
    unsigned Recordings=0;
    const auto Device=Graph.Add<int>("Device",{},[&](FContext& C){++Recordings;return C.Write(1);},
        1,EPolicy::Transient);
    std::string Error;
    CHECK(Graph.Compile(Error));
    FDataProduct Product;
    TOutputDemand<unsigned> Demand{Twice,6,0};
    const TOutputCodec<unsigned> Codec{"Test.PositiveCount",1,
        [](std::span<const std::byte> B) -> TSample<unsigned>
        {
            if (B.size()!=1) return {};
            const auto Value=std::to_integer<unsigned>(B.front());
            return {std::make_shared<const unsigned>(Value),Value,0};
        },
        [](const auto& Sample,auto& B)
        {
            if (!*Sample.Value || *Sample.Value>255) return false;
            B={std::byte(*Sample.Value)};
            return true;
        },
        [&](const FRun& Run) { return *Run.Get<unsigned>(Count)*2; }};
    auto Cook=[&](bool WithTime,bool WithDevice)
    {
        return CookOutput(Graph,Demand,Codec,[&](FRun& Run)
        {
            if (WithDevice && !Run.Require(Device)) return false;
            return WithTime ? Run.BindSample<unsigned>(Count,{std::make_shared<const unsigned>(3),3,0},{0,0})
                            : Run.Bind(Count,3,3u);
        },"Count",Root,Root/"Cache",Product,Error);
    };
    CHECK(!Cook(false,false) && Cook(true,false));
    Demand.Time=EOutputTime::Timeless;
    CHECK(!Cook(true,false) && !Cook(false,true) && Recordings==0);
    CHECK(Cook(false,false) && !Product.ReusedSource && Read(Product.Source)==std::string(1,char(6)));
    CHECK(Cook(false,false) && Product.ReusedSource);
    Demand.Step=1;
    CHECK(!Cook(false,false));
    return true;
}
}

int main() try
{
    const auto Dir=Fs::current_path()/("ComputeFunctionCook-"+std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!Fs::create_directory(Dir)) return 1;
    struct FCleanup
    {
        Fs::path Owned;
        ~FCleanup() { std::error_code Ec; Fs::remove_all(Owned,Ec); }
    } Cleanup{Dir};
    if (!Transitions(Dir) || !PrefixIdentity(Dir) || !Timeless(Dir)) return 1;
    std::puts("Compute.FunctionCook resume=5->6 misbind=rejected legacy=recooked timeless=1 deviceCalls=0");
    return 0;
}
catch (const std::exception& E) { std::fprintf(stderr,"%s\n",E.what()); return 1; }
