// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeBake/Data.h>
#include <Asset/AssetFormat.h>
#include <AssetCompiler/AssetCompiler.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <limits>
#include <utility>

namespace Maho::ComputeBake
{
namespace
{
namespace Fs = std::filesystem;
using FBytes = std::vector<std::byte>;
constexpr std::size_t MaxOverhead = 65536;

bool Word(char C)
{
    return (C >= 'A' && C <= 'Z') || (C >= 'a' && C <= 'z')
        || (C >= '0' && C <= '9') || C == '-' || C == '_';
}

std::string Fold(std::string Name)
{
    for (char& C : Name)
        if (C >= 'A' && C <= 'Z') C = static_cast<char>(C - 'A' + 'a');
    return Name;
}

bool Reserved(std::string_view Stem)
{
    return Stem == "con" || Stem == "aux" || Stem == "nul" || Stem == "prn"
        || (Stem.size() == 4 && (Stem.starts_with("com") || Stem.starts_with("lpt"))
            && Stem.back() >= '0' && Stem.back() <= '9');
}

// The caller owns Root. Do not follow redirected child directories, accept
// special files, or let two spellings of one file acquire different GUIDs.
bool OutputFile(const Fs::path& Path)
{
    const auto Status = Fs::symlink_status(Path);
    if (!Fs::exists(Status)) return true;
    if (!Fs::is_regular_file(Status)) return false;
    for (const auto& Entry : Fs::directory_iterator(Path.parent_path()))
        if (Entry.path().filename() == Path.filename()) return true;
    return false;
}

bool SeparateCache(const Fs::path& Cache, const Fs::path& Source, const Fs::path& Content, const Fs::path& Stage)
{
    if (Cache.empty()) return true;
    auto Parent = Fs::weakly_canonical(Fs::absolute(Cache));
    while (!Parent.empty() && Parent != Parent.root_path())
    {
        if (Fs::exists(Parent) && (Fs::equivalent(Parent, Source) || Fs::equivalent(Parent, Content)
            || Fs::equivalent(Parent, Stage))) return false;
        Parent = Parent.parent_path();
    }
    return true;
}

bool Write(const Fs::path& Path, std::span<const std::byte> Data)
{
    std::ofstream File(Path, std::ios::binary | std::ios::trunc);
    File.write(reinterpret_cast<const char*>(Data.data()), static_cast<std::streamsize>(Data.size()));
    File.close();
    return File.good();
}

FBytes Read(const Fs::path& Path, std::size_t Limit)
{
    std::ifstream File(Path, std::ios::binary | std::ios::ate);
    const auto Size = static_cast<std::streamoff>(File.tellg());
    if (Size <= 0 || static_cast<std::uint64_t>(Size) > Limit) return {};
    FBytes Data(static_cast<std::size_t>(Size));
    File.seekg(0);
    if (!File.read(reinterpret_cast<char*>(Data.data()), static_cast<std::streamsize>(Size))) return {};
    return Data;
}

bool Unchanged(const Fs::path& Path, std::span<const std::byte> Bytes)
{
    if (!Fs::exists(Path) || Fs::file_size(Path) != Bytes.size()) return false;
    std::ifstream File(Path, std::ios::binary);
    std::array<std::byte, 16384> Buffer;
    while (!Bytes.empty())
    {
        const auto Count = std::min(Bytes.size(), Buffer.size());
        if (!File.read(reinterpret_cast<char*>(Buffer.data()), static_cast<std::streamsize>(Count))
            || !std::ranges::equal(std::span(Buffer).first(Count), Bytes.first(Count))) return false;
        Bytes = Bytes.subspan(Count);
    }
    return true;
}

struct FStage
{
    const Fs::path& Path;
    bool Keep{};
    ~FStage() { if (!Keep) { std::error_code Ec; Fs::remove_all(Path, Ec); } }
};

struct FChange
{
    Fs::path Incoming, Target;
    std::span<const std::byte> Bytes;
    Fs::path Backup{};
    bool Changed{};
};

// All allocations and backups precede the first rename. The runtime asset
// is the commit point. There is never an unlink-before-replace interval.
bool Publish(FStage& Stage, std::array<FChange, 3> Files, std::string& Error)
{
    for (auto& F : Files)
    {
        if (Unchanged(F.Target, F.Bytes)) continue;
        F.Changed = true;
        if (&F != &Files.back() && Fs::exists(F.Target))
        {
            F.Backup = F.Incoming;
            F.Backup += ".previous";
            Fs::copy_file(F.Target, F.Backup);
        }
    }
    for (std::size_t I = 0; I < Files.size(); ++I)
    {
        if (!Files[I].Changed) continue;
        std::error_code Ec;
        Fs::rename(Files[I].Incoming, Files[I].Target, Ec);
        if (!Ec) continue;
        while (I)
        {
            const auto& F = Files[--I];
            if (!F.Changed) continue;
            std::error_code Undo;
            if (F.Backup.empty()) Fs::remove(F.Target, Undo);
            else Fs::rename(F.Backup, F.Target, Undo);
            if (Undo) Stage.Keep = true;
        }
        Error = "Could not publish data asset: " + Ec.message();
        if (Stage.Keep) Error += ". Rollback incomplete. Preserve the .bake- directory for recovery.";
        return false;
    }
    return true;
}

// Generic DataStepB hits are opaque file images. Validate the exact two
// uncompressed chunks before replacing a working runtime asset.
bool Verified(const AssetCompiler::FCompiledAssetOutput& File, std::span<const std::byte> Payload,
              FAssetGuid Guid, std::string_view VirtualPath, std::string_view TypeTag, FBytes& Image)
{
    Image = Read(File.OutputFilePath, Payload.size() + MaxOverhead);
    FAssetHeader H;
    if (File.Guid != Guid || File.VirtualPath != VirtualPath || File.OutputBytes != Image.size()
        || File.AssetType != EAssetType::DataAsset || !ParseAssetHeader(Image, H, Image.size())
        || H.Guid != Guid || H.VirtualPath != VirtualPath || H.AssetType != EAssetType::DataAsset
        || H.SchemaVersion != 1 || H.Flags || H.TargetPlatform != EAssetTargetPlatform::Neutral
        || H.TypeTag != TypeTag || !H.Dependencies.empty() || H.Chunks.size() != 2
        || H.SourceHash64 != ComputeAssetHash64(Payload.data(), Payload.size())) return false;
    const auto Align = [](std::size_t N) { return (N + 15u) & ~std::size_t{15}; };
    const auto Zero = [&](std::size_t Begin, std::size_t End)
    {
        return End <= Image.size() && std::ranges::all_of(std::span(Image).subspan(Begin, End - Begin),
            [](std::byte B) { return B == std::byte{}; });
    };
    const auto Header = KAssetFixedHeaderBytes + 8u + VirtualPath.size() + TypeTag.size() + 2u * KAssetChunkDescBytes;
    if (H.TotalHeaderSize != Align(Header) || !Zero(Header, Align(Header))
        || !Zero(KAssetFixedHeaderBytes - 8u, KAssetFixedHeaderBytes)) return false;
    FBytes Info;
    SerializeDataAssetMeta({EAssetDataEncoding::Raw, 0, static_cast<std::uint32_t>(Payload.size()), H.TypeTag}, Info);
    auto Offset = Align(Header);
    const auto Check = [&](const FAssetChunkDesc& C, EAssetChunkKind Kind, std::span<const std::byte> Raw)
    {
        if (C.Kind != Kind || C.LevelIndex || C.Flags || C.Reserved || C.Compression != EAssetCompressionType::None
            || C.UncompressedSize != Raw.size() || C.CompressedSize != Raw.size() || C.FileOffset != Offset
            || C.ContentHash64 != ComputeAssetHash64(Raw.data(), Raw.size())) return false;
        const auto End = Offset + Raw.size();
        Offset = Align(End);
        if (!Zero(End, Offset)) return false;
        return std::ranges::equal(std::span(Image).subspan(static_cast<std::size_t>(C.FileOffset), Raw.size()), Raw);
    };
    return Check(H.Chunks[0], EAssetChunkKind::Metadata, Info)
        && Check(H.Chunks[1], EAssetChunkKind::DataBlob, Payload) && Offset == Image.size();
}
}

bool CookData(const FDataCodec& Codec, std::string_view Name, const Fs::path& Root, const Fs::path& Cache,
              FDataProduct& Product, std::string& Error) try
{
    Error.clear();
    if (Root.empty() || Root.native().find(Fs::path::value_type{}) != Fs::path::string_type::npos
        || Cache.native().find(Fs::path::value_type{}) != Fs::path::string_type::npos
        || Name.empty() || Name.size() > 128 || !std::ranges::all_of(Name, Word) || Reserved(Fold(std::string(Name))))
    {
        Error = "Expected output directory and an ASCII asset stem";
        return false;
    }
    if (Codec.TypeTag.empty() || Codec.TypeTag.size() > 512 || !Codec.Accept || !Codec.Encode
        || !std::ranges::all_of(Codec.TypeTag, [](char C) { return Word(C) || C == '.'; })
        || !Codec.MaxBytes || Codec.MaxBytes > std::numeric_limits<std::uint32_t>::max()
        || Codec.MaxBytes > std::numeric_limits<std::size_t>::max() - MaxOverhead)
    {
        Error = "Invalid data codec or size limit";
        return false;
    }
    FDataProduct Next{};
    const std::string Stem(Name);
    Next.Source = Root / "Source" / (Stem + ".mdata");
    Next.Asset = Root / "Content" / (Stem + ".masset");
    const auto VirtualPath = "/Content/" + Stem + ".masset";
    Next.Guid = FAssetGuid::FromPath(VirtualPath);
    std::string Meta = R"({"reflectedTypeName":")" + std::string(Codec.TypeTag) + R"(","compression":"None")";
    if (Codec.ProducerRevision)
        Meta += R"(,"producerRevision":)" + std::to_string(Codec.ProducerRevision);
    Meta += '}';
    const auto SidecarPath = Root / "Source" / (Stem + ".mdata.meta");
    Fs::create_directories(Root);
    const auto Stage = Root / (".bake-" + Fold(Stem));
    if (!Fs::create_directory(Stage))
    {
        Error = "Bake target busy or interrupted. Check .bake-" + Fold(Stem);
        return false;
    }
    FStage Guard{Stage};
    const auto Source = Next.Source.parent_path();
    const auto Content = Next.Asset.parent_path();
    Fs::create_directory(Source);
    Fs::create_directory(Content);
    if (!Fs::is_directory(Fs::symlink_status(Source)) || !Fs::is_directory(Fs::symlink_status(Content))
        || !OutputFile(Next.Source) || !OutputFile(SidecarPath) || !OutputFile(Next.Asset)
        || !SeparateCache(Cache, Source, Content, Stage))
    {
        Error = "Unsafe bake destination, inconsistent filename case or overlapping cache";
        return false;
    }
    const auto Accept = [&](const FBytes& Blob)
    {
        return !Blob.empty() && Blob.size() <= Codec.MaxBytes && Codec.Accept(Blob);
    };
    FBytes Blob;
    if (std::ranges::equal(Read(SidecarPath, Meta.size()), std::as_bytes(std::span(Meta))))
        Blob = Read(Next.Source, Codec.MaxBytes);
    Next.ReusedSource = Accept(Blob);
    if (!Next.ReusedSource)
    {
        Blob.clear();
        if (!Codec.Encode(Blob, Error) || !Accept(Blob))
        {
            if (Error.empty()) Error = "Invalid, incomplete or oversized encoded data";
            return false;
        }
    }

    const auto Raw = Stage / Next.Source.filename();
    const auto Sidecar = Stage / SidecarPath.filename();
    if (!Write(Raw, Blob) || !Write(Sidecar, std::as_bytes(std::span(Meta))))
    {
        Error = "Could not stage encoded data";
        return false;
    }
    AssetCompiler::FCompileOptions Options;
    Options.TargetPlatform = EAssetTargetPlatform::Neutral;
    Options.DdcDirectory = Cache;
    Options.bEnableCompression = false;
    Options.bRawDataBlob = true;
    for (;;)
    {
        const auto Built = AssetCompiler::CompileSingleFile(Raw, Stage, Stage, Options);
        if (!Built.bSucceeded || Built.Outputs.size() != 1)
        {
            Error = Built.Error.empty() ? "Could not compile data asset" : Built.Error;
            return false;
        }
        const auto& File = Built.Outputs.front();
        FBytes Image;
        if (Verified(File, Blob, Next.Guid, VirtualPath, Codec.TypeTag, Image))
        {
            Next.ReusedPackage = File.bDdcStepBHit;
            if (!Publish(Guard, {{{Raw, Next.Source, Blob},
                                  {Sidecar, SidecarPath, std::as_bytes(std::span(Meta))},
                                  {File.OutputFilePath, Next.Asset, Image}}}, Error)) return false;
            Product = std::move(Next);
            return true;
        }
        if (!File.bDdcStepBHit || Options.DdcDirectory.empty())
        {
            Error = "Cooked data asset failed verification";
            return false;
        }
        // Cache ownership stays with AssetCompiler. Retry once from source.
        Next.RejectedPackage = true;
        Options.DdcDirectory.clear();
    }
}
catch (const std::exception& E)
{
    Error = E.what();
    return false;
}
}
