// Copyright (c) 2026 Maho Engine contributors.
// Offline XML translation, GPUDriven instance binding and linear SDR readback.
#include <AssetCompiler/MaterialX.h>
#include <AssetCompiler/AssetCompiler.h>
#include <Material/SurfaceAsset.h>
#include <Material/SurfaceDependencies.h>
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
#include "ComputeSurface/Fixture.h"
#include "RenderTestPolicies.h"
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
  <geompropvalue name="gain" type="float">
    <input name="geomprop" type="string" value="power"/>
    <input name="default" type="float" value="0"/>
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
    <input name="emission" type="float" nodename="gain"/>
    <input name="emission_color" type="color3" nodename="paint"/>
    <input name="opacity" type="float" nodename="opacity"/>
  </surface_unlit>
  <surfacematerial name="material" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="surface"/>
  </surfacematerial>
</materialx>)xml";

constexpr std::string_view Solid = R"xml(<?xml version="1.0"?>
<materialx version="1.39">
  <geompropvalue name="alpha" type="float">
    <input name="geomprop" type="string" value="fade"/>
  </geompropvalue>
  <surface_unlit name="surface" type="surfaceshader">
    <input name="emission" type="float" value="0.75"/>
    <input name="emission_color" type="color3" value="0,0,1"/>
    <input name="opacity" type="float" nodename="alpha"/>
  </surface_unlit>
  <surfacematerial name="material" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="surface"/>
  </surfacematerial>
</materialx>)xml";

// A published graph supplies one image to two outputs. Standard Surface
// needs color3 opacity even though the authored mask is always scalar.
constexpr std::string_view Film = R"xml(<materialx version="1.38">
  <nodegraph name="Sheet">
    <input name="file" type="filename" value="swatch.tga" colorspace="srgb_texture"/>
    <input name="fade" type="float" value="0.5"/>
    <image name="map" type="color4"><input name="file" type="filename" interfacename="file"/></image>
    <convert name="rgb" type="color3"><input name="in" type="color4" nodename="map"/></convert>
    <extract name="alpha" type="float">
      <input name="in" type="color4" nodename="map"/><input name="index" type="integer" value="3"/>
    </extract>
    <multiply name="mask" type="float">
      <input name="in1" type="float" nodename="alpha"/><input name="in2" type="float" interfacename="fade"/>
    </multiply>
    <convert name="gray" type="color3"><input name="in" type="float" nodename="mask"/></convert>
    <output name="base" type="color3" nodename="rgb"/>
    <output name="opacity" type="color3" nodename="gray"/>
  </nodegraph>
  <standard_surface name="surface" type="surfaceshader">
    <input name="base" type="float" value="1"/>
    <input name="base_color" type="color3" nodegraph="Sheet" output="base"/>
    <input name="opacity" type="color3" nodegraph="Sheet" output="opacity"/>
  </standard_surface>
  <surfacematerial name="film" type="material">
    <input name="surfaceshader" type="surfaceshader" nodename="surface"/>
  </surfacematerial>
</materialx>)xml";

constexpr unsigned Side = 128;
constexpr std::array Materials{FAssetGuid{2,1}, FAssetGuid{2,2}, FAssetGuid{2,3}, FAssetGuid{2,4}, FAssetGuid{2,5}};
constexpr std::array Centers{-.625f, -.3125f, 0.f, .3125f, .625f, -.875f};
constexpr std::array Slots{0u, 1u, 2u, 2u, 3u, 4u};
static_assert(!FMaterialSurfaceProgram::IsPortable("SetOpticalOpacity(.5);", true));
static_assert(!FMaterialSurfaceProgram::IsPortable("surf.BaseColor=mp.CameraPosition;", true));
static_assert(FMaterialSurfaceProgram::IsPortable("// SetOpticalOpacity(.5);\nsurf.BaseColor=vec3(1);", true));

