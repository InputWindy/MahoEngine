// Copyright (c) 2026 Maho Engine contributors.
#include "Recording.h"
#include <ComputeAsset/Snapshot.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#include <VFS/IVFS.h>

#include <charconv>
#include <chrono>
#include <cstdio>
#include <filesystem>

namespace Example
{
FSample Load(const IAssetObject& Object,FAssetGuid Id)
{
    const auto& H=Object.GetHeader();
    const auto* Meta=Object.FindChunk(EAssetChunkKind::Metadata);
    const auto* Data=Object.FindChunk(EAssetChunkKind::DataBlob);
    if (H.Guid!=Id || Object.GetGuid()!=Id || H.TypeTag!=TypeTag ||
        Object.GetAssetType()!=EAssetType::DataAsset || H.AssetType!=EAssetType::DataAsset ||
        H.Flags || H.SchemaVersion!=1 || H.TargetPlatform!=EAssetTargetPlatform::Neutral ||
        !H.Dependencies.empty() || H.Chunks.size()!=2 || !Meta || !Data ||
        Data->Bytes.size()>MaxBytes || H.SourceHash64!=H.Chunks[1].ContentHash64 ||
        Meta->Bytes.size()!=12+TypeTag.size()) return {};
    const auto Valid=[](const FAssetChunkDesc& D,const FAssetChunkData& Chunk,EAssetChunkKind Kind)
    {
        return D.Kind==Kind && Chunk.Kind==Kind && !D.LevelIndex && !Chunk.LevelIndex &&
            !D.Flags && !D.Reserved && D.Compression==EAssetCompressionType::None &&
            D.CompressedSize==Chunk.Bytes.size() && D.UncompressedSize==Chunk.Bytes.size() &&
            D.ContentHash64==ComputeAssetHash64(Chunk.Bytes.data(),Chunk.Bytes.size());
    };
    FDataAssetMeta Info;
    if (!Valid(H.Chunks[0],*Meta,EAssetChunkKind::Metadata) ||
        !Valid(H.Chunks[1],*Data,EAssetChunkKind::DataBlob) ||
        !DeserializeDataAssetMeta(Meta->Bytes,Info) || Info.Reserved ||
        Info.Encoding!=EAssetDataEncoding::Raw || Info.ReflectedTypeName!=TypeTag ||
        Info.PayloadBytes!=Data->Bytes.size()) return {};
    return Decode(Data->Bytes);
}

using FScript=std::array<FDrive,Script.size()>;

void Continue(FSample Restored,const FScript& Records)
{
    FState Direct;
    for (std::size_t I=0; I<2; ++I)
        Check(Advance(Direct,Direct.Ticket(Records[I].Step),Records[I],Direct),"live prefix");
    Check(Restored.Value && Restored.Value->Pending().size()==2 && *Restored.Value==Direct,
          "restored rows, contacts, history or pending births");
    const FModel Model;
    std::string Error;
    const auto Produced=[&](const Compute::FRun& Run){return Model.Produced(Run);};
    // A rejected second tick may not consume the contacts in the first.
    const auto Fail=[&](Compute::FRun& Run,std::uint64_t Step)
    {
        auto Input=Records[static_cast<std::size_t>(Step-1)];
        if (Step==4) Input.Drops=Schedule.MaxBirths+1;
        return Model.Bind(Run,Input);
    };
    const auto Saved=Restored;
    Check(!Compute::ReplayTo(Model.Plan,Model.Previous,Model.Output,Restored,4,MaxSteps,Fail,Produced,
                             Restored,Error) && Restored.Value==Saved.Value && Restored.Step==Saved.Step &&
          Restored.Version==Saved.Version && *Restored.Value==Direct,"partial suffix published");

    const auto Bind=[&](Compute::FRun& Run,std::uint64_t Step)
    {
        return Model.Bind(Run,Records[static_cast<std::size_t>(Step-1)]);
    };
    int JetX=0;
    for (std::size_t I=2; I<Records.size(); ++I)
    {
        const auto& Input=Records[I];
        FSample Next;
        Check(Advance(Direct,Direct.Ticket(Input.Step),Input,Direct) &&
              Compute::ReplayTo(Model.Plan,Model.Previous,Model.Output,Restored,Input.Step,
                                MaxSteps,Bind,Produced,Next,Error),"runtime suffix");
        Check(Next.Value && *Next.Value==Direct && Next.Step==Input.Step &&
              Next.Version==Identify(std::span(Records).first(I+1)),"state or version mismatch");
        if (Input.Step==3)
        {
            Check(Next.Value->Rows().Size()==5 && Next.Value->Pending().empty(),"contact redelivery");
            JetX=Next.Value->Rows().Column<0>()[0];
        }
        Restored=std::move(Next);
    }
    Check(!Restored.Value->Rows().Size(),"final retirement");
    std::printf("replay version=%016llx pending=2 matched=4 retry=1 x=%d end=%016llx\n",
        static_cast<unsigned long long>(Saved.Version),JetX,static_cast<unsigned long long>(Restored.Version));
}

bool Wind(std::string_view Text,std::uint32_t& Value)
{
    const auto End=Text.data()+Text.size();
    const auto Parse=std::from_chars(Text.data(),End,Value);
    return Parse.ec==std::errc{} && Parse.ptr==End && Value<=4;
}

class FReader final : public FEngineBase
{
    std::filesystem::path Path;
    FScript Records=Script;
    bool OnParseCommandLine(int Count,const char* const* Args) override
    {
        if (Count!=4 || !Wind(Args[2],Records[1].Wind) || !Wind(Args[3],Records[2].Wind)) return false;
        const std::string_view Text(Args[1]);
        Path=std::filesystem::absolute(std::u8string(Text.begin(),Text.end()));
        return Path.filename()=="Emitter.masset";
    }
    int OnRun() override try
    {
        auto Files=GetVFS();
        Check(bool(Files),"VFS");
        const auto Parent=Path.parent_path().u8string();
        const auto Mount=Files->MountPhysical("/Content",std::string(Parent.begin(),Parent.end()),10,true);
        Check(Mount.IsValid(),"mount");
        constexpr std::string_view Virtual="/Content/Emitter.masset";
        const auto Id=FAssetGuid::FromPath(Virtual);
        const ComputeAsset::FDemand Wanted{Id,Identify(std::span(Records).first(2)),{2,0}};
        ComputeAsset::TSnapshot<FState> Reader;
        const auto Ticket=Reader.Begin(Wanted,[Id](const IAssetObject& Object){return Load(Object,Id);},Virtual);
        const auto Status=Reader.PumpUntil(Ticket,std::chrono::seconds(8));
        Check(Files->Unmount(Mount),"unmount");
        Check(Status==ComputeAsset::EStatus::Published,"incompatible emitter asset");
        Continue(Reader.Find(Wanted),Records);
        return 0;
    }
    catch (const std::exception& E)
    {
        std::fprintf(stderr,"Emitter replay rejected: %s\n",E.what());
        return 1;
    }
};
} // namespace Example

MAHO_IMPLEMENT_ENGINE(::Example::FReader)
