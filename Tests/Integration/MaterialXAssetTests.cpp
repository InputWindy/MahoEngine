// Copyright (c) 2026 Maho Engine contributors.
#include <EntryPoint.h>
#include <AssetCompiler/AssetCompiler.h>
#include <AssetCompiler/MaterialX.h>
#include <Material/SurfaceAsset.h>
#include <Material/SurfaceDependencies.h>
#include <Runtime/EngineBase.h>
#include <VFS/IVFS.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace
{
using namespace Maho;
using namespace Maho::AssetCompiler;
namespace Fs = std::filesystem;
using FBytes = std::vector<std::byte>;

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "MaterialXAsset line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

bool Write(const Fs::path& File, std::span<const std::byte> Bytes)
{
    std::ofstream Output(File, std::ios::binary | std::ios::trunc);
    Output.write(reinterpret_cast<const char*>(Bytes.data()), static_cast<std::streamsize>(Bytes.size()));
    Output.close();
    return Output.good();
}

bool Text(const Fs::path& File, std::string_view Value)
{
    return Write(File, std::as_bytes(std::span(Value)));
}

FBytes Read(const Fs::path& File)
{
    std::ifstream Input(File, std::ios::binary | std::ios::ate);
    const auto Size = static_cast<std::streamoff>(Input.tellg());
    if (Size <= 0) { return {}; }
    FBytes Bytes(static_cast<std::size_t>(Size));
    Input.seekg(0);
    if (!Input.read(reinterpret_cast<char*>(Bytes.data()), Size)) { return {}; }
    return Bytes;
}

constexpr std::string_view Xml = R"xml(<materialx version="1.39">
  <nodegraph name="Swatch">
    <input name="albedo" type="filename" value="../Textures/Canvas.tga" colorspace="srgb_texture" />
    <image name="fabric" type="color3">
      <input name="file" type="filename" interfacename="albedo" />
      <input name="filtertype" type="string" value="closest" />
      <input name="uaddressmode" type="string" value="clamp" />
      <input name="vaddressmode" type="string" value="clamp" />
    </image>
    <output name="color" type="color3" nodename="fabric" />
  </nodegraph>
  <geompropvalue name="light" type="float">
    <input name="geomprop" type="string" value="gain" />
  </geompropvalue>
  <surface_unlit name="glow" type="surfaceshader">
    <input name="emission_color" type="color3" nodegraph="Swatch" output="color" />
    <input name="emission" type="float" nodename="light" />
    <input name="opacity" type="float" value="0.75" />
  </surface_unlit>
  <surfacematerial name="cloth" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="glow" />
  </surfacematerial>
</materialx>)xml";

#if MAHO_ASSET_MATERIALX
bool CheckDecoded(const FSurfaceDocument& Doc, FAssetGuid Texture)
{
    CHECK(Doc.Model == EDocumentModel::Unlit && Doc.Blend == EDocumentBlend::Translucent);
    CHECK(Doc.Program.IsValid() && Doc.Program.Inputs().OpticalOpacity);
    CHECK(Doc.Textures.size() == 1 && Doc.Textures.front().Guid == Texture && Doc.Textures.front().Path.empty());
    CHECK(Doc.Textures.front().SRGB && Doc.Textures.front().Clamp && Doc.Textures.front().Nearest);
    CHECK(Doc.Parameters.size() == 1 && Doc.Parameters.front().Property == "gain" && Doc.Parameters.front().Required);
    const auto* Binding = Doc.Program.Find(Doc.Parameters.front().Name);
    CHECK(Binding && Binding->Type == EMaterialInput::Float && Binding->Index == 0);
    return true;
}

