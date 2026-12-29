// Copyright (c) 2026 Maho Engine contributors.
// Offline XML translation, GPUDriven instance binding and linear SDR readback.
#include <AssetCompiler/MaterialX.h>
#include <AssetCompiler/AssetCompiler.h>
#include <Material/SurfaceAsset.h>
#include <VFS/IVFS.h>
#include <filesystem>
#include <fstream>
#include <EntryPoint.h>
#include <GPUDriven/GeometryRenderFeature.h>
#include <GPUDriven/SurfaceDocument.h>
#include <MaterialResolveRenderFeature/MaterialResolveRenderFeature.h>
#include <OutputRenderFeature/OutputRenderFeature.h>
#include <PostProcessRenderFeature/PostProcessRenderFeature.h>
#include <RenderFramework/RenderFramework.h>
#include <RenderScene/IRenderScene.h>
#include <Runtime/EngineBase.h>
#include <TranslucencyRenderFeature/TranslucencyRenderFeature.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <optional>
#include <stdexcept>
#include <thread>

namespace
{
using namespace Maho;
using namespace Maho::Gameplay;
using namespace Maho::GPUDriven;

#define EXPECT(Expr) do { if (!(Expr)) throw std::runtime_error(std::to_string(__LINE__) + " " #Expr); } while (false)

constexpr std::string_view Glass = R"xml(<?xml version="1.0"?>
<materialx version="1.39">
  <texcoord name="uv" type="vector2">
    <input name="index" type="integer" value="0"/>
  </texcoord>
  <image name="map" type="color4">
    <input name="file" type="filename" value="swatch.tga" colorspace="srgb_texture"/>
    <input name="texcoord" type="vector2" nodename="uv"/>
    <input name="filtertype" type="string" value="linear"/>
    <input name="uaddressmode" type="string" value="periodic"/>
    <input name="vaddressmode" type="string" value="periodic"/>
  </image>
  <convert name="rgb" type="color3">
    <input name="in" type="color4" nodename="map"/>
  </convert>
  <geompropvalue name="color" type="color3">
    <input name="geomprop" type="string" value="tint"/>
  </geompropvalue>
  <multiply name="paint" type="color3">
    <input name="in1" type="color3" nodename="rgb"/>
    <input name="in2" type="color3" nodename="color"/>
  </multiply>
  <extract name="alpha" type="float">
    <input name="in" type="color4" nodename="map"/>
    <input name="index" type="integer" value="3"/>
  </extract>
  <normal name="n" type="vector3">
    <input name="space" type="string" value="world"/>
  </normal>
  <viewdirection name="ray" type="vector3">
    <input name="space" type="string" value="world"/>
  </viewdirection>
  <multiply name="v" type="vector3">
    <input name="in1" type="vector3" nodename="ray"/>
    <input name="in2" type="float" value="-1.0"/>
  </multiply>
  <dotproduct name="facing" type="float">
    <input name="in1" type="vector3" nodename="n"/>
    <input name="in2" type="vector3" nodename="v"/>
  </dotproduct>
  <multiply name="opacity" type="float">
    <input name="in1" type="float" nodename="alpha"/>
    <input name="in2" type="float" nodename="facing"/>
  </multiply>
  <surface_unlit name="surface" type="surfaceshader">
    <input name="emission" type="float" value="1"/>
    <input name="emission_color" type="color3" nodename="paint"/>
    <input name="opacity" type="float" nodename="opacity"/>
  </surface_unlit>
  <surfacematerial name="material" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="surface"/>
  </surfacematerial>
</materialx>)xml";

constexpr std::string_view Solid = R"xml(<?xml version="1.0"?>
<materialx version="1.39">
  <surface_unlit name="surface" type="surfaceshader">
    <input name="emission" type="float" value="0.75"/>
    <input name="emission_color" type="color3" value="0,0,1"/>
  </surface_unlit>
  <surfacematerial name="material" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="surface"/>
  </surfacematerial>
</materialx>)xml";

