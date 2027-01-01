// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "Inspect.h"
#include "../ComputeGPUParticles/Fixture.h"
#include <ComputeRendering/DepthOrder.h>
#include <ComputeRendering/DeviceParticles.h>
#include <Core/Module/ServiceRegistry.h>
#include <Material/SurfaceCompiler.h>
#include <RenderScene/IRenderScene.h>

#include <optional>

namespace ParticleDraw
{
using namespace Maho;
using namespace Maho::Gameplay;
using namespace Maho::GPUDriven;
using namespace Maho::ComputeRendering;
using GeometryCases::Require;
namespace Sim=ParticleTest;
namespace Columns=ComputeParticlesRDG;
using U=std::uint32_t;
using EMode=ESurfaceBlend;
constexpr FAssetGuid Surface{71,11};
constexpr U Side=128, Pixels=Side*Side, Capacity=Sim::EventLimit*Sim::Births*Sim::Life;
static_assert(Capacity==64 && Sim::Slots==67);
constexpr std::array<U,16> Events{8,8,8,8,8,5,3,0,0,0,0,2,8,8,8,8};

// The 67 physical rows are permuted on every step. Logical lane l owns
// one 16x16-pixel cell with a fixed depth. Its occupant can change.
struct FDecode
{
    static bool Accept(const Columns::FLayout& Layout,U Count,std::uint64_t Step)
    {
        if (Step>UINT32_MAX || Count!=Capacity || Layout.Capacity()!=Sim::Slots ||
            Layout.Columns()!=Sim::Fields) return false;
        for (U I=0; I<Sim::Fields; ++I)
            if (Layout.Column(I,{0,Sim::Slots})->Stride!=1) return false;
        return true;
    }
    static constexpr auto Source=R"glsl(
uint atWord(bool prior,uint i) { return prior ? Previous[i] : Columns[i]; }
bool DecodeParticle(uint lane,bool prior,out uvec4 identity,out mat4 world,out uint word) {
    uint n=Params.Capacity;
    uint tick=Params.StepLo-(prior ? 1u : 0u);
    uint slot=(lane+(tick%n)*17u)%n;
    identity=uvec4(atWord(prior,slot),atWord(prior,n+slot),
                   atWord(prior,2u*n+slot),atWord(prior,3u*n+slot));
    if (identity.x==0u || atWord(prior,4u*n+slot)!=lane) return false;
    float height=uintBitsToFloat(atWord(prior,5u*n+slot));
    float x=8.+16.*float(lane%8u);
    float y=5.+16.*float(lane/8u)+floor(height*2.);
    world=mat4(4./64.,0,0,0, 0,3./64.,0,0, 0,0,1,0, x/64.-1.,y/64.-1.,.625,1);
    word=(identity.x*13u & 255u) | ((identity.y & 255u)<<8u)
        | (((identity.w*38u+identity.z*121u)&255u)<<16u) | ((64u+128u*identity.z)<<24u);
    return true;
}
)glsl";
};

FSurface Program(EMode Mode)
{
    FMaterialSource Code{.Name="ParticleDraw.Marker"};
    Code.Surface="surf.BaseColor=unpackUnorm4x8(GetInstanceWord()).rgb;";
    if (Mode!=EMode::Opaque)
        Code.Coverage="alpha *= step(unpackUnorm4x8(GetInstanceWord()).a,uv0.x);";
    FMaterialSourceError Error;
    auto P=CompileMaterialSurface(Code,Error);
    Require(bool(P),Error.Message());
    FSurface Row{Surface};
    Row.Model=ESurfaceModel::Unlit;
    Row.Blend=Mode;
    Row.Color.W=.5f;
    Row.Program=std::move(*P);
    return Row;
}

