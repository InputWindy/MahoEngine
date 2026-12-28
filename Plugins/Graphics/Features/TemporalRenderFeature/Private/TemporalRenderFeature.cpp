// Copyright (c) 2026 Maho Engine contributors.
#include <TemporalRenderFeature/TemporalRenderFeature.h>

#include "Images.h"
#include "Resolve.h"

#include <utility>

namespace Maho::Temporal
{
namespace
{
template<bool History, bool Motion>
class TProgram
{
    using S = Detail::TResolve<History, Motion>;
    TCompiledShader<S> Shader;
    TGraphicsPipeline<S> Pipeline;

public:
    bool Compile(const FRenderContext& Ctx, std::string& Error)
    {
        Shader = Ctx.ShaderCompiler->Compile<S>(Error);
        return Shader && Shader.GetProgram().Format == Ctx.Caps->Raw.ShaderFormat;
    }

    bool Record(const FRenderFrameContext& Ctx, const FRenderViewResources& View, FShaderFloat4 Screen,
                const Detail::FReproject& Old, const FResolvedView& Result)
    {
        constexpr auto Name = !History ? "Temporal.Seed" : (Motion ? "Temporal.Motion" : "Temporal.Static");
        if (!Pipeline.IsValid())
        {
            FRHIGraphicsPipelineState State{};
            State.bDepthTest = State.bDepthWrite = false;
            State.CullMode = ERHICullMode::None;
            State.DebugName = Name;
            Pipeline = Ctx.Pipelines.PrepareGraphicsPipeline(Shader, State);
            if (!Pipeline.IsValid()) return false;
            Shader = {};
        }
        typename S::FParameters Params{};
        Params.Scene = View.SceneColor.Texture;
        Params.Depth = View.SceneDepth.Texture;
        Params.Screen = Screen;
        if constexpr (History) Params.Old = Old;
        if constexpr (Motion) Params.MotionData.Velocity = View.Velocity.Texture;
        Params.RenderTargets[0] = {Result.Color, ERHILoadOp::DontCare, ERHIStoreOp::Store};
        Params.RenderTargets[1] = {Result.Depth, ERHILoadOp::DontCare, ERHIStoreOp::Store};
        // Writes to external history must survive even when a capture has no
        // downstream consumer in this graph.
        return Ctx.Builder.AddPass(Name, Pipeline, Params, [](FGraphicsPassContext& Cmd) { Cmd.Draw(3); },
                                   ERDGPassFlags::NeverCull);
    }
};

bool ValidInputs(FRDGGraphView& Graph, const FRenderViewResources& View, FRHIExtent2D Grid)
{
    if (View.bDepthOnly || !View.SceneColor.Texture.IsValid() || !View.SceneDepth.Texture.IsValid()
        || View.DisplayColor.Texture.IsValid() || View.OutputColor.Texture.IsValid()) return false;
    const auto Scene = Graph.GetTextureDesc(View.SceneColor.Texture);
    if (!Scene || Scene->Format != Detail::ColorFormat || !IsSampledViewColor(*Scene, Grid, View.SceneColor.Alpha))
        return false;
    const auto Depth = Graph.GetTextureDesc(View.SceneDepth.Texture);
    if (!Depth || Depth->Width != Grid.Width || Depth->Height != Grid.Height
        || Depth->Format != ERHIFormat::D32_SFloat || Depth->SampleCount != ERHISampleCount::Count1
        || Depth->Dimension != ERHITextureDimension::Texture2D || Depth->ArrayLayers != 1 || Depth->Depth != 1
        || !Depth->HasValidUsage() || !HasFlag(Depth->Usage, ERHITextureUsage::Sampled)) return false;
    if (View.Velocity.Texture.IsValid())
    {
        const auto Motion = Graph.GetTextureDesc(View.Velocity.Texture);
        if (!Motion || Motion->Format != Detail::ColorFormat || View.Velocity.Texture == View.SceneColor.Texture
            || !IsSampledViewColor(*Motion, Grid, ERenderAlpha::Opaque)) return false;
    }
    return true;
}
} // namespace

struct FResolveBackend::FPrograms
{
    const IRHIResources* Device{};
    TProgram<false, false> Seed;
    TProgram<true, false> Static;
    TProgram<true, true> Motion;
};

FResolveBackend::FResolveBackend() = default;
FResolveBackend::~FResolveBackend() = default;

bool FResolveBackend::Initialize(const FRenderContext& Ctx)
{
    if (Programs || !Ctx.Caps || !Ctx.RHI || !Ctx.RHI->IsInitialized() || !Ctx.ShaderCompiler) return false;
    auto Next = std::make_unique<FPrograms>();
    Next->Device = Ctx.RHI;
    std::string Error;
    if (!Next->Seed.Compile(Ctx, Error) || !Next->Static.Compile(Ctx, Error)
        || !Next->Motion.Compile(Ctx, Error)) return false;
    Programs = std::move(Next);
    return true;
}

bool FResolveBackend::Resolve(const FRenderFrameContext& Ctx, FRenderViewResources& View,
                              FHistory& History, const FTemporalProjection& Projection, FResolvedView& Result)
{
    auto& Graph = Ctx.Builder;
    auto& Candidate = History.Candidate;
    if (History.RHI != Programs->Device || Candidate.Recorded || !Projection.GraphId
        || History.Pending != Graph.SubmissionTicket() || Projection != Candidate.Projection
        || !ValidInputs(Graph, View, Candidate.Grid)) return false;

    const auto Size = History.Extent;
    // A published history must cover every display pixel. An over-target
    // resolve is mandatory, but a failed reservation aborts this graph.
    if (!Ctx.Budget.ReserveBytes(FHistory::RequiredBytes(Size))) return false;
    Ctx.Budget.Charge(std::uint64_t{Size.Width} * Size.Height);
    Result.HistoryUsed = Projection.HasHistory;
    Result.VelocityUsed = Result.HistoryUsed && View.Velocity.Texture.IsValid();
    Candidate.Alpha = View.SceneColor.Alpha;
    Candidate.ReverseZ = View.SceneDepth.ReverseZ;
    Detail::FReproject Old{};
    if (Result.HistoryUsed)
    {
        if (History.PreviousAlpha != Candidate.Alpha || History.PreviousReverseZ != Candidate.ReverseZ)
            return false; // A changed representation requires an explicit cut.
        const auto& Page = History.Pages[History.Front];
        Old.OldColor = Graph.ImportExternalTexture("Temporal.PreviousColor", Page.Color, Detail::ColorImage(Size));
        Old.OldDepth = Graph.ImportExternalTexture("Temporal.PreviousDepth", Page.Depth, Detail::DepthImage(Size));
        if (!Old.OldColor.IsValid() || !Old.OldDepth.IsValid()) return false;
        Old.ClipToPrevious = Candidate.ClipToPrevious;
        Old.Blend = Candidate.Blend;
        Old.Blend[3] = Candidate.Alpha == ERenderAlpha::Premultiplied ? 1.f : 0.f;
    }
    const auto& Page = History.Pages[History.Front ^ 1u];
    Result.Color = Graph.ImportExternalTexture("Temporal.Color", Page.Color, Detail::ColorImage(Size),
                                                ERHITextureState::Undefined);
    Result.Depth = Graph.ImportExternalTexture("Temporal.Depth", Page.Depth, Detail::DepthImage(Size),
                                                ERHITextureState::Undefined);
    if (!Result.Color.IsValid() || !Result.Depth.IsValid()) return false;
    const FShaderFloat4 Screen{1.f / static_cast<float>(Size.Width), 1.f / static_cast<float>(Size.Height),
                               Projection.JitterUV[0], Projection.JitterUV[1]};
    const auto Record = [&](auto& Program) { return Program.Record(Ctx, View, Screen, Old, Result); };
    if (!(Result.VelocityUsed ? Record(Programs->Motion)
        : Result.HistoryUsed ? Record(Programs->Static) : Record(Programs->Seed))) return false;

    // Depth, velocity and material attachments keep their original scene grid.
    View.SceneColor.Texture = Result.Color;
    Candidate.Recorded = true;
    return true;
}

bool FResolveBackend::Record(const FRenderFrameContext& Ctx, const FRequests& Input, FResult& Out)
{
    if (!Programs || !Ctx.Builder || !Ctx.Blackboard) return false;
    auto* Views = Ctx.Blackboard->Find<FRenderViews>();
    const auto* Projections = Ctx.Blackboard->Find<FTemporalViews>();
    if (!Views || !Projections || (!Input.Captures.empty()
        && (Input.Captures.size() != Views->Captures.size() || Input.Captures.size() != Projections->Captures.size())))
        return false;

    FResult Next{};
    bool Any = false;
    if (Input.Main)
    {
        if (Input.Main->GetDisplayExtent() != Ctx.GetDisplayExtent() || Input.Main->Candidate.Grid != Ctx.TargetExtent
            || !Resolve(Ctx, Views->Main, *Input.Main, Projections->Main, Next.Main)) return false;
        Any = true;
    }
    Next.Captures.resize(Input.Captures.size());
    for (std::size_t I = 0; I < Input.Captures.size(); ++I)
    {
        auto* H = Input.Captures[I];
        if (!H) continue;
        if (!Resolve(Ctx, Views->Captures[I], *H, Projections->Captures[I], Next.Captures[I])) return false;
        Any = true;
    }
    if (!Any) return false;
    Out = std::move(Next);
    return true;
}
} // namespace Maho::Temporal