constexpr unsigned Side = 128;
constexpr std::array Materials{FAssetGuid{2,1}, FAssetGuid{2,2}, FAssetGuid{2,3}, FAssetGuid{2,4}};
constexpr std::array Centers{-.625f, -.3125f, 0.f, .3125f, .625f};
constexpr std::array Slots{0u, 1u, 2u, 2u, 3u};
static_assert(!FMaterialSurfaceProgram::IsPortable("SetOpticalOpacity(.5);", true));
static_assert(!FMaterialSurfaceProgram::IsPortable("surf.BaseColor=mp.CameraPosition;", true));
static_assert(FMaterialSurfaceProgram::IsPortable("// SetOpticalOpacity(.5);\nsurf.BaseColor=vec3(1);", true));

struct FPolicy : TExtendRenderPolicy<TRenderTraits<ERenderProfile::GPUDriven>, RenderPolicyMixins::THeadlessSurface>
{
    static constexpr bool bHasInlineFrameHooks = true;
    static void OnBeforeRecordInline(FRenderFrameContext& Context)
    {
        if (!Context.Blackboard || !Context.UserFrameData) return Context.RequestAbort();
        Context.Blackboard->Emplace<FView>(*static_cast<const FView*>(Context.UserFrameData));
        Context.UserFrameData = nullptr;
    }
};
using FRenderer = TRenderFrameworkWithPolicy<FPolicy>;
using FGeometry = TGeometryRenderFeature<TGeometryTraits<Translucency::FAlphaTraits,false>>;
using FWeightedGeometry = TGeometryRenderFeature<TGeometryTraits<Translucency::FWeightedOITTraits,false>>;
using FSelection = TVisibilityRenderFeature<TVisibilityTraits<false,false,false>>;
using FRaster = TMaterialResolveRenderFeature<FGeometry,FSelection>;
using FBlend = Translucency::TRenderFeature<Translucency::FAlphaTraits>;
using FWeightedBlend = Translucency::TRenderFeature<Translucency::FWeightedOITTraits>;
static_assert(FRenderer::SupportsPipeline<FGeometry,FSelection,FRaster,FBlend>());
static_assert(FRenderer::SupportsPipeline<FWeightedGeometry,FSelection,FRaster,FWeightedBlend>());

std::shared_ptr<const FScene> MakeScene()
{
    constexpr FAssetGuid Mesh{1,1};
    FMeshAssetMeta Meta;
    Meta.BoundsMin[0] = -.75f;
    Meta.BoundsMin[1] = -.5f;
    Meta.BoundsMax[0] = .75f;
    Meta.BoundsMax[1] = .5f;
    Meta.BoundingRadius = 1.f;
    for (const auto Id : Materials)
        Meta.MaterialSlots.push_back({"Slot" + std::to_string(Meta.MaterialSlots.size()), Id});
    auto& Desc = Meta.Lods.emplace_back();
    FStaticMeshLodPayload Lod;
    for (unsigned I = 0; I < Centers.size(); ++I)
    {
        Desc.Submeshes.push_back({Desc.IndexCount, 6, Slots[I]});
        for (const auto UV : {FVec2{0,0}, FVec2{1,0}, FVec2{1,1}, FVec2{0,1}})
        {
            auto& V = Lod.Vertices.emplace_back();
            V.Position[0] = Centers[I] + .25f * (UV.X - .5f);
            V.Position[1] = UV.Y - .5f;
            V.Normal[1] = 0;
            V.Normal[2] = I == 3 ? -1.f : 1.f;
            V.UV0[0] = UV.X;
            V.UV0[1] = UV.Y;
        }
        for (const auto J : {0u,1u,2u,0u,2u,3u}) Lod.Indices.push_back(Desc.VertexCount + J);
        Desc.VertexCount += 4;
        Desc.IndexCount += 6;
    }
    FRenderProxy Proxy{};
    Proxy.Object = 1;
    Proxy.Payload = FStaticMeshProxy{Mesh};
    Proxy.RelativePosition = {0,0,.5f};
    Proxy.RelativeWorldAabb = {{-.75f,-.5f,.5f}, {.75f,.5f,.5f}};
    auto Service = GetService<IRenderSceneService>();
    EXPECT(Service);
    auto* Stream = Service->CreateScene(ESpaceDimType::Space3D);
    EXPECT(Stream);
    const auto Snapshot = Stream->Apply({{}, {&Proxy,1}, {}}) ? Stream->Snapshot() : nullptr;
    Service->DestroyScene(Stream);
    EXPECT(Snapshot);
    const FMeshSource Source{Mesh, 0, &Meta, {&Lod,1}, {}};
    auto Backend = CreateBackend();
    EXPECT(Backend);
    std::string Error;
    auto Scene = Backend->Build({Snapshot, {&Source,1}, {}, {}, {}, Materials}, Error);
    if (!Scene) throw std::runtime_error(Error);
    return Scene;
}