bool CheckPayload(const FBytes& Image, FAssetGuid Texture)
{
    FAssetHeader Header;
    CHECK(ParseAssetHeader(Image, Header, Image.size()) && Header.Chunks.size() == 2);
    CHECK(Header.AssetType == EAssetType::Material && Header.SchemaVersion == KSurfaceAssetSchemaVersion);
    CHECK(Header.TypeTag == "Maho.SurfaceDocument" && Header.Dependencies == std::vector<FAssetGuid>{ Texture });
    CHECK(Header.SourceHash64 == ComputeAssetHash64(Xml.data(), Xml.size()));
    const auto& Blob = Header.Chunks.back();
    CHECK(Blob.Kind == EAssetChunkKind::DataBlob && Blob.Compression == EAssetCompressionType::None);
    const auto Payload = std::span(Image).subspan(Blob.FileOffset, Blob.CompressedSize);
    CHECK(Payload.size() > 64 && Payload[4] == std::byte{1});
    const std::string_view TextView(reinterpret_cast<const char*>(Payload.data()), Payload.size());
    CHECK(TextView.find("Canvas.tga") == TextView.npos && TextView.find("<materialx") == TextView.npos);
    FSurfaceDocument Doc, Reference;
    std::string Error;
    CHECK(CompileMaterialX(Xml, {}, Reference, Error));
    CHECK(ReadSurfaceAsset(Payload, Doc) && CheckDecoded(Doc, Texture) && Reference.Program.Body == Doc.Program.Body);

    FBytes RoundTrip;
    CHECK(WriteSurfaceAsset(Doc, RoundTrip) && std::ranges::equal(Payload, RoundTrip));
    auto Wrong = Doc;
    Wrong.Textures[0].Guid = {};
    CHECK(!WriteSurfaceAsset(Wrong, RoundTrip) && std::ranges::equal(Payload, RoundTrip));

    // A stale checksum, a truncated blob, or semantically invalid data with a
    // recomputed checksum must leave a previously loaded surface untouched.
    CHECK(!ReadSurfaceAsset(Payload.first(Payload.size() - 1), Doc));
    auto Invalid = [&](std::size_t Offset, unsigned Value)
    {
        FBytes Bad(Payload.begin(), Payload.end() - 8);
        Bad[Offset] = static_cast<std::byte>(Value);
        FAssetBinaryWriter(Bad).WriteU64(ComputeAssetHash64(Bad.data(), Bad.size()));
        return !ReadSurfaceAsset(Bad, Doc) && Doc.Program.Body == Reference.Program.Body;
    };
    CHECK(Invalid(0, 0) && Invalid(4, 99) && Invalid(8, 255) && Invalid(9, 0) && Invalid(13, 255));
    CHECK(Invalid(Payload.size() - 9, 128));
    CHECK(CheckDecoded(Doc, Texture));
    return true;
}

