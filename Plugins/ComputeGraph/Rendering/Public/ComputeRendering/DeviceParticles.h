// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeParticlesRDG/Columns.h>
#include <GPUDriven/InstanceData.h>
#include <GPUDriven/View.h>
#include <RDG/ShaderPass.h>
#include <RenderFramework/DispatchLimits.h>

#include <memory>
#include <string>

namespace Maho::ComputeRendering
{
// A slot is a stable place to draw one rigid mesh section, not a particle
// identity. Prepare once per immutable scene. A compact interval may leave
// unrelated geometry before and after it. Every selected object must have
// exactly one candidate and the two intervals must be in matching order.
class FParticleSlots final
{
public:
    [[nodiscard]] static FParticleSlots Open(std::shared_ptr<const GPUDriven::FScene> Scene,
        GPUDriven::FGeometryWriteRanges Rows={})
    {
        using namespace GPUDriven;
        if (!Scene || Scene->bRequiresVirtualCut || Scene->Objects.size()>UINT32_MAX
            || Scene->Candidates.size()>UINT32_MAX) return {};
        const auto Objects=static_cast<std::uint32_t>(Scene->Objects.size());
        const auto Draws=static_cast<std::uint32_t>(Scene->Candidates.size());
        const auto Count=Rows==FGeometryWriteRanges{} ? Objects : Rows.Objects.Count;
        const auto O=Rows.Objects.First, C=Rows.Candidates.First;
        if (!Count || O>Objects || Count>Objects-O || C>Draws || Count>Draws-C
            || (Rows==FGeometryWriteRanges{} ? Draws!=Count : Rows.Candidates.Count!=Count)) return {};
        for (std::uint32_t I=0; I<Draws; ++I)
        {
            const auto& Item=Scene->Candidates[I];
            if (I>=C && I-C<Count)
            {
                if (Item.Draw.ObjectIndex!=O+(I-C) || Item.Batch>=Scene->Batches.size()
                    || Scene->Batches[Item.Batch].Geometry!=EGeometry::Rigid) return {};
            }
            else if (Item.Draw.ObjectIndex>=O && Item.Draw.ObjectIndex-O<Count) return {};
        }
        FParticleSlots Result;
        Result.Owner=std::move(Scene);
        Result.Rows=Rows;
        Result.Size=Count;
        return Result;
    }

    [[nodiscard]] std::uint32_t Count() const noexcept { return Size; }
    [[nodiscard]] GPUDriven::FGeometryWriteRanges Ranges() const noexcept { return Rows; }
    [[nodiscard]] const GPUDriven::FScene* Scene() const noexcept { return Owner.get(); }
private:
    std::shared_ptr<const GPUDriven::FScene> Owner;
    GPUDriven::FGeometryWriteRanges Rows{};
    std::uint32_t Size{};
};

static_assert(sizeof(GPUDriven::FCandidate)==16*sizeof(std::uint32_t));
static_assert(offsetof(GPUDriven::FCandidate,VisibilityMask)==13*sizeof(std::uint32_t));

// Project supplies a pure GLSL decoder and a host-side schema check.
// bool DecodeParticle(uint slot, bool previous, out uvec4 identity,
//                     out mat4 world, out uint word)
// Return false for a dead slot. Live identities include generation. A slot
// lookup may map to different physical rows in Previous and Columns. Return
// finite transforms inside the published envelope. For sorted alpha with
// changing depths, provide a current per-view order (see DepthOrder.h).
// No CPU active-count query or per-view repacking of the geometry.
template<class TProject>
struct TParticleDrawShader
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Previous)
        MAHO_READ_BUFFER(Columns)
        MAHO_READ_BUFFER(BaseObjects)
        MAHO_READ_BUFFER(BaseCandidates)
        MAHO_WRITE_BUFFER(Objects)
        MAHO_WRITE_BUFFER(Candidates)
        MAHO_SHADER_VALUE(std::uint32_t, FirstObject)
        MAHO_SHADER_VALUE(std::uint32_t, FirstCandidate)
        MAHO_SHADER_VALUE(std::uint32_t, Count)
        MAHO_SHADER_VALUE(std::uint32_t, Capacity)
        MAHO_SHADER_VALUE(std::uint32_t, StepLo)
        MAHO_SHADER_VALUE(std::uint32_t, StepHi)
        MAHO_SHADER_VALUE(std::uint32_t, History)
    MAHO_END_SHADER_PARAMETERS()
    static inline const auto Source=std::string("#version 460\n#include <Maho/Parameters.glsl>\n")
        +std::string(GPUDriven::FRigidInstanceWord::Shader)+std::string(TProject::Source)+R"glsl(
