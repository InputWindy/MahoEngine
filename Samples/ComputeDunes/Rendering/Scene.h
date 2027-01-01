// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeDunes/Dust.h>
#include <Core/Module/ServiceRegistry.h>
#include <GPUDriven/CascadeCasters.h>
#include <GPUDriven/ShadowCasters.h>
#include <GPUDriven/View.h>
#include <Material/GeometryDeformation.h>
#include <RenderScene/IRenderScene.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>

namespace DuneView
{
using namespace Maho;
using namespace Maho::GPUDriven;
using namespace Maho::Gameplay;
namespace Sand=ComputeDunes;

constexpr unsigned Width=1024, Height=768, Tile=512;
constexpr unsigned Grid=Sand::Side, Edge=Grid-1;
constexpr float Spacing=2.f/Edge, Base=.075f, Vertical=.5f;
constexpr FAssetGuid Ground{97,1}, Air{97,2};
// Oblique light, forward depth. Shadow sampling below uses the same projection.
constexpr FShaderMatrix4 Light{.50f,0,0,0, 0,.62f,0,0, -1.27f,-.58f,-1,0, .32f,.12f,.85f,1};
constexpr FShaderMatrix4 Camera{.458f,.355f,.12f,0, -.458f,.355f,.12f,0, 0,-.90f,.38f,0, 0,.203f,.45f,1};

void Require(bool Pass,const std::string& Detail)
{
    if (!Pass) throw std::runtime_error(Detail);
}

std::vector<FSurface> Materials()
{
    FMaterialSource SandSource{.Name="Dunes.Sand"};
    SandSource.Inputs={{"Layers",EMaterialInput::Data,0},{"SunDepth",EMaterialInput::GraphDepth}};
    SandSource.Surface=R"glsl(
        vec3 p=mp.WorldPos;
        vec4 layers=GetData(Layers);
        vec2 sunUV=.5+.5*(vec2(.50,.62)*p.xy-vec2(1.27,.58)*p.z+vec2(.32,.12));
        vec3 grainNormal=normalize(mp.WorldNormal);
        float slope=dot(grainNormal,normalize(vec3(2.54,.935,1.)));
        // Give nearly grazing surfaces a larger texel footprint. Blend
        // the transition instead of snapping the test at one depth.
        float bias=mix(.024,.005,smoothstep(.05,.54,slope));
        float separation=.85-p.z-SampleDepth(SunDepth,sunUV);
        float sun=1.-smoothstep(bias,bias+.026,separation);
        float glow=smoothstep(.02,.78,slope)*sun;
        float phase=108.*p.x+8.*sin(3.7*p.y+2.4*p.x)+4.*sin(7.*p.y-4.*p.x);
        phase+=1.2*sin(15.*p.x+sin(9.*p.y))+sin(18.*p.y+4.*p.x);
        float arc=phase+.43*sin(phase);
        float ripple=sin(arc)*(.61+.39*sin(4.*p.x-7.*p.y));
        vec2 cell=floor(570.*p.xy);
        float fleck=fract(52.982*fract(dot(cell,vec2(.06711056,.00583715))));
        vec3 dry=mix(vec3(.34,.110,.058),vec3(1.,.69,.300),glow);
        vec3 wet=mix(vec3(.050,.040,.045),vec3(.298,.152,.076),glow);
        float sheen=dot(grainNormal,normalize(mp.CameraPosition-p))+.052*ripple;
        wet+=vec3(.126,.218,.288)*pow(clamp(1.03-sheen,0.,1.),3.);
        float crest=clamp(1.8*p.z,0.,1.);
        float compacted=smoothstep(.028,.21,-layers.y);
        vec3 sand=mix(dry,wet,layers.z)*(.82+.22*crest+.143*ripple*(1.-compacted)+.146*(fleck-.5));
        sand*=1.-.47*compacted;
        sand+=vec3(.30,.25,.18)*step(.985,fleck)*glow;
        float level=p.z*59.+.62*sin(6.*(p.x+p.y))+.11*sin(19.*(p.x-p.y));
        float vein=sin(level)+.32*sin(level*3.1);
        float bands=.78+.19*vein+.19*smoothstep(.85,.88,vein)+.17*(fleck-.5);
        vec3 cut=vec3(.416,.149,.065)*(.57+.43*step(1.5,layers.w))*bands;
        cut*=.60+.40*smoothstep(.0,.09,p.z);
        surf.BaseColor=layers.w>.5 ? cut*(1.-.52*layers.z) : sand;
        surf.Roughness=mix(.94,.25,layers.z);
    )glsl";
    const std::array Steps{
        Geometry::FDeformation{"offset.z=.5*GetData(Layers).x;",Vertical},
        Geometry::FDeformation{"offset.z=.5*GetData(Layers).y;",Vertical}};
    FMaterialSourceError Error;
    auto Bed=Geometry::CompileDeformedSurface(SandSource,Steps,Error);
    Require(bool(Bed),Error.Message());