bool CheckRecipe()
{
    using E=ESurfaceOutput;
    FSurfaceDocument Doc, Reload;
    Doc.Source.Name="Plain";
    Doc.Source.Surface="surf.BaseColor=vec3(0.2);";
    FMaterialSourceError Why;
    const Geometry::FDeformation Steps[]{{"offset.z=.25;",.25f}};
    const auto P=Geometry::CompileDeformedSurface(Doc.Source,Steps,Why);
    CHECK(P && P->Silhouette.MaxDisplacement==.25f);
    Doc.Program=*P;
    FBytes Bytes{std::byte{42}};
    CHECK(!WriteSurfaceAsset(Doc,Bytes) && Bytes==FBytes{std::byte{42}});
    Doc.Source.WorldPositionOffset="offset.z=.25;";
    Doc.Source.MaxDisplacement=.25f;
    CHECK(!WriteSurfaceAsset(Doc,Bytes));

    Doc.Source.WorldPositionOffset.clear();
    Doc.Source.MaxDisplacement=0.f;
    Doc.Source.Inputs={{"First",EMaterialInput::Float},{"Second",EMaterialInput::Float}};
    Doc.Source.Varyings={{"V",EMaterialInput::Float,"uv0.x*uv0.x"}};
    Doc.Source.Coverage="alpha*=.5;";
    Doc.Source.Surface="surf.BaseColor=vec3(GetValue(First)+GetVarying(V));SetOpticalOpacity(GetValue(Second));";
    Doc.Blend=EDocumentBlend::Translucent;
    Doc.Parameters={{"First","a",{.5f}},{"Second","b",{.25f}}};
    const auto Initial=CompileMaterialSurface(Doc.Source,Why);
    CHECK(Initial && Initial->Find("First") && Initial->Find("First")->Index==0);
    Doc.Program=*Initial;
    const Geometry::FDeformation Move[]{{"offset.z=GetValue(Second);",.25f},{"offset.x=.125;",.125f}};
    const auto Expected=Geometry::CompileDeformedSurface(Doc.Source,Move,Why);
    CHECK(Geometry::ComposeDeformedDocument(Doc,Move,Why));
    CHECK(Expected && Doc.Program==*Expected);
    CHECK(Doc.Parameters[0].Name=="Second" && !Doc.Program.Find("Second")->IsEditable());
    CHECK(WriteSurfaceAsset(Doc,Bytes) && Bytes[4]==std::byte{2} && ReadSurfaceAsset(Bytes,Reload));
    CHECK(Reload.Program==Doc.Program && Reload.Program.Silhouette.MaxDisplacement==.375f);
    CHECK(Reload.Source.Varyings==Doc.Source.Varyings && Reload.Source.Coverage==Doc.Source.Coverage);
    const auto Position=GetMaterialSurfaceDependencies(Reload.Program,E::Position);
    CHECK(Position && Position->Values==std::vector<bool>({true}));
    const auto Original=Bytes;
    auto Bad=Doc;
    Bad.Program.Bindings.front().Position=false;
    CHECK(!WriteSurfaceAsset(Bad,Bytes));
    Bad=Doc;
    Bad.Program.Varyings.front().Expression="uv0.x";
    CHECK(!WriteSurfaceAsset(Bad,Bytes));
    Bad=Doc;
    Bad.Program.Outputs=E::BaseColor;
    CHECK(!WriteSurfaceAsset(Bad,Bytes) && Bytes==Original);
    // Corrupt the extended output mask and recompute the byte checksum.
    const auto Offset=10+4+Doc.Source.Name.size()+4+Doc.Source.Surface.size();
    Bytes[Offset]=Bytes[Offset+1]=std::byte{0};
    Bytes.resize(Bytes.size()-8);
    FAssetBinaryWriter(Bytes).WriteU64(ComputeAssetHash64(Bytes.data(),Bytes.size()));
    CHECK(!ReadSurfaceAsset(Bytes,Reload) && Reload.Program==Doc.Program);
    return true;
}

// Keep the real decompressed data and vary only the outer metadata.
struct FHeaderOverride final : IAssetObject
{
    explicit FHeaderOverride(const IAssetObject& Resident) : Object(Resident), Header(Resident.GetHeader()) {}
    const IAssetObject& Object;
    FAssetHeader Header;
    FAssetGuid GetGuid() const noexcept override { return Object.GetGuid(); }
    EAssetType GetAssetType() const noexcept override { return Object.GetAssetType(); }
    std::uint64_t GetMemoryFootprintBytes() const noexcept override { return Object.GetMemoryFootprintBytes(); }
    const FAssetHeader& GetHeader() const noexcept override { return Header; }
    const FAssetChunkData* FindChunk(EAssetChunkKind Kind, std::uint16_t Level) const noexcept override
    {
        return Object.FindChunk(Kind, Level);
    }
    std::span<const FAssetChunkData> GetResidentChunks() const noexcept override { return Object.GetResidentChunks(); }
};