// Publish compressed content, unmount it before drawing, and deliberately
// change an instance in flight without reading the source XML a second time.
struct FCookedSwatch
{
    FSurfaceDocument Document;
    std::vector<std::byte> Pixel;
};

FCookedSwatch CookSwatch()
{
    namespace Fs = std::filesystem;
    const auto Root = Fs::current_path() / ("Swatch-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    EXPECT(Fs::create_directory(Root));
    struct FCleanup
    {
        Fs::path Root;
        ~FCleanup() { std::error_code Ec; Fs::remove_all(Root, Ec); }
    } Cleanup{Root};
    const auto Input = Root / "Source", Pak = Root / "Swatch.mpak";
    EXPECT(Fs::create_directory(Input));
    constexpr std::uint8_t Tga[] = {0,0,2,0,0,0,0,0,0,0,0,0,1,0,1,0,32,40,255,255,128,128};
    EXPECT(std::ofstream(Input / "swatch.tga",std::ios::binary).write(reinterpret_cast<const char*>(Tga),sizeof Tga));
    EXPECT(std::ofstream(Input / "glass.mtlx",std::ios::binary) << Glass);
    AssetCompiler::FCompileOptions Options;
    Options.TargetPlatform = EAssetTargetPlatform::Neutral;
    EXPECT(AssetCompiler::CompileDirectory(Input, Root / "Output", Options, Pak).bSucceeded);
    auto Vfs = GetVFS();
    auto Assets = GetAssetService();
    EXPECT(Vfs && Assets && Assets->RegisterFactory(EAssetType::Material, std::make_shared<FSurfaceAssetFactory>()));
    const auto Mount = Vfs->MountPak("/Content", Pak.string(), 10);
    EXPECT(Mount.IsValid() && Assets->ScanContentRoot("/Content") == 2);
    const auto Handle = Assets->LoadAsync(FAssetGuid::FromPath("/Content/glass.masset"));
    EXPECT(Handle.IsValid());
    Assets->FlushAsyncLoads();
    FCookedSwatch Result;
    {
        auto Surface = std::dynamic_pointer_cast<const FSurfaceAsset>(Assets->GetAsset(Handle));
        EXPECT(Surface && Surface->GetDocument().Textures.size() == 1);
        Result.Document = Surface->GetDocument();
        const auto Image = Assets->FindLoadedAsset(Result.Document.Textures.front().Guid);
        EXPECT(Image && Image->GetAssetType() == EAssetType::Texture);
        const auto* Meta = Image->FindChunk(EAssetChunkKind::Metadata);
        const auto* Mip = Image->FindChunk(EAssetChunkKind::TextureMip);
        FTextureAssetMeta Desc;
        EXPECT(Meta && Mip && DeserializeTextureMeta(Meta->Bytes, Desc)
            && Desc.Format == EAssetTextureFormat::RGBA8_SRGB && Desc.Width == 1 && Desc.Height == 1);
        Result.Pixel = Mip->Bytes;
    }
    EXPECT(Assets->Release(Handle) && Assets->CollectGarbage() == 2);
    Assets->UnregisterFactory(EAssetType::Material);
    Assets->ClearRegistry();
    EXPECT(Vfs->Unmount(Mount));
    return Result;
}

std::vector<FSurface> BindRows(const FSurfaceImage& Image, std::string& Tint, FSurfaceDocument Painted)
{
    std::string Error;
    FSurfaceDocument Plain;
    if (!AssetCompiler::CompileMaterialX(Solid, {}, Plain, Error)) throw std::runtime_error(Error);
    EXPECT(Plain.Blend == EDocumentBlend::Opaque && !Plain.Program.Inputs().OpticalOpacity);
    EXPECT(Painted.Blend == EDocumentBlend::Translucent && Painted.Model == EDocumentModel::Unlit);
    EXPECT(Painted.Program.Inputs().OpticalOpacity && !Painted.Program.IsValid(true));
    EXPECT(Painted.Program.Silhouette.Coverage.empty() && Painted.Textures.size() == 1);
    const auto& Map = Painted.Textures.front();
    EXPECT(Map.Path.empty() && Map.Guid.IsValid() && Map.SRGB && !Map.Nearest && !Map.Clamp);
    const auto Field = std::ranges::find(Painted.Parameters, "tint", &FSurfaceParameter::Property);
    EXPECT(Field != Painted.Parameters.end() && Field->Required);
    Tint = Field->Name;
    const std::array Samples{FSurfaceSample{Map.Name,Image}};
    const std::array Red{FSurfaceProperty{"tint",{1,0,0,0}}};
    const std::array Green{FSurfaceProperty{"tint",{0,1,0,0}}};
    std::vector<FSurface> Rows(Materials.size());
    if (!BindSurfaceDocument(Plain, Materials[0], {}, {}, Rows[0], Error)
        || !BindSurfaceDocument(Painted, Materials[1], Red, Samples, Rows[1], Error)
        || !BindSurfaceDocument(Painted, Materials[2], Green, Samples, Rows[2], Error))
        throw std::runtime_error(Error);
    // Invalid rebinding must leave the existing row intact.
    const std::array Duplicate{Red.front(), Green.front()};
    EXPECT(!BindSurfaceDocument(Painted, Materials[3], {}, Samples, Rows[1], Error) && !Error.empty());
    EXPECT(!BindSurfaceDocument(Painted, Materials[3], Green, {}, Rows[1], Error) && !Error.empty());
    EXPECT(!BindSurfaceDocument(Painted, Materials[3], Duplicate, Samples, Rows[1], Error) && !Error.empty());
    auto Invalid = Plain;
    Invalid.Blend = EDocumentBlend::Translucent;
    EXPECT(!BindSurfaceDocument(Invalid, Materials[3], {}, {}, Rows[1], Error) && !Error.empty());
    EXPECT(Rows[1].Material == Materials[1] && Rows[1].Values != Rows[2].Values);

    // Combine optical opacity with an independent constant coverage program.
    // Compiling either the view or the optical output in coverage must fail.
    FMaterialSourceError Diagnostic;
    auto Combined = Painted.Source;
    for (const auto* Forbidden : {"alpha = mp.CameraPosition.x;", "SetOpticalOpacity(.5);"})
    {
        Combined.Coverage = Forbidden;
        EXPECT(!CompileMaterialSurface(Combined, Diagnostic) && Diagnostic.Stage == "Coverage");
    }
    Combined.Coverage = "alpha *= .5;";
    auto Program = CompileMaterialSurface(Combined, Diagnostic);
    if (!Program) throw std::runtime_error(Diagnostic.Message());
    Painted.Source = std::move(Combined);
    Painted.Program = std::move(*Program);
    if (!BindSurfaceDocument(Painted, Materials[3], Green, Samples, Rows[3], Error))
        throw std::runtime_error(Error);
    return Rows;
}

void ReadSwatches(FRenderer& Renderer, FTaskSystem& Tasks, FView& View, int Shift, bool Blue)
{
    // One world unit spans Side/2 pixels. The camera translates parallel to
    // the strip; sample the same world points as their screen positions move.
    const float CameraX = float(Shift) * 2.f / Side;
    View.DirectCamera = {CameraX,0,1};
    View.ViewProjection[12] = -CameraX;
    const auto Frame = Tasks.Frame() + 1;
    EXPECT(Tasks.Advance(Frame).Frame == Frame);
    const auto Result = Renderer.RenderFrame(Tasks,{.UserFrameData=&View});
    if (!Result) throw std::runtime_error(std::string(Renderer.GetLastError()));
    Tasks.Wait(Result.Task);
    EXPECT(Result.GetStatus() == ERDGSubmitStatus::Accepted);
    std::uint32_t Width{}, Height{};
    std::vector<std::byte> Data;
    EXPECT(Renderer.GetRDG()->ReadbackRenderTarget("Output.Color", Result.Slot, Width, Height, Data));
    EXPECT(Width == Side && Height == Side && Data.size() == Side * Side * 4);
    const auto Check = [&](int X, FShaderFloat4 RGBA)
    {
        for (unsigned C = 0; C < 4; ++C)
        {
            const auto Got = std::to_integer<int>(Data[(Side / 2 * Side + X) * 4 + C]);
            const auto Want = std::lround(255.f * RGBA[C]);
            if (std::abs(Got - Want) > 2)
                throw std::runtime_error("Pixel x=" + std::to_string(X) + " channel " + std::to_string(C)
                    + " expected " + std::to_string(Want) + " got " + std::to_string(Got));
        }
    };
    Check(0,{});
    for (unsigned I = 0; I < Centers.size(); ++I)
    {
        const int X = int((1.f + Centers[I]) * (Side / 2)) - Shift;
        const float Dx = Centers[I] + 1.f / Side - CameraX;
        const float Dy = 1.f / Side;
        const float Dot = .5f / std::sqrt(Dx*Dx + Dy*Dy + .25f);
        const float A = (128.f / 255.f) * Dot * (I == 4 ? .5f : 1.f);
        // sRGB(128) decodes to 0.21586. Alpha is always linear.
        if (!I) Check(X,{0,0,.75f,1});
        else if (I == 3) Check(X,{}); // Same row as quad 2, reversed normal.
        else if (I == 1 && Blue) Check(X,{0,0,A,A});
        else if (I == 1) Check(X,{A * .21586f,0,0,A});
        else Check(X,{0,A,0,A});
    }
}

struct FTexture
{
    FRenderer& Renderer;
    IRHI& Device;
    FSurfaceImage Image{};
    FGeometryBackend* Attached{};

    void Upload(std::span<const std::byte> Pixel)
    {
        EXPECT(Pixel.size() == 4);
        Image.Desc = {1,1,1,ERHIFormat::R8G8B8A8_SRGB,
            ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst,"MaterialX.Swatch"};
        Image.Texture = Device.CreateTexture(Image.Desc);
        EXPECT(Image.Texture.IsValid() && Device.UploadTextureBlocking(Image.Texture, Pixel));
        Image.BindlessIndex = Device.RegisterBindlessTexture(Image.Texture, ERHISamplerType::LinearRepeat);
        EXPECT(Image.BindlessIndex != KInvalidBindlessIndex);
    }
    ~FTexture()
    {
        if (Attached && (!Renderer.WaitForSubmissions() || !Renderer.DetachExternalFeature(Attached)
            || !Attached->WasReleased()))
        {
            Renderer.Shutdown();
            return;
        }
        if (Image.BindlessIndex != KInvalidBindlessIndex) Device.UnregisterBindlessTexture(Image.BindlessIndex);
        if (Image.Texture.IsValid()) Device.DestroyTexture(Image.Texture);
    }
};

class FMaterialXRenderTests final : public FEngineBase
{
    int OnRun() override try
    {
        auto Device = GetRHI();
        EXPECT(Device);
        FSelection Selection;
        FRaster Raster;
        FBlend Blend;
        FWeightedBlend Weighted;
        TPostProcessRenderFeature<FDesktopPostProcessTraits> Post({EToneMapping::Clamp});
        TOutputRenderFeature<FOutputTraits> Output;
        std::optional<FGeometry> Geometry;
        std::optional<FWeightedGeometry> WeightedGeometry;
        FRenderer Renderer;
        FRenderFrameworkDesc Desc;
        Desc.InitialExtent = {Side, Side};
        Desc.DebugName = "MaterialX";
        if (!Renderer.Initialize(WorkerPool(), std::move(Desc)))
            throw std::runtime_error(std::string(Renderer.GetLastError()));
        {
            FTexture Texture{Renderer,*Device};
            auto Cooked = CookSwatch();
            Texture.Upload(Cooked.Pixel);
            std::string Tint;
            auto Rows = BindRows(Texture.Image, Tint, std::move(Cooked.Document));
            for (auto Mode : {ESurfaceBlend::Opaque, ESurfaceBlend::Masked})
            {
                auto Wrong = Rows[1];
                Wrong.Blend = Mode;
                Geometry.emplace(std::vector<FSurface>{std::move(Wrong)});
                if (Renderer.AttachExternalFeature(&*Geometry)) Texture.Attached = &*Geometry;
                EXPECT(!Texture.Attached && Geometry->WasReleased()
                    && Geometry->GetAttachError().find("SetOpticalOpacity") != std::string_view::npos);
            }
            Geometry.emplace(Rows);
            WeightedGeometry.emplace(std::move(Rows));
            EXPECT(Renderer.AttachExternalFeature(&Selection) && Renderer.AttachExternalFeature(&Raster));
            EXPECT(Renderer.AttachExternalFeature(&Post) && Renderer.AttachExternalFeature(&Output));
            auto& Material = *Renderer.GetMaterial();
            FView View{};
            View.Scene = MakeScene();
            // With exactly one layer per pixel, both compositors must agree.
            const auto Run = [&](FGeometryBackend& Mesh, IRenderFeature& Composite)
            {
                if (!Renderer.AttachExternalFeature(&Mesh))
                    throw std::runtime_error(std::string(Mesh.GetAttachError()));
                Texture.Attached = &Mesh;
                EXPECT(Renderer.AttachExternalFeature(&Composite));
                FMaterialCompileDiagnostic Diagnostic;
                const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(40);
                while (Mesh.GetProgramState(&Diagnostic) == EMaterialPermutationState::Pending)
                {
                    Material.PumpAsyncCompilations();
                    EXPECT(std::chrono::steady_clock::now() < Deadline);
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                if (!Mesh.IsReady()) throw std::runtime_error(Diagnostic.Message + " " + Diagnostic.RawCompilerLog);
                ReadSwatches(Renderer, TaskSystem(), View, 0, false);
                const auto Compiles = Material.GetStats().ShaderCompileCount;
                ReadSwatches(Renderer, TaskSystem(), View, -8, false);
                EXPECT(Mesh.SetSurfaceValue(Materials[1], Tint, {0,0,1,0}));
                ReadSwatches(Renderer, TaskSystem(), View, -8, true);
                EXPECT(Material.GetStats().ShaderCompileCount == Compiles);
                EXPECT(Renderer.WaitForSubmissions() && Renderer.DetachExternalFeature(&Composite));
                EXPECT(Renderer.DetachExternalFeature(&Mesh) && Mesh.WasReleased());
                Texture.Attached = nullptr;
            };
            Run(*Geometry, Blend);
            Run(*WeightedGeometry, Weighted);
        }
        EXPECT(Geometry->WasReleased() && !Device->GetCounters().ValidationErrors);
        Renderer.Shutdown();
        std::puts("MaterialX XML, independent rows, sRGB, coverage, camera, tint, alpha and weighted OIT passed");
        return 0;
    }
    catch (const std::exception& Error)
    {
        std::fprintf(stderr, "MaterialX readback failed: %s\n", Error.what());
        return 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FMaterialXRenderTests)