    FMaterialSource Haze{.Name="Dunes.Dust"};
    Haze.Surface=R"glsl(
        vec2 localUV=mp.UV0*2.-1.;
        vec2 t=localUV;
        t.y+=.32*t.x;
        vec2 flow=mp.WorldPos.xz*vec2(116.,86.);
        float curl=sin(flow.x+2.*sin(flow.y))*.36+.18*sin(2.3*flow.y-flow.x);
        float haze=1.-smoothstep(.0,.98,length(t)+curl*.28);
        float dustBits=fract(52.982*fract(dot(floor(mp.WorldPos.xz*390.),vec2(.06711056,.00583715))));
        float grain=step(.966,dustBits);
        SetOpticalOpacity(haze*(.77+.40*curl+.25*dustBits)+grain*.69*(1.-smoothstep(.26,.95,length(t))));
        surf.BaseColor=mix(vec3(1.,.746,.373),vec3(1.,.96,.8),grain);
    )glsl";
    auto Dust=CompileMaterialSurface(Haze,Error);
    Require(bool(Dust),Error.Message());
    FSurface SandRow{Ground}, DustRow{Air};
    SandRow.Model=DustRow.Model=ESurfaceModel::Unlit;
    SandRow.Program=std::move(*Bed);
    DustRow.Program=std::move(*Dust);
    DustRow.Blend=ESurfaceBlend::Translucent;
    DustRow.Color.W=.71f;
    return {std::move(SandRow),std::move(DustRow)};
}

// Keep the ground plane completely flat in the source mesh. Both caster
// adapters and the camera must fetch the two height terms from the channel.
struct FPatch
{
    FStaticMeshLodPayload Mesh,Cloud;
    std::vector<FShaderFloat4> Layers;
    unsigned GroundIndices{};

    void Quad(unsigned A,unsigned B,unsigned C,unsigned D)
    {
        Mesh.Indices.insert(Mesh.Indices.end(),{A,B,C,C,B,D});
    }