// Dropping the last registered decoder may release other assets. Check
// both replacement and explicit removal without re-entering a held lock.
struct FInspectOnDestroy final : IAssetFactory
{
    IAssetService& Service;
    unsigned& Retired;
    FInspectOnDestroy(IAssetService& In, unsigned& Count) : Service(In), Retired(Count) {}
    ~FInspectOnDestroy() override
    {
        (void)Service.GetStats();
        ++Retired;
    }
    std::shared_ptr<IAssetObject> DecodeOnIOThread(const FAssetHeader&,
        std::vector<FAssetChunkData>&&, std::string&) override { return {}; }
};

bool LoadPak(const Fs::path& Pak, FAssetGuid Texture)
{
    auto Vfs = GetVFS();
    auto Assets = GetAssetService();
    CHECK(Vfs && Assets);
    const auto Mount = Vfs->MountPak("/Content", Pak.string(), 10);
    CHECK(Mount.IsValid() && Assets->ScanContentRoot("/Content") == 2);
    FAssetRecord Record;
    CHECK(Assets->FindRecordByPath("/Content/Materials/Cloth.masset", Record));
    CHECK(Record.Dependencies == std::vector<FAssetGuid>{ Texture });
    CHECK(Assets->IsAsyncIOActive());
    unsigned Retired{};
    CHECK(Assets->RegisterFactory(EAssetType::Material, std::make_shared<FInspectOnDestroy>(*Assets,Retired)));
    Assets->UnregisterFactory(EAssetType::Material);
    CHECK(Retired == 1);
    CHECK(Assets->RegisterFactory(EAssetType::Material, std::make_shared<FInspectOnDestroy>(*Assets,Retired)));
    CHECK(Assets->RegisterFactory(EAssetType::Material, std::make_shared<FSurfaceAssetFactory>()));
    CHECK(Retired == 2);
    unsigned Cancelled{};
    auto Cancel = Assets->LoadAsync(Record.Guid, {}, [&](const FAssetLoadCompletion& C)
    {
        if (C.State == EAssetLoadState::Cancelled && !C.Asset) ++Cancelled;
    });
    CHECK(Cancel.IsValid() && Assets->CancelLoad(Cancel) && Assets->Release(Cancel));
    const auto Start = std::chrono::steady_clock::now();
    unsigned Ready{};
    std::shared_ptr<const FSurfaceAsset> Loaded;
    auto Observe = [&](const FAssetLoadCompletion& C)
    {
        auto Typed = std::dynamic_pointer_cast<const FSurfaceAsset>(C.Asset);
        if (C.Guid != Record.Guid || C.State != EAssetLoadState::Ready || !Typed
            || (Loaded && Loaded != Typed)) return;
        ++Ready;
        Loaded = std::move(Typed);
    };
    auto Request = [&] { return Assets->LoadAsync(Record.Guid, {}, [Observe](const FAssetLoadCompletion& C){ Observe(C); }); };
    const auto Handle = Request();
    const auto Shared = Request();
    CHECK(!Ready && Handle.IsValid() && Shared.IsValid());
    Assets->FlushAsyncLoads();
    const auto Cold = std::chrono::steady_clock::now() - Start;
    CHECK(Ready == 2 && Cancelled == 1 && Loaded == Assets->GetAsset(Handle));
    CHECK(CheckDecoded(Loaded->GetDocument(), Texture));
    CHECK(Assets->Release(Shared) && Assets->Release(Handle));

    // Warm residency must reacquire dependencies, even after the last release.
    const auto WarmStart = std::chrono::steady_clock::now();
    constexpr unsigned Requests = 1024;
    const auto Keep = Request();
    CHECK(Keep.IsValid());
    for (unsigned I = 1; I < Requests; ++I)
    {
        const auto H = Request();
        CHECK(H.IsValid() && Assets->Release(H));
    }
    CHECK(Ready == 2);
    Assets->FlushAsyncLoads();
    const auto Warm = std::chrono::steady_clock::now() - WarmStart;
    CHECK(Ready == Requests + 2 && Cancelled == 1 && Assets->CollectGarbage() == 0);
    std::printf("SURF + texture async %.3f ms, %u warm callbacks %.3f us/request, %llu bytes resident surface\n",
        std::chrono::duration<double, std::milli>(Cold).count(), Requests,
        std::chrono::duration<double, std::micro>(Warm).count() / Requests,
        static_cast<unsigned long long>(Loaded->GetMemoryFootprintBytes()));
    FSurfaceDocument Doc;
    {
        const auto Object = Assets->GetAsset(Keep);
        const auto Image = Assets->FindLoadedAsset(Texture);
        CHECK(Object && Image && Image->GetAssetType() == EAssetType::Texture);
        CHECK(ReadSurfaceAsset(*Object, Doc));
        CHECK(Loaded->GetDocument().Program.Body == Doc.Program.Body);
        // Valid transport checksums cannot make a broken SURF document Ready.
        auto Header = Object->GetHeader();
        const auto Resident = Object->GetResidentChunks();
        std::vector<FAssetChunkData> Copy(Resident.begin(), Resident.end());
        auto& Blob = Copy.back();
        CHECK(Blob.Kind == EAssetChunkKind::DataBlob && !Blob.Bytes.empty());
        Blob.Bytes.back() ^= std::byte{1};
        Header.Chunks.back().ContentHash64 = ComputeAssetHash64(Blob.Bytes.data(), Blob.Bytes.size());
        std::string Error;
        CHECK(!FSurfaceAssetFactory{}.DecodeOnIOThread(Header, std::move(Copy), Error) && !Error.empty());
        FHeaderOverride Changed(*Object);
        Changed.Header.Dependencies.clear();
        CHECK(!ReadSurfaceAsset(Changed, Doc));
        Changed.Header = Object->GetHeader();
        Changed.Header.SchemaVersion++;
        CHECK(!ReadSurfaceAsset(Changed, Doc));
        Changed.Header = Object->GetHeader();
        Changed.Header.Chunks[1] = Changed.Header.Chunks[0];
        CHECK(!ReadSurfaceAsset(Changed, Doc));
    }
    Loaded.reset();
    CHECK(Assets->Release(Keep) && Assets->CollectGarbage() == 2);
    Assets->UnregisterFactory(EAssetType::Material);
    Assets->ClearRegistry();
    CHECK(Vfs->Unmount(Mount));
    return CheckDecoded(Doc, Texture);
}

