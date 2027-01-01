// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeDunes/Runtime.h>
#include <Core/Module/ServiceRegistry.h>
#include <GPUDriven/GeometryRenderFeature.h>
#include <Material/GeometryDeformation.h>
#include <Material/VertexFactories/Quantized.h>
#include <RenderFramework/DispatchLimits.h>
#include <RenderScene/IRenderScene.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace DuneResident
{
using namespace Maho;
using namespace Maho::GPUDriven;
using namespace Maho::Gameplay;
namespace Sand=ComputeDunes;
using U=std::uint32_t;
using FSnapshot=Sand::FDuneRuntime::FSnapshot;
constexpr U Grid=Sand::Side, Edge=Grid-1, Cells=Grid*Grid;
constexpr U Samples=3*Edge, Side=3*Samples;
constexpr FAssetGuid Terrain{73,1};
constexpr float Base=.25f, HeightScale=.5f;
constexpr FRHIBufferDesc GridDesc{Cells*sizeof(Sand::FCell),
    ERHIBufferUsage::Storage|ERHIBufferUsage::TransferDst,ERHIMemoryUsage::GpuOnly,"Dunes.Field"};
static_assert(sizeof(Sand::FCell)==8 && offsetof(Sand::FCell,Wetness)==4);
inline void Require(bool Ok,const std::string& Message)
{
    if (!Ok) throw std::runtime_error(Message);
}

inline FSurface MakeSurface()
{
    FMaterialSource Source{.Name="Dunes.Resident"};
    // The diagnostic surface encodes interpolated height and moisture
    // independently. Its position reads the exact same packed height.
    Source.Surface=R"glsl(
        surf.BaseColor=vec3(.125+.75*mp.UV0.x,.125+.75*mp.UV0.y,
                            .875-.5*mp.UV0.x-.25*mp.UV0.y);
    )glsl";
    const std::array Steps{Geometry::FDeformation{"offset.z=.5*uv0.x;",HeightScale}};
    FMaterialSourceError Error;
    auto Program=Geometry::CompileDeformedSurface(Source,Steps,Error);
    Require(bool(Program),Error.Message());
    FSurface Row{Terrain};
    Row.Model=ESurfaceModel::Unlit;
    Row.Program=std::move(*Program);
    return Row;
}

// Publish once. The initial UV channel is an immutable index into the
// resident field and survives reordering by the mesh encoder.
inline std::shared_ptr<const FScene> Publish()
{
    constexpr FAssetGuid Mesh{73,2};
    FStaticMeshLodPayload Data;
    for (U Y=0;Y<Grid;++Y)
    for (U X=0;X<Grid;++X)
    {
        auto& V=Data.Vertices.emplace_back();
        V.UV0[0]=float(X)/Edge;
        V.UV0[1]=float(Y)/Edge;
        V.Position[0]=V.UV0[0]*2-1;
        V.Position[1]=V.UV0[1]*2-1;
        V.Position[2]=Base;
        V.Normal[1]=0;
        V.Normal[2]=1;
        if (X<Edge && Y<Edge)
        {
            const auto I=Y*Grid+X;
            Data.Indices.insert(Data.Indices.end(),{I,I+1,I+Grid,I+Grid,I+1,I+Grid+1});
        }
    }
    FMeshAssetMeta Meta;
    for (U I=0;I<2;++I) { Meta.BoundsMin[I]=-1; Meta.BoundsMax[I]=1; }
    Meta.BoundsMin[2]=Meta.BoundsMax[2]=Base;
    Meta.BoundingRadius=1.5f;
    Meta.MaterialSlots={{"Bed",Terrain}};
    constexpr U Total=Edge*Edge*6;
    Meta.Lods={{0,Cells,Total,0,1.f,{{0,Total,0}}}};
    const FMeshSource Source{Mesh,0,&Meta,{&Data,1},{}};
    FRenderProxy Proxy{};
    Proxy.Object=1;
    Proxy.Payload=FStaticMeshProxy{Mesh};
    Proxy.RelativeWorldAabb={{-1,-1,Base},{1,1,Base}};
    auto Service=GetService<IRenderSceneService>();
    Require(bool(Service),"missing scene service");
    const auto Release=[&](IRenderScene* S){Service->DestroyScene(S);};
    std::unique_ptr<IRenderScene,decltype(Release)> Scene(Service->CreateScene(ESpaceDimType::Space3D),Release);
    Require(Scene && Scene->Apply({{},{&Proxy,1},{}}),"publish grid");
    const auto Backend=CreateBackend();
    Require(bool(Backend),"missing scene compiler");
    std::string Error;
    const auto Packet=Backend->Build({Scene->Snapshot(),{&Source,1},{},{},{},{&Terrain,1},{&HeightScale,1}},Error);
    Require(Packet && Packet->Candidates.size()==1 && Packet->Vertices.size()==Cells &&
            Packet->Indices.size()==Total && Packet->Batches.size()==1,"compile grid "+Error);
    return Packet;
}