struct FPolicy : RenderTests::FOfflineDriven
{
    static constexpr bool bHasInlineFrameHooks = true;
    static void OnBeforeRecordInline(FRenderFrameContext& Context)
    {
        if (!Context.Blackboard || !Context.UserFrameData) return Context.RequestAbort();
        Context.Blackboard->Emplace<FView>(*static_cast<const FView*>(Context.UserFrameData));
        Context.UserFrameData = nullptr;
    }
};
using FRenderer = TRenderFramework<FPolicy>;
using FGeometry = TGeometryRenderFeature<TGeometryTraits<Translucency::FAlphaTraits,false>>;
using FWeightedGeometry = TGeometryRenderFeature<TGeometryTraits<Translucency::FWeightedOITTraits,false>>;
using FSelection = TVisibilityRenderFeature<TVisibilityTraits<false,false,false>>;
using FRaster = TMaterialResolveRenderFeature<FGeometry,FSelection>;
using FBlend = Translucency::TRenderFeature<Translucency::FAlphaTraits>;
using FWeightedBlend = Translucency::TRenderFeature<Translucency::FWeightedOITTraits>;
static_assert(FRenderer::SupportsPipeline<FGeometry,FSelection,FRaster,FBlend>());
static_assert(FRenderer::SupportsPipeline<FWeightedGeometry,FSelection,FRaster,FWeightedBlend>());

std::shared_ptr<const FScene> MakeScene(std::span<const float> Bounds)
{
    constexpr FAssetGuid Mesh{1,1};
    FMeshAssetMeta Meta;
    Meta.BoundsMin[0] = -1.f;
    Meta.BoundsMin[1] = -.5f;
    Meta.BoundsMax[0] = .75f;
    Meta.BoundsMax[1] = .5f;
    Meta.BoundingRadius = 1.125f;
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
    Proxy.RelativeWorldAabb = {{-1.f,-.5f,.5f}, {.75f,.5f,.5f}};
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
    auto Scene = Backend->Build({Snapshot, {&Source,1}, {}, {}, {}, Materials, Bounds}, Error);
    if (!Scene) throw std::runtime_error(Error);
    return Scene;
}