    FPatch(const Sand::FField& Initial,const Sand::FField& Current,std::span<const Sand::FGrain> Grains)
    {
        const auto Z=[&](unsigned X,unsigned Y){return Vertical*Current.Cells[X+Grid*Y].Height;};
        for (unsigned Y=0; Y<Grid; ++Y)
        for (unsigned X=0; X<Grid; ++X)
        {
            const unsigned I=X+Grid*Y;
            auto& V=Mesh.Vertices.emplace_back();
            V.Position[0]=Spacing*X-1;
            V.Position[1]=Spacing*Y-1;
            V.Position[2]=Base;
            V.UV0[0]=.5f*Spacing*X;
            V.UV0[1]=.5f*Spacing*Y;
            const float Nx=Z(X?X-1:X,Y)-Z(std::min(Edge,X+1),Y);
            const float Ny=Z(X,Y?Y-1:Y)-Z(X,std::min(Edge,Y+1));
            const float Nz=2*Spacing, Length=std::sqrt(Nx*Nx+Ny*Ny+Nz*Nz);
            V.Normal[0]=Nx/Length;
            V.Normal[1]=Ny/Length;
            V.Normal[2]=Nz/Length;
            const auto A=Initial.Cells[I], B=Current.Cells[I];
            Layers.push_back({A.Height,B.Height-A.Height,B.Wetness,0});
            if (X<Edge && Y<Edge) Quad(I,I+1,I+Grid,I+Grid+1);
        }
        // Separate vertices preserve the flat cut faces at the four seams.
        for (unsigned Face=0; Face<4; ++Face)
        for (unsigned J=0; J<Grid; ++J)
        {
            const unsigned Indices[]={J,Edge+J*Grid,Grid*Grid-1-J,(Edge-J)*Grid};
            const unsigned I=Indices[Face], Next=unsigned(Mesh.Vertices.size());
            auto V=Mesh.Vertices[I];
            auto L=Layers[I];
            L[3]=(Face%2) ? 1.f : 2.f;
            Mesh.Vertices.push_back(V);
            Layers.push_back(L);
            V.Position[2]=0;
            L[0]=L[1]=0;
            Mesh.Vertices.push_back(V);
            Layers.push_back(L);
            if (J) Quad(Next-2,Next-1,Next,Next+1);
        }
        GroundIndices=unsigned(Mesh.Indices.size());
        for (auto G : Grains)
        {
            const unsigned A=unsigned(Cloud.Vertices.size());
            for (unsigned K=0; K<4; ++K)
            {
                auto& V=Cloud.Vertices.emplace_back();
                V.UV0[0]=float(K&1);
                V.UV0[1]=float(K>>1);
                // Wind stretches the soft fringe along screen X.
                const float Span=(V.UV0[0]-.5f)*G.Size*1.24f;
                V.Position[0]=Spacing*(G.X+Span)-1;
                V.Position[1]=Spacing*(G.Y-Span)-1;
                V.Position[2]=Base+Vertical*G.Z+(.5f-V.UV0[1])*Spacing*G.Size;
            }
            Cloud.Indices.insert(Cloud.Indices.end(),{A,A+1,A+2,A+2,A+1,A+3});
        }
    }

    std::shared_ptr<const FScene> Publish(unsigned Revision,float Bound) const
    {
        // Separate position quantization domains. Adding airborne vertices
        // must never change the decoding of existing ground vertices.
        const unsigned Count=Cloud.Indices.empty() ? 1u : 2u;
        const std::array Ids{Ground,Air};
        std::array<FMeshAssetMeta,2> Assets{};
        std::array<FMeshSource,2> Sources{};
        std::array<FRenderProxy,2> Proxies{};
        for (unsigned I=0; I<Count; ++I)
        {
            const FAssetGuid Id{98+I,Revision};
            const auto& Data=I ? Cloud : Mesh;
            auto& Meta=Assets[I];
            for (unsigned K=0; K<3; ++K)
            {
                Meta.BoundsMin[K]=-2;
                Meta.BoundsMax[K]=2;
            }
            const auto Total=unsigned(Data.Indices.size());
            Meta.BoundingRadius=3.5f;
            Meta.MaterialSlots={{I ? "Air" : "Sand",Ids[I]}};
            Meta.Lods={{0,unsigned(Data.Vertices.size()),Total,0,1.f,{{0,Total,0}}}};
            Sources[I]={Id,0,&Meta,{&Data,1},{}};
            auto& Proxy=Proxies[I];
            Proxy.Object=I+1;
            Proxy.Payload=FStaticMeshProxy{Id};
            Proxy.RelativeWorldAabb={{-2,-2,-2},{2,2,2}};
        }
        const auto Layer=FVertexChannel::Data(0,Layers);
        const FMeshChannels Channels{{&Layer,1}};
        Sources[0].Channels={&Channels,1};
        auto Service=GetService<IRenderSceneService>();
        Require(bool(Service),"missing scene service");
        auto Release=[&](IRenderScene* S){Service->DestroyScene(S);};
        std::unique_ptr<IRenderScene,decltype(Release)> World(Service->CreateScene(ESpaceDimType::Space3D),Release);
        Require(World && World->Apply({{},std::span(Proxies).first(Count),{}}),"publish dune");
        const std::array Limits{Bound,0.f};
        const auto Backend=CreateBackend();
        Require(bool(Backend),"missing geometry backend");
        std::string Error;
        auto Packet=Backend->Build({World->Snapshot(),std::span(Sources).first(Count),{},{},{},Ids,Limits},Error);
        Require(Packet && Packet->QuantizationBounds.size()==Count,"independent mesh domains "+Error);
        return Packet;
    }
};