struct FPack
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Original)
        MAHO_READ_BUFFER(Field)
        MAHO_WRITE_BUFFER(OutputWords)
        MAHO_SHADER_VALUE(U, Words)
        MAHO_SHADER_VALUE(U, GridSize)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source=R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i=gl_GlobalInvocationID.x;
    if (i>=Params.Words) return;
    uint u=Original[1], n=Params.GridSize;
    uint data=Original[i];
    if (i>=u && i-u<n*n) {
        uvec2 xy=uvec2(round(unpackHalf2x16(data)*float(n-1u)));
        uint k=2u*(xy.y*n+xy.x);
        data=packHalf2x16(uintBitsToFloat(uvec2(Field[k],Field[k+1u])));
    }
    OutputWords[i]=data;
}
)glsl";
};

// Whole vertex outputs are required by the geometry contract. This distinct
// GPU cost must never be reported as host dirty upload traffic.
struct FSurfaceOp final : IGeometryOperation
{
    TCompiledShader<FPack> Shader;
    FRDGBufferHandle Field;
    FRDGSubmissionTicket Ticket;
    EGeometryStream Outputs() const noexcept override { return EGeometryStream::Vertices; }
    bool Record(const FRenderFrameContext& C,const FGeometryStreams& In,const FGeometryStreams& Out) const override
    {
        auto& G=C.Builder;
        const auto Bytes=G.GetBufferSize(In.Vertices);
        if (!Ticket || Ticket!=G.SubmissionTicket() || !Field.IsValid() || !C.Caps ||
            G.GetBufferSize(Field)!=GridDesc.SizeBytes || !Bytes || Bytes%4 || Bytes>C.Caps->Raw.MaxStorageBufferRange ||
            Bytes/4>UINT32_MAX || Bytes!=G.GetBufferSize(Out.Vertices) || In.VertexCount!=Cells ||
            In.VertexCount!=Out.VertexCount || In.Vertices==Out.Vertices) return false;
        const auto Words=static_cast<U>(Bytes/4);
        if (!FitsDispatch2D<FPack>(*C.Caps,{Words,1})) return false;
        const FPack::FParameters P{In.Vertices,Field,Out.Vertices,Words,Grid};
        return G.AddPass("Dunes.Pack",C.Pipelines.GetOrCreateComputePipeline(Shader),P,Dispatch2D({Words,1}));
    }
};