bool RoundTrip(const Fs::path& Root)
{
    const auto Source = Root / "Raw";
    const auto Output = Root / "Cooked";
    const auto Pak = Root / "Materials.mpak";
    const auto File = Source / "Materials/Cloth.MTLX";
    const auto Sidecar = Source / "Materials/Cloth.MTLX.meta";
    const auto Material = Output / "Materials/Cloth.masset";
    const auto Texture = Source / "Textures/Canvas.tga";
    const auto TextureMeta = Source / "Textures/Canvas.tga.meta";
    CHECK(Fs::create_directories(File.parent_path()) && Fs::create_directories(Texture.parent_path()));
    CHECK(Text(File, Xml));
    FCompileOptions Options;
    Options.TargetPlatform = EAssetTargetPlatform::Neutral;
    Options.DdcDirectory = Root / "Cache";
    const auto Cook = [&] { return CompileSingleFile(File, Source, Output, Options); };
    CHECK(!Cook().bSucceeded && !Fs::exists(Sidecar) && !Fs::exists(Material));

    // Uncompressed true-color TGA, one pixel.
    constexpr std::uint8_t Pixel[] = { 0,0,2,0,0,0,0,0,0,0,0,0,1,0,1,0,24,32,5,40,255 };
    CHECK(Write(Texture, std::as_bytes(std::span(Pixel))));
    const auto First = CompileDirectory(Source, Output, Options, Pak);
    for (const auto& Error : First.Errors) { std::fprintf(stderr, "%s\n", Error.c_str()); }
    CHECK(First.bSucceeded && First.AssetsProduced == 2 && First.DdcStepBHits == 0 && Fs::exists(Sidecar));
    const auto Initial = FAssetGuid::FromPath("/Content/Textures/Canvas.masset");
    CHECK(LoadPak(Pak, Initial));
    const auto Original = Read(Material);
    const auto Warm = Cook();
    CHECK(Warm.bSucceeded && Warm.Outputs.size() == 1 && Warm.Outputs[0].bDdcStepBHit
        && !Warm.Outputs[0].bDdcStepAHit && Read(Material) == Original);
    for (const auto& Entry : Fs::directory_iterator(Options.DdcDirectory / "SurfaceStepB"))
    {
        auto Damaged = Read(Entry.path());
        CHECK(Damaged.size() > 8);
        Damaged[2] ^= std::byte{ 1 };
        CHECK(Write(Entry.path(), Damaged));
    }
    const auto Repaired = Cook();
    CHECK(Repaired.bSucceeded && !Repaired.Outputs.front().bDdcStepBHit && Read(Material) == Original);

    constexpr FAssetGuid Replacement{ 12, 345 };
    CHECK(Text(TextureMeta, "{\"guid\":\"" + Replacement.ToString() + "\"}"));
    const auto Changed = Cook();
    CHECK(Changed.bSucceeded && !Changed.Outputs.front().bDdcStepBHit && Read(Material) != Original);
    Options.bEnableCompression = false;
    const auto Plain = Cook();
    CHECK(Plain.bSucceeded && !Plain.Outputs.front().bDdcStepBHit);
    const auto LastSuccess = Read(Material);
    CHECK(CheckPayload(LastSuccess, Replacement));

    using E=ESurfaceOutput;
    FMaterialXVariant Variant;
    Variant.Outputs=E::BaseColor;
    Variant.Deformations={{"offset.z=.125;",.125f},{"offset.x=.25;",.25f}};
    Options.MaterialXVariant=&Variant;
    const auto CheckVariant=[&](bool Hit,float Bound,bool UsesTexture)
    {
        const auto Result=Cook();
        CHECK(Result.bSucceeded && Result.Outputs.size()==1 && Result.Outputs[0].bDdcStepBHit==Hit);
        const auto Bytes=Read(Material);
        FAssetHeader Header;
        CHECK(ParseAssetHeader(Bytes,Header,Bytes.size()) && Header.Chunks.size()==2);
        CHECK(Header.Dependencies.size()==unsigned(UsesTexture));
        const auto& Blob=Header.Chunks.back();
        const auto Payload=std::span(Bytes).subspan(Blob.FileOffset,Blob.CompressedSize);
        FSurfaceDocument Doc;
        CHECK(Payload.size()>16 && Payload[4]==std::byte{2} && ReadSurfaceAsset(Payload,Doc));
        CHECK(Doc.Program.Outputs==(Variant.Outputs|E::Silhouette));
        CHECK(!GetMaterialSurfaceDependencies(Doc.Program,E::Emissive)
            && !GetMaterialSurfaceDependencies(Doc.Program,E::Surface));
        CHECK(Doc.Program.Silhouette.MaxDisplacement==Bound);
        CHECK(Doc.Program.Inputs().Textures==unsigned(UsesTexture));
        FBytes Again;
        CHECK(WriteSurfaceAsset(Doc,Again) && std::ranges::equal(Payload,Again));
        return true;
    };
    CHECK(CheckVariant(false,.375f,true) && CheckVariant(true,.375f,true));
    Variant.Deformations.front().MaxDisplacement=.25f;
    CHECK(CheckVariant(false,.5f,true));
    Variant.Outputs=E::OpticalOpacity;
    CHECK(CheckVariant(false,.5f,false) && CheckVariant(true,.5f,false));
    const auto GoodVariant=Read(Material);
    Variant.Deformations.front().MaxDisplacement=-1.f;
    CHECK(!Cook().bSucceeded && Read(Material)==GoodVariant);
    Variant.Deformations.clear();
    Variant.Outputs=E::Position;
    CHECK(!Cook().bSucceeded && Read(Material)==GoodVariant);
    Options.MaterialXVariant=nullptr;
    CHECK(Cook().bSucceeded && Read(Material)==LastSuccess && CheckRecipe());

    const auto Fails = [&]
    {
        const auto Result = Cook();
        return !Result.bSucceeded && !Result.Error.empty() && Result.Outputs.empty() && Read(Material) == LastSuccess;
    };
    CHECK(Text(TextureMeta, R"({"srgb":false})") && Fails());
    CHECK(Text(TextureMeta, R"({"overrideFormat":"RGBA8_UNorm"})") && Fails());
    CHECK(Text(TextureMeta, R"({"guid":"invalid"})") && Fails());
    CHECK(Text(TextureMeta, "{\"guid\":\"" + Plain.Outputs.front().Guid.ToString() + "\"}") && Fails());
    CHECK(Fs::remove(TextureMeta));
    CHECK(Text(Sidecar, R"({"reflectedTypeName":"Unrelated"})") && Fails());
    CHECK(Fs::remove(Sidecar) && Text(File, "<materialx>") && Fails() && !Fs::exists(Sidecar));
    CHECK(Text(File, Xml));
    Fs::resize_file(File, 4u * 1024u * 1024u + 1u);
    CHECK(Fails() && !Fs::exists(Sidecar));
    CHECK(Write(Root / "Outside.tga", std::as_bytes(std::span(Pixel))));
    for (const auto Filename : { "../../Outside.tga", "file:///outside.tga", "../Wrong.mmat" })
    {
        auto Outside = std::string(Xml);
        constexpr std::string_view Name = "../Textures/Canvas.tga";
        Outside.replace(Outside.find(Name), Name.size(), Filename);
        CHECK(Text(File, Outside) && Fails());
    }
    CHECK(Text(File, Xml) && Text(Source / "Materials/Cloth.mmat", "{}"));
    CHECK(!CompileDirectory(Source, Output, Options, Pak).bSucceeded && Read(Material) == LastSuccess);
    CHECK(LoadPak(Pak, Initial));
    return true;
}
#endif