struct FViews final : IRenderFeature
{
    const std::vector<FSurface> Rows=Materials();
    std::shared_ptr<const FScene> Scene;
    std::unique_ptr<Shadow::FCascadeDepthPasses> Cascades;
    std::unique_ptr<Shadow::ICascadeCasters> Casters;
    std::unique_ptr<Shadow::IVirtualCasters> Pages;
    FVisibility Visibility{};
    FDepthTarget Receiver{};
    FView Top{};
    std::string Error;
    bool Resolve=false, Dust=false;

    std::string_view GetName() const noexcept override { return "Dunes.Views"; }
    std::int32_t GetOrder() const noexcept override { return -100; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        Cascades=std::make_unique<Shadow::FCascadeDepthPasses>();
        return Cascades->Initialize(Ctx,Error,CollectSilhouettes(Rows));
    }
    void OnDetach(const FRenderContext&) noexcept override
    {
        Pages.reset();
        Casters.reset();
        Cascades.reset();
    }
    void OnDeviceFault() noexcept override
    {
        if (Pages) Pages->OnDeviceFault();
        if (Casters) Casters->OnDeviceFault();
        Cascades.reset();
    }
    void Set(IRHI& Device,const FPatch& Patch,unsigned Revision,bool UseResolve)
    {
        Resolve=UseResolve;
        Dust=!Patch.Cloud.Indices.empty();
        Scene=Patch.Publish(Revision,Rows[0].Program.Silhouette.MaxDisplacement);
        Casters=CreateCascadeCasters(Device.ResourceAccess(),{*Scene,Rows},Error);
        Require(bool(Casters),Error);
        Pages=CreateVirtualCasters(Device.ResourceAccess(),{*Scene,Rows},Error);
        Require(bool(Pages),Error);
    }
    struct FSun
    {
        static constexpr bool bDeclarationOnly=true;
        FRDGTextureHandle Atlas{};
    };
    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        auto& Board=*Ctx.Blackboard;
        auto& Atlas=Board.Emplace<FSun>().Atlas;
        const std::array<FShaderMatrix4,1> Matrices{Light};
        Shadow::FCascadeGeometry CastersInGraph{};
        if (!Casters->Import(Ctx.Builder,Matrices,Tile,CastersInGraph) || CastersInGraph.Draws.empty()
            || !Cascades->Record(Ctx,Matrices,Tile,CastersInGraph,Atlas)) return Ctx.RequestAbort();
        auto& Main=Board.Emplace<FView>();
        Main.Scene=Scene;
        Main.ViewProjection=Camera;
        Main.DirectCamera={3,3,2.4f};
        Visibility.Camera=Main.DirectCamera;
        Main.Visibility=Resolve ? &Visibility : nullptr;
        if (!Main.Resources.Bind("SunDepth",Atlas)) return Ctx.RequestAbort();
        Receiver.Texture=Ctx.Builder.CreateTransientTexture({Tile,Tile,1,ERHIFormat::D32_SFloat,
            ERHITextureUsage::DepthStencilAttachment|ERHITextureUsage::Sampled,"Dunes.Top"});
        Receiver.Shadow=false;
        Top.Scene=Scene;
        Top.DirectCamera={0,0,2};
        Top.DepthOnly=&Receiver;
        Board.Emplace<FCaptures>(FCaptures{{&Top,1}});
    }
};
} // namespace DuneView