struct FRange { U Start,Count,Source; };
struct FEdits
{
    std::vector<FRange> Ranges;
    std::vector<Sand::FCell> Changed;
    void Fill(const Sand::FField& Next)
    {
        Ranges={{0,Cells,0}};
        Changed.assign(Next.Cells.begin(),Next.Cells.end());
    }
    void Prepare(const Sand::FField& Old,const Sand::FField& Next,bool Seed)
    {
        if (Seed) return Fill(Next);
        Changed.clear();
        Ranges.clear();
        for (U I=0;I<Cells;++I)
        {
            if (Old.Cells[I]==Next.Cells[I]) continue;
            if (Ranges.empty() || Ranges.back().Start+Ranges.back().Count!=I)
                Ranges.push_back({I,0,static_cast<U>(Changed.size())});
            ++Ranges.back().Count;
            Changed.push_back(Next.Cells[I]);
            if (Ranges.size()>32) return Fill(Next);
        }
    }
    bool Record(FRDGGraphView& G,FRDGBufferHandle Target) const
    {
        if (Changed.empty()) return true;
        const auto Bytes=std::as_bytes(std::span(Changed));
        const auto Source=G.CreateTransientBuffer({Bytes.size(),ERHIBufferUsage::TransferSrc,
            ERHIMemoryUsage::CpuToGpu,"Dunes.Dirty"},Bytes);
        if (!Source.IsValid()) return false;
        auto* Spans=G.AllocObject<std::vector<FRange>>(Ranges);
        return Spans && G.AddPass("Dunes.Patch",[=](IRDGPassBuilder& Pass)->FRDGExecuteFn
        {
            if (!Pass.ReadBuffer(Source,ERHIBufferState::TransferSrc) ||
                !Pass.WriteBuffer(Target,ERHIBufferState::TransferDst)) return {};
            return [=](const FRDGPassContext& C)
            {
                const auto A=C.GetRHIBuffer(Source), B=C.GetRHIBuffer(Target);
                constexpr auto Stride=sizeof(Sand::FCell);
                for (const auto& S:*Spans)
                    C.CommandList.CopyBuffer(A,B,S.Count*Stride,S.Source*Stride,S.Start*Stride);
            };
        });
    }
};

struct FViews final : IRenderFeature
{
    FSurfaceOp Update;
    const std::array<const IGeometryOperation*,1> Ops{&Update};
    std::shared_ptr<const FScene> Scene;
    FRHIBufferHandle Resident{};
    FEdits Edits;
    FView Second{};
    bool Rotate{},Dual=true;
    std::string_view GetName() const noexcept override { return "Dunes.Views"; }
    std::int32_t GetOrder() const noexcept override { return -25; }
    bool IsRequired() const noexcept override { return true; }
    bool OnAttach(const FRenderContext& C) override
    {
        std::string Error;
        Update.Shader=C.ShaderCompiler->Compile<FPack>(Error);
        Require(bool(Update.Shader),Error);
        Scene=Publish();
        Resident=C.RHI->CreateBuffer(GridDesc);
        return Resident.IsValid();
    }
    void OnDeviceFault() noexcept override { Resident={}; Update.Field={}; }
    void OnDetach(const FRenderContext& C) noexcept override
    {
        if (Resident.IsValid()) C.RHI->DestroyBuffer(Resident);
        OnDeviceFault();
        Update.Ticket={};
        Update.Shader={};
        Scene={};
        Second={};
    }
    void OnRecord(const FRenderFrameContext& C) override
    {
        auto& G=C.Builder;
        Update.Ticket=G.SubmissionTicket();
        Update.Field=G.ImportExternalBuffer(GridDesc.DebugName,Resident,GridDesc);
        if (!Update.Field.IsValid() || !Edits.Record(G,Update.Field)) return C.RequestAbort();
        auto& Main=C.Blackboard->Emplace<FView>();
        Main.Scene=Scene;
        Main.DirectCamera={0,0,2};
        Main.Operations=Ops;
        if (!Dual) { Second={}; return; }
        Second=Main;
        Second.Operations={};
        Second.ViewProjection=Rotate ? FShaderMatrix4{0,1,0,0, -1,0,0,0, 0,0,1,0, 0,0,0,1}
                                      : FShaderMatrix4{-1,0,0,0, 0,-1,0,0, 0,0,1,0, 0,0,0,1};
        C.Blackboard->Emplace<FCaptures>(FCaptures{{&Second,1}});
    }
};
} // namespace DuneResident