// Publish compressed content, unmount it before drawing, and deliberately
// change an instance in flight without reading the source XML a second time.
struct FCookedSwatch
{
    FSurfaceDocument Document, Standard;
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
    EXPECT(std::ofstream(Input / "film.mtlx",std::ios::binary) << Film);
    AssetCompiler::FCompileOptions Options;
    Options.TargetPlatform = EAssetTargetPlatform::Neutral;
    AssetCompiler::FMaterialXVariant Variant;
    Variant.Outputs = ESurfaceOutput::BaseColor | ESurfaceOutput::OpticalOpacity;
    Variant.Deformations = {{"offset.x=.015625;",.015625f},{"offset.x=.015625;",.015625f}};
    Options.MaterialXVariant = &Variant;
    const auto Report = AssetCompiler::CompileDirectory(Input, Root / "Output", Options, Pak);
    for (const auto& Error : Report.Errors) std::fprintf(stderr,"%s\n",Error.c_str());
    EXPECT(Report.bSucceeded);
    auto Vfs = GetVFS();
    auto Assets = GetAssetService();
    EXPECT(Vfs && Assets && Assets->RegisterFactory(EAssetType::Material, std::make_shared<FSurfaceAssetFactory>()));
    const auto Mount = Vfs->MountPak("/Content", Pak.string(), 10);
    EXPECT(Mount.IsValid() && Assets->ScanContentRoot("/Content") == 3);
    const auto Handle = Assets->LoadAsync(FAssetGuid::FromPath("/Content/glass.masset"));
    const auto Other = Assets->LoadAsync(FAssetGuid::FromPath("/Content/film.masset"));
    EXPECT(Handle.IsValid() && Other.IsValid());
    Assets->FlushAsyncLoads();
    FCookedSwatch Result;
    {
        auto Surface = std::dynamic_pointer_cast<const FSurfaceAsset>(Assets->GetAsset(Handle));
        EXPECT(Surface && Surface->GetDocument().Textures.size() == 1);
        Result.Document = Surface->GetDocument();
        auto Standard = std::dynamic_pointer_cast<const FSurfaceAsset>(Assets->GetAsset(Other));
        EXPECT(Standard && Standard->GetDocument().Textures.size()==1);
        Result.Standard = Standard->GetDocument();
        const auto& Map = Result.Standard.Textures.front();
        EXPECT(Map.Path.empty() && Map.Guid==Result.Document.Textures.front().Guid && Map.SRGB && !Map.Clamp && !Map.Nearest);
        EXPECT(Result.Standard.Program.Outputs==Result.Document.Program.Outputs);
        EXPECT(Result.Document.Program.Outputs==(Variant.Outputs|ESurfaceOutput::Silhouette)
            && Result.Document.Program.Silhouette.MaxDisplacement==.03125f);
        EXPECT(!GetMaterialSurfaceDependencies(Result.Document.Program,ESurfaceOutput::Emissive));
        const auto Image = Assets->FindLoadedAsset(Result.Document.Textures.front().Guid);
        EXPECT(Image && Image->GetAssetType() == EAssetType::Texture);
        const auto* Meta = Image->FindChunk(EAssetChunkKind::Metadata);
        const auto* Mip = Image->FindChunk(EAssetChunkKind::TextureMip);
        FTextureAssetMeta Desc;
        EXPECT(Meta && Mip && DeserializeTextureMeta(Meta->Bytes, Desc)
            && Desc.Format == EAssetTextureFormat::RGBA8_SRGB && Desc.Width == 1 && Desc.Height == 1);
        Result.Pixel = Mip->Bytes;
    }
    EXPECT(Assets->Release(Handle) && Assets->Release(Other) && Assets->CollectGarbage() == 3);
    Assets->UnregisterFactory(EAssetType::Material);
    Assets->ClearRegistry();
    EXPECT(Vfs->Unmount(Mount));
    return Result;
}

void CheckVariantBindings(const FSurfaceImage& Image)
{
    const auto Graph = SurfaceTests::TwoImages(true);
    FSurfaceDocument Base, Glow, Full;
    std::string Error;
    EXPECT(AssetCompiler::CompileMaterialXOutputs(Graph, {}, ESurfaceOutput::BaseColor, Base, Error));
    EXPECT(AssetCompiler::CompileMaterialXOutputs(Graph, {}, ESurfaceOutput::Emissive, Glow, Error));
    EXPECT(AssetCompiler::CompileMaterialX(Graph, {}, Full, Error));
    EXPECT(Full.Textures.size()==2 && Full.Parameters.size()==3);
    EXPECT(Full.Textures.front().Name == "tex0" && Full.Parameters.front().Name == "param0");
    EXPECT(Base.Textures.size()==1 && Glow.Textures.size()==1 && Base.Parameters.size()==1 && Glow.Parameters.size()==1);
    EXPECT(Base.Textures[0].Path=="base.png" && Glow.Textures[0].Path=="glow.png");
    EXPECT(Base.Parameters[0].Property=="finish" && Glow.Parameters[0].Property=="power");
    const auto Verify = [&](const FSurfaceDocument& Intended, const FSurfaceDocument& Other)
    {
        const std::array Correct{FSurfaceSample{Intended.Textures[0].Name, Image}};
        const std::array Crossed{FSurfaceSample{Other.Textures[0].Name, Image}};
        const std::array Values{FSurfaceProperty{Intended.Parameters[0].Property,{.25f,0,0,0}}};
        FSurface Row;
        EXPECT(BindSurfaceDocument(Intended, Materials[0], Values, Correct, Row, Error));
        EXPECT(!BindSurfaceDocument(Intended, Materials[1], Values, Crossed, Row, Error) && !Error.empty());
        EXPECT(!Row.Bind(Other.Parameters[0].Name, FShaderFloat4{.5f,0,0,0}));
        EXPECT(Row.Material==Materials[0] && Row.Values[0][0]==.25f);
    };
    Verify(Base, Glow);
    Verify(Glow, Base);
    Verify(Glow, Full);
}