std::shared_ptr<const FScene> Publish(bool Compact,U Overlap=0)
{
    constexpr FAssetGuid Plane{71,12}, StreamId{71,13};
    FStaticMeshLodPayload Mesh;
    for (U I=0; I<4; ++I)
    {
        auto& V=Mesh.Vertices.emplace_back();
        for (U K=0; K<2; ++K)
        {
            V.UV0[K]=float((I>>K)&1u);
            V.Position[K]=2*V.UV0[K]-1;
        }
        V.Normal[1]=0;
        V.Normal[2]=1;
    }
    Mesh.Indices={0,1,2,2,1,3};
    FMeshAssetMeta Meta;
    Meta.BoundsMin[0]=Meta.BoundsMin[1]=-1;
    Meta.BoundsMax[0]=Meta.BoundsMax[1]=1;
    Meta.BoundingRadius=1.42f;
    if (Overlap)
    {
        Meta.BoundsMin[2]=-.5f;
        Meta.BoundsMax[2]=.5f;
        Meta.BoundingRadius=1.51f;
    }
    Meta.MaterialSlots={{"Particle",Surface}};
    Meta.Lods={{0,4,6,0,1.f,{{0,6,0}}}};
    const FMeshSource Source{Plane,0,&Meta,{&Mesh,1},{}};
    const U Count=Overlap ? Overlap : Capacity+(Compact ? 2u : 0u);
    std::vector<FMeshInstance> Items(Count);
    for (U I=0; I<Count; ++I)
    {
        auto& Item=Items[I];
        Item.Identity={I+1,1};
        if (Overlap)
        {
            // Every pair occupies the same XY tile. The static centre
            // and the full allowed Z interval never change.
            const U Cell=I%512;
            Item.LocalTransform.Position={double(2+4*(Cell%32))/64.-1.,double(4+8*(Cell/32))/64.-1.,.5};
            Item.LocalTransform.Scale={2./64.,4./64.,1};
            continue;
        }
        const U Lane=I-U(Compact);
        if (Lane>=Capacity)
        {
            Item.VisibilityMask=2;
            continue;
        }
        Item.LocalTransform.Position={.25*(Lane%8)-.875,.25*(Lane/8)-.875,.625};
        Item.LocalTransform.Scale={.125f,.125f,1};
    }
    const FMeshInstanceStreamView Stream{StreamId,1,Items};
    FInstancedStaticMeshProxy Group{};
    Group.Mesh=Plane;
    Group.Instances={StreamId,0,Count,Stream.Revision};
    FRenderProxy Proxy{};
    Proxy.Object=1;
    Proxy.Payload=Group;
    Proxy.RelativeWorldAabb={{-1,-1,0},{1,1,1}};
    auto Service=GetService<IRenderSceneService>();
    Require(bool(Service),"missing scene service");
    auto Release=[&](IRenderScene* S){ Service->DestroyScene(S); };
    std::unique_ptr<IRenderScene,decltype(Release)> Scene(Service->CreateScene(ESpaceDimType::Space3D),Release);
    Require(Scene && Scene->Apply({{},{&Proxy,1},{}}),"publish particle slots");
    auto Backend=CreateBackend();
    Require(bool(Backend),"missing geometry backend");
    std::string Error;
    auto Packet=Backend->Build({Scene->Snapshot(),{&Source,1},{&Stream,1},{},{},{&Surface,1}},Error);
    Require(Packet && Packet->Candidates.size()==Count && Packet->Batches.size()==1,Error);
    return Packet;
}

struct FProducer final : IRenderFeature
{
    using FShader=TParticleDrawShader<FDecode>;
    using FOperation=TDeviceParticles<FDecode>;
    const Columns::FLayout Layout{Sim::Slots,Sim::Widths};
    static constexpr FRHIBufferDesc Desc{sizeof(Sim::FWords),ERHIBufferUsage::Storage,
        ERHIMemoryUsage::GpuOnly,"ParticleDraw.Resident"};
    TCompiledShader<Sim::FMove> Move;
    TCompiledShader<FShader> Draw;
    FDeviceDepthOrder Order;
    Sim::FPlan Plan;
    std::array<FRHIBufferHandle,2> Resident{};
    std::optional<ComputeRDG::FBufferState> State;
    std::shared_ptr<const FScene> Scene;
    FParticleSlots Slots;
    Columns::FTransition Last;
    std::uint64_t Prior{};
    U Tick{};
    bool Resolve{}, DeviceOrder{};
    FVisibility Visibility{};
    std::array<FView,2> Captures{};
    std::array<FDepthTarget,2> Targets{};
    std::array<const IGeometryOperation*,1> Operations{};