bool Run(const Fs::path& Root)
{
    FCompileOptions Options;
    Options.bWriteSidecarMeta = false;
    CHECK(DetectAssetTypeFromExtension("Cloth.MTLX") == EAssetType::Material);
    CHECK(Text(Root / "Legacy.mmat", R"({"$type":"Legacy"})"));
    const auto Legacy = CompileSingleFile(Root / "Legacy.mmat", Root, Root / "Legacy", Options);
    FAssetHeader Header;
    CHECK(Legacy.bSucceeded && ParseAssetHeader(Read(Legacy.Outputs.front().OutputFilePath), Header));
    CHECK(Header.AssetType == EAssetType::Material && Header.TypeTag == "Legacy");
#if MAHO_ASSET_MATERIALX
    return RoundTrip(Root);
#else
    CHECK(Text(Root / "Disabled.mtlx", Xml));
    const auto Disabled = CompileSingleFile(Root / "Disabled.mtlx", Root, Root / "Disabled", Options);
    CHECK(!Disabled.bSucceeded && !Disabled.Error.empty() && Disabled.Outputs.empty());
    return true;
#endif
}

class FMaterialXAssetTests final : public FEngineBase
{
    int OnRun() override
    {
        const auto Root = Fs::current_path() / ("MaterialXCook-"
            + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        if (!Fs::create_directory(Root)) { return 1; }
        struct FCleanup
        {
            Fs::path Path;
            ~FCleanup() { std::error_code Ec; Fs::remove_all(Path, Ec); }
        } Cleanup{ Root };
        return Run(Root) ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FMaterialXAssetTests)