std::vector<FSurface> BindRows(const FSurfaceImage& Image, std::string& Tint, std::string& Power,
                              FSurfaceDocument Painted, const FSurfaceDocument& Standard)
{
    CheckVariantBindings(Image);
    std::string Error;
    FSurfaceDocument Plain;
    if (!AssetCompiler::CompileMaterialX(Solid, {}, Plain, Error)) throw std::runtime_error(Error);
    EXPECT(Plain.Blend == EDocumentBlend::Translucent && Plain.Parameters.size() == 1 && Plain.Parameters[0].Required);
    if (!AssetCompiler::CompileMaterialXOutputs(Solid, {}, ESurfaceOutput::BaseColor, Plain, Error))
        throw std::runtime_error(Error);
    EXPECT(Plain.Blend == EDocumentBlend::Opaque && Plain.Program.Bindings.empty()
        && !Plain.Program.Inputs().OpticalOpacity && Plain.Parameters.empty());
    EXPECT(Painted.Blend == EDocumentBlend::Translucent && Painted.Model == EDocumentModel::Unlit);
    EXPECT(Painted.Program.Inputs().OpticalOpacity && !Painted.Program.IsValid(true));
    EXPECT(Painted.Program.Silhouette.Coverage.empty() && Painted.Textures.size() == 1);
    const auto& Map = Painted.Textures.front();
    EXPECT(Map.Path.empty() && Map.Guid.IsValid() && Map.SRGB && !Map.Nearest && !Map.Clamp);
    const auto Field = std::ranges::find(Painted.Parameters, "tint", &FSurfaceParameter::Property);
    EXPECT(Field != Painted.Parameters.end() && Field->Required);
    Tint = Field->Name;
    const auto Gain = std::ranges::find(Painted.Parameters, "power", &FSurfaceParameter::Property);
    EXPECT(Gain != Painted.Parameters.end() && !Gain->Required && Gain->Value[0] == 0.f);
    Power = Gain->Name;
    const std::array Samples{FSurfaceSample{Map.Name,Image}};
    const std::array Red{FSurfaceProperty{"tint",{1,0,0,0}}};
    const std::array Green{FSurfaceProperty{"tint",{0,1,0,0}}, FSurfaceProperty{"power",{1,0,0,0}}};
    std::vector<FSurface> Rows(Materials.size());
    if (!BindSurfaceDocument(Plain, Materials[0], {}, {}, Rows[0], Error)
        || !BindSurfaceDocument(Painted, Materials[1], Red, Samples, Rows[1], Error)
        || !BindSurfaceDocument(Painted, Materials[2], Green, Samples, Rows[2], Error))
        throw std::runtime_error(Error);
    // Invalid rebinding must leave the existing row intact.
    const std::array Duplicate{Red.front(), Green.front()};
    const std::array Removed{FSurfaceProperty{"fade",{1,0,0,0}}};
    EXPECT(!BindSurfaceDocument(Plain, Materials[3], Removed, {}, Rows[1], Error) && !Error.empty());
    EXPECT(!BindSurfaceDocument(Painted, Materials[3], Red, {}, Rows[1], Error) && !Error.empty());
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
    Combined.Inputs.push_back({"cutout", EMaterialInput::Float});
    Combined.Coverage = "alpha *= GetValue(cutout);";
    const auto Projection = CompileMaterialSurfaceOutputs(Combined, ESurfaceOutput::Silhouette, Diagnostic);
    EXPECT(Projection && Projection->Bindings.size() == 1 && Projection->Find("cutout")
        && Projection->TextureCount == 0 && !Projection->Inputs().OpticalOpacity && Projection->Body.empty());
    Painted.Parameters.push_back({"cutout","cutout",{.5f,0,0,0},false});
    auto Program = CompileMaterialSurface(Combined, Diagnostic);
    if (!Program) throw std::runtime_error(Diagnostic.Message());
    const auto Cast = GetMaterialSurfaceDependencies(*Program, ESurfaceOutput::Silhouette);
    const auto Shade = GetMaterialSurfaceDependencies(*Program, ESurfaceOutput::BaseColor|ESurfaceOutput::OpticalOpacity);
    EXPECT(Cast && Cast->Bindings.size()==1 && Cast->Bindings[0].Name=="cutout" && !Cast->View
        && Cast->Inputs==Projection->Inputs());
    EXPECT(Shade && Shade->View && Shade->Gradients && Shade->Inputs.OpticalOpacity
        && Shade->Inputs.Textures==1 && Shade->Bindings.size()==Painted.Program.Bindings.size());
    Painted.Source = std::move(Combined);
    Painted.Program = std::move(*Program);
    if (!BindSurfaceDocument(Painted, Materials[3], Green, Samples, Rows[3], Error))
        throw std::runtime_error(Error);
    EXPECT(Standard.Model==EDocumentModel::Lit && Standard.Blend==EDocumentBlend::Translucent);
    EXPECT(Standard.Parameters.size()==1 && Standard.Parameters.front().Property=="Sheet/fade"
        && !Standard.Parameters.front().Required && Standard.Parameters.front().Value[0]==.5f);
    const std::array Shared{FSurfaceSample{Standard.Textures.front().Name, Image}};
    if (!BindSurfaceDocument(Standard, Materials[4], {}, Shared, Rows[4], Error))
        throw std::runtime_error(Error);
    return Rows;
}

