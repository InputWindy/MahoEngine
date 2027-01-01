// Copyright (c) 2026 Maho Engine contributors.
#include "Recording.h"
#include <ComputeBake/Graph.h>
#include <charconv>
#include <cstdio>

int main(int Count,char** Args) try
{
    using namespace Example;
    const bool Mismatch=Count==4 && std::string_view(Args[3])=="--mismatch";
    if (Count!=3 && !Mismatch) return 2;
    const std::string_view Text(Args[2]);
    auto Records=Script;
    const auto End=Text.data()+Text.size();
    const auto Parsed=std::from_chars(Text.data(),End,Records[1].Wind);
    if (Parsed.ec!=std::errc{} || Parsed.ptr!=End || Records[1].Wind>4) return 2;
    const auto Prefix=std::span<const FDrive>(Records).first(2);
    const auto Version=Identify(Prefix);
    const FSample Initial{std::make_shared<const FState>(),Identify({}),0};
    const FModel Model;
    unsigned Calls=0;
    const auto Bind=[&](Compute::FRun& Run,std::uint64_t Step)
    {
        ++Calls;
        auto Drive=Prefix[static_cast<std::size_t>(Step-1)];
        if (Mismatch && Step==2) Drive.Wind=(Drive.Wind+1)%5;
        return Model.Bind(Run,Drive);
    };
    const ComputeBake::TOutputCodec<FState> Codec{TypeTag,MaxBytes,Decode,
        [&](const FSample& Sample,FBytes& Bytes){return Encode(Prefix,Sample,Bytes);},
        [&](const Compute::FRun& Run){return Model.Produced(Run);}};
    const std::filesystem::path Root(Args[1]);
    ComputeBake::FDataProduct Product;
    std::string Error;
    if (!ComputeBake::CookEvolution(Model.Plan,{Model.Output,Version,Prefix.size()},Codec,
                                   Model.Previous,Initial,MaxSteps,Bind,"Emitter",Root,Root/"Cache",Product,Error))
    {
        std::fprintf(stderr,"Emitter bake rejected: %s\n",Error.c_str());
        return 1;
    }
    std::printf("emitter version=%016llx steps=%u source_hit=%d package_hit=%d\n",
        static_cast<unsigned long long>(Version),Calls,int(Product.ReusedSource),int(Product.ReusedPackage));
    return 0;
}
catch (const std::exception& Error)
{
    std::fprintf(stderr,"Emitter bake failed: %s\n",Error.what());
    return 1;
}
