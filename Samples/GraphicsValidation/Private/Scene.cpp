// Copyright (c) 2026 Maho Engine contributors.
#include "Scene.h"
#include <Material/SurfaceCompiler.h>

#include <RenderScene/IRenderScene.h>
#include <SpatialAccel/ISpatialAccel.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <fstream>
#include <limits>
#include <span>
#include <type_traits>

namespace Maho::GraphicsValidation
{
namespace
{
using namespace Gameplay;
using GPUDriven::ESurfaceBlend;
using GPUDriven::ESurfaceModel;
using GPUDriven::FSurface;
using GPUDriven::FSurfaceImage;

struct FRows
{
    std::vector<FStaticMeshLodPayload> Meshes;
    std::vector<FMeshAssetMeta> Metadata;
    std::vector<FRenderProxy> Proxies;
    std::vector<GPUDriven::FMeshSource> Sources;
    std::vector<FAssetGuid> Materials;
    FRows(FCount Count, FCount Slots) : Meshes(Count), Metadata(Count), Proxies(Count), Sources(Count)
    {
        for (FCount I=0; I<Slots; ++I) Materials.push_back({2,I+1});
    }

    void Bind(FScene& Scene, FCount I, FCount Slot, bool Cast, FShaderFloat3 Min, FShaderFloat3 Max)
    {
        auto& D = Meshes[I];
        auto& M = Metadata[I];
        auto& P = Proxies[I];
        float D2 = 0;
        for (unsigned K=0; K<3; ++K)
        {
            Require(std::isfinite(Min[K]) && std::isfinite(Max[K]) && Max[K]>=Min[K], "mesh bounds");
            M.BoundsMin[K]=Min[K];
            M.BoundsMax[K]=Max[K];
            D2 += (Max[K]-Min[K])*(Max[K]-Min[K]);
        }
        M.BoundingRadius = .5f*std::sqrt(D2);
        const auto V = static_cast<FCount>(D.Vertices.size()), N = static_cast<FCount>(D.Indices.size());
        M.MaterialSlots = {{"Base",Materials.at(Slot)}};
        M.Lods = {{0,V,N,0,1.f,{{0,N,0}}}};
        const FAssetGuid Id{1,I+1};
        Sources[I] = {Id,0,&M,{&D,1},{}};
        const auto Blend = Scene.Materials[Slot].Blend;
        P.Object = I+1;
        P.Intent.Set(ERenderParticipation::CastShadow,Cast);
        P.Payload = FStaticMeshProxy{Id};
        P.RelativeWorldAabb = {{Min[0],Min[1],Min[2]},{Max[0],Max[1],Max[2]}};
        auto& Stats = Scene.Delivery;
        Stats.Vertices += V;
        Stats.Indices += N;
        Stats.Triangles.at(static_cast<std::size_t>(Blend)) += N/3;
        Stats.Casters += Cast;
        ++Stats.Rows;
    }
};

void AddImage(FScene& Scene, FCount W, FCount H, bool Srgb, std::span<const std::byte> Bytes)
{
    auto& T = Scene.Images.emplace_back();
    T.Desc = {W,H,1,Srgb ? ERHIFormat::R8G8B8A8_SRGB : ERHIFormat::R8G8B8A8_UNorm,
        ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst, "Replay.Input"};
    T.Texture = Scene.Device.CreateTexture(T.Desc);
    // Cold import is deliberately synchronous, measured outside the render loop.
    Require(T.Texture.IsValid() && Scene.Device.UploadTextureBlocking(T.Texture,Bytes), "texture upload");
    T.BindlessIndex = Scene.Device.RegisterBindlessTexture(T.Texture);
    Require(T.BindlessIndex != KInvalidBindlessIndex, "texture registration");
    Scene.Delivery.TextureBytes += Bytes.size();
    Scene.Delivery.Srgb += Srgb;
}

void Calibration(FScene& Scene, FRows& Rows)
{
    const std::array<std::uint8_t,4> Texel{128,0,0,255};
    AddImage(Scene,1,1,true,std::as_bytes(std::span(Texel)));
    Scene.Materials.resize(Rows.Materials.size());
    for (FCount I=0; I<Scene.Materials.size(); ++I)
    {
        Scene.Materials[I].Material = Rows.Materials[I];
        Scene.Materials[I].Model = ESurfaceModel::Unlit;
    }
    Scene.Materials[0].Albedo = Scene.Images.front();
    Scene.Materials[1].Color = {0,1,0,1};
    Scene.Materials[1].Program.Body =
        "surf.BaseColor *= mix(vec3(1.0), custom0.rgb, step(0.5,fract(uv.x * 4.0)));";
    Scene.Materials[1].Custom0 = {1,.25f,1,0};
    Scene.Materials[2].Color = {0,0,1,1};
    Scene.Materials[2].Blend = ESurfaceBlend::Masked;
    Scene.Materials[3].Color = {1,1,0,.5f};
    Scene.Materials[3].Blend = ESurfaceBlend::Translucent;
    const auto Quad = [&](FCount I, float X0, float X1, float Y0, float Y1, float Z)
    {
        auto& D = Rows.Meshes[I];
        for (auto UV : {FVec2{0,0},FVec2{1,0},FVec2{1,1},FVec2{0,1}})
        {
            auto& V = D.Vertices.emplace_back();
            V.Position[0] = X0+(X1-X0)*UV.X;
            V.Position[1] = Y0+(Y1-Y0)*UV.Y;
            V.Position[2] = Z;
            V.Normal[1] = 0;
            V.Normal[2] = 1;
            V.UV0[0] = UV.X;
            V.UV0[1] = UV.Y;
        }
        D.Indices = {0,1,2,0,2,3};
        Rows.Bind(Scene,I,I,I!=3,{X0,Y0,Z},{X1,Y1,Z});
    };
    Quad(0,-.875f,0,-.75f,.75f,.25f);
    Quad(1,0,.875f,-.75f,.75f,.25f);
    Quad(2,-.125f,.125f,-.5f,.5f,.75f);
    Quad(3,-.25f,.25f,.5f,.75f,.9f);
    FCamera Main{0,"front"};
    auto Other = Main.Translated(.375f);
    Other.Id = 1;
    Other.Name = "side";
    Scene.Cameras = {Main,Other};
}

template<class T> void Read(std::istream& Input, T* Dst, std::size_t Count=1)
{
    static_assert(std::is_trivially_copyable_v<T>);
    Require(bool(Input.read(reinterpret_cast<char*>(Dst),static_cast<std::streamsize>(Count*sizeof(T)))),
            "truncated scene data");
}

// Island offline export v1. Section positions and AABBs already include
// translation. Index values remain local and texture indices refer to this file.
void Island(FScene& Scene, FRows& Rows, const std::filesystem::path& Root)
{
    Require(std::endian::native==std::endian::little && std::numeric_limits<float>::is_iec559,
            "unsupported scene scalar encoding");
    Require(std::filesystem::file_size(Root/"scene.bin")==1225525224ull, "unexpected scene size");
    std::ifstream Input(Root/"scene.bin",std::ios::binary);
    FCount Textures{}, Materials{}, Sections{};
    Read(Input,&Textures);
    Read(Input,&Materials);
    Read(Input,&Sections);
    Require(Textures==96 && Materials==Rows.Materials.size() && Sections==Rows.Meshes.size(), "unexpected scene header");
    const auto Limit = Scene.Device.GetCapabilities().MaxTextureDimension2D;
    for (FCount I=0; I<Textures; ++I)
    {
        FCount W{}, H{}, Srgb{}, Size{};
        Read(Input,&W);
        Read(Input,&H);
        Read(Input,&Srgb);
        Read(Input,&Size);
        Require(W && H && W<=Limit && H<=Limit && W<=16384 && H<=16384 && Srgb<=1
            && Size==4ull*W*H && Scene.Delivery.TextureBytes+Size<=193460684ull, "texture layout");
        std::vector<std::byte> Pixels(Size);
        Read(Input,Pixels.data(),Size);
        AddImage(Scene,W,H,Srgb!=0,Pixels);
    }
    const auto Texture = [&](FCount Id, bool Srgb)
    {
        if (Id==UINT32_MAX) return FSurfaceImage{};
        const auto T = Scene.Images.at(Id);
        Require((T.Desc.Format==ERHIFormat::R8G8B8A8_SRGB)==Srgb, "texture color space");
        return T;
    };
    for (FCount I=0; I<Materials; ++I)
    {
        struct FRecord
        {
            FCount Albedo, ORM, Emissive, Blend;
            float Color[4], Glow[3], Roughness, Metallic, Cutoff;
            FCount Unlit;
        } M{};
        static_assert(sizeof(M)==60);
        Read(Input,&M);
        Require(M.Blend<=2 && M.Unlit<=1, "unknown shading model");
        auto& S = Scene.Materials.emplace_back();
        S.Material = Rows.Materials[I];
        S.Albedo = Texture(M.Albedo,true);
        S.ORM = Texture(M.ORM,false);
        S.EmissionMap = Texture(M.Emissive,true);
        S.Blend = static_cast<ESurfaceBlend>(M.Blend);
        S.Color = {M.Color[0],M.Color[1],M.Color[2],M.Color[3]};
        S.Emission = {M.Glow[0],M.Glow[1],M.Glow[2]};
        S.Roughness = M.Roughness;
        S.Metallic = M.Metallic;
        S.AlphaCutoff = M.Cutoff;
        S.Model = M.Unlit ? ESurfaceModel::Unlit : ESurfaceModel::DefaultLit;
    }
    for (FCount I=0; I<Sections; ++I)
    {
        struct FRecord { FCount Vertices, Indices, Material, Shadow; FShaderFloat3 Min, Max; } Row{};
        static_assert(sizeof(Row)==40 && sizeof(FStaticMeshVertex)==48);
        Read(Input,&Row);
        Require(Row.Vertices && Row.Indices && Row.Indices%3==0 && Row.Shadow<=1 && Row.Material<Materials
            && Scene.Delivery.Vertices+Row.Vertices<=16562697 && Scene.Delivery.Indices+Row.Indices<=59251404,
            "section layout");
        auto& D = Rows.Meshes[I];
        D.Vertices.resize(Row.Vertices);
        D.Indices.resize(Row.Indices);
        Read(Input,D.Vertices.data(),Row.Vertices);
        Read(Input,D.Indices.data(),Row.Indices);
        Rows.Bind(Scene,I,Row.Material,Row.Shadow!=0,Row.Min,Row.Max);
    }
    const auto& Counts = Scene.Delivery;
    Require(Input.peek()==EOF && Counts.TextureBytes==193460684 && Counts.Srgb==85 && Counts.Casters==932
        && Counts.Vertices==16562697 && Counts.Indices==59251404
        && Counts.Triangles==std::array<std::uint64_t,3>{11624354,7953640,172474}, "delivery totals");

    std::ifstream Cameras(Root/"cameras.txt");
    for (unsigned I=0; I<13; ++I)
    {
        FCamera C{};
        Require(bool(Cameras>>C.Id>>C.Name>>C.Eye[0]>>C.Eye[1]>>C.Eye[2]>>C.Near>>C.Far)
            && C.Name.size()<=32 && C.Name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_")==std::string::npos
            && C.Near>0 && C.Far>C.Near && std::isfinite(C.Far), "camera header");
        for (float& V : C.VP) Require(bool(Cameras>>V) && std::isfinite(V), "camera matrix");
        Require(std::ranges::none_of(Scene.Cameras,[&](const auto& Other)
            {return C.Id==Other.Id || C.Name==Other.Name;}), "duplicate camera");
        Scene.Cameras.push_back(C);
    }
    Require((Cameras>>std::ws).eof() && Scene.Cameras.back().Name=="landscape", "camera list");
}
} // namespace

void FScene::Load(const FOptions& Options)
{
    const bool Builtin = Options.Scene.empty();
    FRows Rows(Builtin?4:1009,Builtin?4:126);
    if (Builtin) Calibration(*this,Rows);
    else Island(*this,Rows,Options.Scene);
    for (const auto& Material : Materials)
    {
        const auto* BuiltinModel = std::get_if<ESurfaceModel>(&Material.Model);
        Delivery.Unlit += BuiltinModel && *BuiltinModel == ESurfaceModel::Unlit;
        Delivery.Masked += Material.Blend == ESurfaceBlend::Masked;
        Delivery.Translucent += Material.Blend == ESurfaceBlend::Translucent;
    }
    if (!Builtin) Require(Delivery.Unlit==43 && Delivery.Masked==11 && Delivery.Translucent==44,"material totals");
    const auto Service = GetService<IRenderSceneService>();
    Require(bool(Service),"RenderScene unavailable");
    const auto Release = [&](IRenderScene* P){ Service->DestroyScene(P); };
    const std::unique_ptr<IRenderScene,decltype(Release)> World(Service->CreateScene(ESpaceDimType::Space3D),Release);
    Require(World && World->Apply({{},Rows.Proxies,{}}), "scene publication");
    auto Snapshot = World->Snapshot();
    Require(Snapshot && Snapshot->Size()==Rows.Proxies.size(), "scene snapshot");
    const auto Backend = GPUDriven::CreateBackend();
    Require(bool(Backend),"geometry backend");
    std::string Error;
    // Opt-in authored test layer. The v1 export has no wind, UV1 or vertex
    // colour channels. Generate them explicitly, without modifying its assets.
    std::vector<float> Displacements;
    std::vector<GPUDriven::FMeshChannels> Channels;
    std::vector<std::vector<FVertexChannel>> Streams;
    std::vector<std::vector<FShaderFloat2>> Coordinates;
    std::vector<std::vector<FShaderFloat4>> Colors;
    if (Options.IsleMaterials)
    {
        Displacements.resize(Materials.size());
        Channels.resize(Rows.Meshes.size());
        Streams.resize(Channels.size());
        Coordinates.resize(Channels.size());
        Colors.resize(Channels.size());
        for (std::size_t I=0; I<Materials.size(); ++I)
        {
            auto& S = Materials[I];
            const bool Masked = S.Blend==ESurfaceBlend::Masked;
            if (!Masked && I!=7) continue; // also exercise opaque visibility reconstruction
            using E = EMaterialInput;
            FMaterialSource Source{.Name="Island."+std::to_string(I)};
            Source.Inputs={{"DetailUV",E::UV,1}, {"Tint",E::Color,0}, {"Detail",E::Texture2D},
                {"Occlusion",E::Texture2D}, {"Mix",E::Float2}, {"Wind",E::Float2}};
            Source.MaxDisplacement = Displacements[I] = .018f;
            Source.WorldPositionOffset = R"glsl(
                float weight=clamp(uv0.y,0.0,1.0);
                float phase=world.x*1.7+world.z*0.97;
                offset.x=weight*GetValue(Wind).x*sin(time*2.8+phase);
                offset.z=weight*GetValue(Wind).y*cos(time*3.1+phase);
            )glsl";
            if (Masked)
            {
                Source.Coverage = "alpha *= 0.9 + 0.1*cos(time*3.0 + uv0.x*6.283185);";
                S.Model = ESurfaceModel::SubsurfaceFoliage;
            }
            Source.Surface=R"glsl(
                vec3 detail = SampleGrad(Detail,GetUV(DetailUV),GetUVDx(DetailUV),GetUVDy(DetailUV)).rgb;
                float occlusion = SampleGrad(Occlusion,uv,dx,dy).r;
                surf.BaseColor *= GetColor(Tint).rgb * mix(vec3(1.0),detail,GetValue(Mix).x);
                ao *= mix(1.0,occlusion,GetValue(Mix).y);
            )glsl";
            if (Options.LayeredMaterials)
            {
                // An additional authored layer. Its resources alias base images.
                Source.Inputs.insert(Source.Inputs.end(),{{"Veins",E::UV,5},{"Gust",E::Data,7},
                    {"Cuticle",E::Color,3},{"Mask",E::Texture2D},{"Layer",E::Texture2D},{"Strength",E::Float}});
                Source.WorldPositionOffset+=R"glsl(
                    float a=SampleLevel(Mask,GetUV(Veins),0.0).a;
                    offset *= mix(.65,1.,a*GetData(Gust).x);
                )glsl";
                if (Masked) Source.Coverage+="\nalpha *= .94+.06*SampleLevel(Mask,GetUV(Veins),0.0).a;";
                // Keep the reference formulation for A/B checks. The compiled
                // variant transports the transformed UV and its derivatives,
                // with the roughness target supplied by this graph's view.
                if (Options.ProgramMaterials)
                {
                    Source.Inputs.push_back({"LayerSettings",E::GraphBuffer});
                    Source.Varyings.push_back({"LayerUV",E::Float2,"GetUV(Veins)*vec2(2.,3.)"});
                    Source.Surface+=R"glsl(
                        vec3 veins=SampleGrad(Layer,GetVarying(LayerUV),
                            GetVaryingDx(LayerUV),GetVaryingDy(LayerUV)).rgb;
                        float target=uintBitsToFloat(ReadBuffer(LayerSettings,0u));
                    )glsl";
                }
                else Source.Surface+=R"glsl(
                    vec2 scale=vec2(2.0,3.0);
                    vec3 veins=SampleGrad(Layer,GetUV(Veins)*scale,
                        GetUVDx(Veins)*scale,GetUVDy(Veins)*scale).rgb;
                    float target=.35;
                )glsl";
                Source.Surface+=R"glsl(
                    float amount=GetValue(Strength)*GetData(Gust).x;
                    surf.BaseColor*=mix(vec3(1),veins*GetColor(Cuticle).rgb,amount);
                    surf.Roughness=mix(surf.Roughness,target,amount);
                )glsl";
            }
            FMaterialSourceError CompileError;
            auto Compiled=CompileMaterialSurface(Source,CompileError);
            if (!Compiled) throw std::runtime_error(CompileError.Message());
            S.Program=std::move(*Compiled);
            Require(S.Bind("Detail",S.Albedo) && S.Bind("Occlusion",Images.at(5))
                && S.Bind("Wind",FShaderFloat4{.016f,.008f}) && S.Bind("Mix",FShaderFloat4{.12f,.15f}),
                "Island material bindings");
            if (Options.LayeredMaterials)
                Require(S.Bind("Layer",S.Albedo) && S.Bind("Mask",S.Albedo)
                    && S.Bind("Strength",FShaderFloat4{.12f+.01f*float(I%6)}), "Island layer bindings");
        }
        for (std::size_t I=0; I<Rows.Meshes.size(); ++I)
        {
            const auto& Slot=Rows.Metadata[I].MaterialSlots[0];
            const auto Material=std::ranges::find(Rows.Materials,Slot.DefaultMaterial);
            Require(Material!=Rows.Materials.end(),"missing authored surface row");
            if (Displacements[Material-Rows.Materials.begin()]==0) continue;
            const auto& Vertices=Rows.Meshes[I].Vertices;
            auto& UV=Coordinates[I];
            auto& Color=Colors[I];
            UV.reserve(Vertices.size());
            Color.reserve(Vertices.size());
            for (const auto& V : Vertices)
            {
                UV.push_back({V.UV0[1],1-V.UV0[0]});
                const float Tip=std::clamp(V.UV0[1],0.f,1.f);
                Color.push_back({.78f+.22f*Tip,.88f+.12f*Tip,.80f+.15f*Tip,1});
            }
            Streams[I]={FVertexChannel::UV(1,UV),FVertexChannel::Color(0,Color)};
            if (Options.LayeredMaterials)
            {
                Streams[I].push_back(FVertexChannel::UV(5,UV,EVertexChannelFormat::Float2));
                Streams[I].push_back(FVertexChannel::Data(7,Color,EVertexChannelFormat::Half4));
                Streams[I].push_back(FVertexChannel::Color(3,Color,EVertexChannelFormat::Float4));
            }
            Channels[I]={Streams[I]};
            Rows.Sources[I].Channels={&Channels[I],1};
        }
    }
    Geometry = Backend->Build({Snapshot,Rows.Sources,{},{},{},Rows.Materials,{},Displacements},Error);
    if (!Geometry) throw std::runtime_error("geometry build " + Error);
    auto Spatial = GetSpatialAccelService();
    Require(bool(Spatial),"SpatialAccel unavailable");
    Hierarchy = GPUDriven::BuildHierarchy(Geometry,*Spatial);
    Require(bool(Hierarchy),"BVH build");
}

FScene::~FScene()
{
    if (Device.GetDeviceFault()!=ERHIDeviceFault::None) return;
    for (auto& T : Images)
    {
        if (T.BindlessIndex!=KInvalidBindlessIndex) Device.UnregisterBindlessTexture(T.BindlessIndex);
        if (T.Texture.IsValid()) Device.DestroyTexture(T.Texture);
    }
}
} // namespace Maho::GraphicsValidation