void main() {
    uint i=gl_GlobalInvocationID.x;
    if (i>=Params.Count) return;
    uint src=36u*(Params.FirstObject+i);
    uint dst=36u*i;
    uint draw=16u*(Params.FirstCandidate+i);
    uvec4 id,oldId;
    mat4 world,oldWorld;
    uint word,oldWord;
    bool live=DecodeParticle(i,false,id,world,word);
    bool retain=false;
    if (live && Params.History!=0u && DecodeParticle(i,true,oldId,oldWorld,oldWord))
        retain=all(equal(id,oldId));
    for (uint j=0u;j<16u;++j) {
        uint current=live ? floatBitsToUint(world[j/4u][j%4u]) : BaseObjects[src+j];
        Objects[dst+j]=current;
        Objects[dst+16u+j]=retain ? floatBitsToUint(oldWorld[j/4u][j%4u]) : current;
        uint field=BaseCandidates[draw+j];
        Candidates[16u*i+j]=(!live && j==13u) ? 0u : field;
    }
    Objects[dst+32u]=BaseObjects[src+32u];
    StoreInstanceWord(Objects,i,live ? word : 0u);
    Objects[dst+34u]=BaseObjects[src+34u];
    Objects[dst+35u]=retain ? BaseObjects[src+35u] : ~0u;
}
)glsl";
};

template<class TProject>
class TDeviceParticles final : public GPUDriven::IGeometryOperation
{
    using FShader=TParticleDrawShader<TProject>;
    FParticleSlots Slots;
    ComputeParticlesRDG::FTransition Data;
    TComputePipeline<FShader> Pipeline;
    std::uint64_t PreviousGraph{};
public:
    static constexpr bool bDeclarationOnly=true;
    // PreviousGraph must identify the accepted view of Data.Step()-1.
    // Omit it after a skipped render, restart or incompatible projection.
    TDeviceParticles(FParticleSlots Target,ComputeParticlesRDG::FTransition Source,
                     TComputePipeline<FShader> Program,std::uint64_t PreviousGraphId=0)
        : Slots(std::move(Target)),Data(std::move(Source)),Pipeline(std::move(Program)),PreviousGraph(PreviousGraphId) {}

    [[nodiscard]] GPUDriven::EGeometryStream Outputs() const noexcept override
    {
        return GPUDriven::EGeometryStream::Objects | GPUDriven::EGeometryStream::Candidates;
    }
    [[nodiscard]] GPUDriven::FGeometryWriteRanges WriteRanges() const noexcept override { return Slots.Ranges(); }
    [[nodiscard]] bool PreservesBounds() const noexcept override { return true; }
    [[nodiscard]] bool PreservesFixedObjects() const noexcept override { return true; }

    [[nodiscard]] bool Record(const FRenderFrameContext& C,const GPUDriven::FGeometryStreams& In,
                              const GPUDriven::FGeometryStreams& Out) const override
    {
        const auto* View=C.Blackboard ? C.Blackboard->Find<GPUDriven::FView>() : nullptr;
        const auto Count=Slots.Count();
        const auto& Layout=Data.Current().Layout();
        if (!View || !Slots.Scene() || Slots.Scene()!=View->Scene.get()
            || In.ObjectCount!=Slots.Scene()->Objects.size() || In.CandidateCount!=Slots.Scene()->Candidates.size()
            || !Count || Count>Layout.Capacity() || Out.ObjectCount!=Count || Out.CandidateCount!=Count
            || !C.Caps || !Pipeline.IsValid() || !Data.BelongsTo(C.Builder)
            || !TProject::Accept(Layout,Count,Data.Step()) || !FitsDispatch2D<FShader>(*C.Caps,{Count,1})) return false;
        const auto Range=Slots.Ranges();
        const bool History=PreviousGraph && Data.Step()>1 && PreviousGraph==In.PreviousGraphId;
        const typename FShader::FParameters Params{Data.Previous().Buffer(),Data.Current().Buffer(),
            In.Objects,In.Candidates,Out.Objects,Out.Candidates,Range.Objects.First,Range.Candidates.First,
            Count,Layout.Capacity(),static_cast<std::uint32_t>(Data.Step()),static_cast<std::uint32_t>(Data.Step()>>32),
            static_cast<std::uint32_t>(History)};
        return C.Builder.AddPass("Compute.ParticleDraws",Pipeline,Params,Dispatch2D({Count,1}))
            && Data.BelongsTo(C.Builder);
    }
};
} // namespace Maho::ComputeRendering