    std::string_view GetName() const noexcept override { return "ParticleDraw.Simulation"; }
    std::int32_t GetOrder() const noexcept override { return -1; }
    bool OnAttach(const FRenderContext& Ctx) override
    {
        std::string Error;
        Require(Plan.Graph.Compile(Error),Error);
        Move=Ctx.ShaderCompiler->Compile<Sim::FMove>(Error);
        Require(bool(Move),Error);
        Draw=Ctx.ShaderCompiler->Compile<FShader>(Error);
        Require(bool(Draw),Error);
        Require(Order.Initialize(*Ctx.ShaderCompiler,Error),Error);
        for (auto& Handle : Resident)
        {
            Handle=Ctx.RHI->CreateBuffer(Desc);
            if (!Handle.IsValid())
            {
                OnDetach(Ctx);
                return false;
            }
        }
        return true;
    }
    void OnDetach(const FRenderContext& Ctx) noexcept override
    {
        for (auto Handle : Resident) if (Handle.IsValid()) Ctx.RHI->DestroyBuffer(Handle);
        OnDeviceFault();
    }
    void OnDeviceFault() noexcept override
    {
        State.reset();
        Resident={};
    }
    void Reset(bool Compact)
    {
        State.emplace(Resident,Desc);
        Prior=0;
        Scene=Publish(Compact);
        Slots=FParticleSlots::Open(Scene,Compact ? FGeometryWriteRanges{{1,Capacity},{1,Capacity}} : FGeometryWriteRanges{});
        Require(Slots.Count()==Capacity && !FParticleSlots::Open(Scene,{{0,2},{1,2}}).Count()
            && !FParticleSlots::Open(Scene,{{1,Capacity},{1,Capacity-1}}).Count()
            && !FParticleSlots::Open(Scene,{{UINT32_MAX,2},{0,2}}).Count(),"invalid draw range admitted");
    }
    void OnRecord(const FRenderFrameContext& C) override
    {
        auto& Graph=C.Builder;
        const auto From=State->Step();
        const Sim::FWords Zero{};
        const auto Seed=From ? std::span<const std::byte>{} : std::as_bytes(std::span(Zero));
        if (Last.BelongsTo(Graph) || From+1!=Tick) return C.RequestAbort();
        const auto Record=[&](const ComputeRDG::FBufferStep& S)
        {
            const Columns::FRecording R{Graph,C.Caps->Raw,S,Layout};
            if (Columns::FTransition::Capture(R).BelongsTo(Graph)
                || !Plan.Record(R,{C.Pipelines.GetOrCreateComputePipeline(Move),Sim::MakeBatch(Tick,Events.at(Tick-1))}))
                return false;
            Last=Columns::FTransition::Capture(R);
            return Last.BelongsTo(Graph) && Last.Step()==Tick;
        };
        if (!State->RecordRDG(Graph,From,Tick,Seed,Record).IsValid()) return C.RequestAbort();
        auto& Board=*C.Blackboard;
        // Deliberate discontinuity while live survivors exist at step 6.
        Operations[0]=&Board.Emplace<FOperation>(Slots,Last,C.Pipelines.GetOrCreateComputePipeline(Draw),
            Tick==6 ? 0 : Prior);
        auto& Main=Board.Emplace<FView>();
        Main.Scene=Scene;
        Main.VisibilityMask=1;
        Main.DirectCamera={0,0,2};
        Visibility.Camera=Main.DirectCamera;
        Main.Visibility=Resolve ? &Visibility : nullptr;
        Main.Operations=Operations;
        Main.GeometryHistoryKey=73;
        if (DeviceOrder) Main.TranslucentOrder=&Order;
        auto& Camera=Board.Emplace<FTemporalViews>().Main;
        Camera.GraphId=Graph.GetGraphId();
        Camera.PreviousGraphId=Prior;
        Camera.HasHistory=Prior!=0;
        Camera.StableViewProjection=Camera.RasterViewProjection=Camera.PreviousViewProjection=Main.ViewProjection;

        for (U I=0; I<2; ++I)
        {
            auto& Target=Targets[I];
            Target.Texture=Graph.CreateTransientTexture({Side,Side,1,ERHIFormat::D32_SFloat,
                ERHITextureUsage::DepthStencilAttachment|ERHITextureUsage::Sampled,I?"ParticleDraw.Shadow":"ParticleDraw.Top"});
            Target.Shadow=I==1;
            Target.ReverseZ=I==0;
            auto& View=Captures[I];
            View.Scene=Scene;
            View.VisibilityMask=1;
            View.DepthOnly=&Target;
            if (I) View.ViewProjection={1,0,0,0, 0,1,0,0, .05f,0,-1,0, 0,0,1,1};
        }
        Board.Emplace<FCaptures>(FCaptures{Captures});
    }
};
} // namespace ParticleDraw