void ReadSwatches(FRenderer& Renderer, FTaskSystem& Tasks, FView& View, int Shift, bool Blue, bool Dark = false)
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
        // Two cooked steps displace the glass by two pixels. These two
        // probes switch coverage only if the displacement survived loading.
        if (I==1)
        {
            Check(X-7,{});
            EXPECT(std::to_integer<int>(Data[(Side / 2 * Side + X+9) * 4 + 3])>64);
        }
        // sRGB(128) decodes to 0.21586. Alpha is always linear.
        if (I==5)
        {
            const float Alpha = (128.f/255.f)*(Dark ? .5f : 1.f);
            Check(X,{.21586f*Alpha,Alpha,Alpha,Alpha});
        }
        else if (!I) Check(X,{0,0,.75f,1});
        else if (I == 3) Check(X,{}); // Same row as quad 2, reversed normal.
        else if (I == 1 && Dark) Check(X,{0,0,0,A}); // Default zero does not affect optical opacity.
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
            std::string Tint, Power;
            auto Rows = BindRows(Texture.Image, Tint, Power, std::move(Cooked.Document), Cooked.Standard);
            std::array<float,Materials.size()> Bounds{};
            for (std::size_t I=0; I<Rows.size(); ++I)
                Bounds[I]=Rows[I].Program.Silhouette.MaxDisplacement;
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
            View.Scene = MakeScene(Bounds);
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
                ReadSwatches(Renderer, TaskSystem(), View, 0, false, true);
                const auto Compiles = Material.GetStats().ShaderCompileCount;
                EXPECT(!Mesh.SetSurfaceValue(Materials[3], "cutout", {1,0,0,0}));
                EXPECT(Mesh.SetSurfaceValue(Materials[1], Power, {1,0,0,0}));
                EXPECT(Mesh.SetSurfaceValue(Materials[4], Cooked.Standard.Parameters.front().Name, {1,0,0,0}));
                ReadSwatches(Renderer, TaskSystem(), View, 0, false);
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
        std::puts("MaterialX outputs, graph filenames, Standard opacity, default-zero override, sRGB, coverage, camera, tint, alpha and weighted OIT passed");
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
