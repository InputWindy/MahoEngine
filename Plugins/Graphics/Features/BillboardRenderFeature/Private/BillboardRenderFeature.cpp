// Copyright (c) 2026 Maho Engine contributors.
#include <BillboardRenderFeature/BillboardRenderFeature.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <unordered_map>
#include <vector>

namespace Maho::Billboard
{
namespace
{
using namespace Gameplay;

struct FShader
{
    MAHO_BEGIN_PASS_PARAMETERS(FParameters)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
        MAHO_VERTEX_BUFFER(0, Quads)
        MAHO_SAMPLED_TEXTURE_2D(Atlas, NearestClamp)
    MAHO_END_PASS_PARAMETERS()

    static constexpr auto VertexSource = R"(#version 450
#include <Maho/Parameters.glsl>
layout(location=0) in vec4 Corner;
layout(location=1) in vec4 StepX;
layout(location=2) in vec4 StepY;
layout(location=3) in vec4 Rect;
layout(location=4) in vec4 Tint;
layout(location=0) out vec2 UV;
layout(location=1) flat out vec4 Color;
void main() {
    const vec2 p[6]=vec2[6](vec2(0,0),vec2(1,0),vec2(0,1),vec2(0,1),vec2(1,0),vec2(1,1));
    vec2 q=p[gl_VertexIndex];
    gl_Position=Corner+StepX*q.x+StepY*q.y;
    UV=mix(Rect.xy,Rect.zw,q);
    Color=Tint;
}
)";
    static constexpr auto FragmentSource = R"(#version 450
#include <Maho/Parameters.glsl>
layout(location=0) in vec2 UV;
layout(location=1) flat in vec4 Color;
layout(location=0) out vec4 Result;
void main() {
    vec4 c=texture(Atlas,UV)*Color;
    Result=vec4(c.rgb*c.a,c.a);
}
)";
};

// Keep w on both edges. Hardware clipping, perspective-correct UV and depth
// interpolation therefore agree even for a tilted cutout crossing the near plane.
struct FQuad
{
    FVec4 Corner, StepX, StepY, Rect, Tint;
};
static_assert(sizeof(FQuad) == 80);

FRHIGraphicsPipelineState RasterState()
{
    static constexpr std::array Bindings{FRHIVertexBinding{0, sizeof(FQuad), true}};
    static constexpr std::array Attributes{
        FRHIVertexAttribute{0, 0, ERHIVertexFormat::Float4, offsetof(FQuad, Corner)},
        FRHIVertexAttribute{1, 0, ERHIVertexFormat::Float4, offsetof(FQuad, StepX)},
        FRHIVertexAttribute{2, 0, ERHIVertexFormat::Float4, offsetof(FQuad, StepY)},
        FRHIVertexAttribute{3, 0, ERHIVertexFormat::Float4, offsetof(FQuad, Rect)},
        FRHIVertexAttribute{4, 0, ERHIVertexFormat::Float4, offsetof(FQuad, Tint)}};
    FRHIGraphicsPipelineState S{};
    S.VertexBindings = Bindings;
    S.VertexAttributes = Attributes;
    S.CullMode = ERHICullMode::None;
    S.bDepthTest = true;
    S.bDepthWrite = false;
    S.DepthCompareOp = ERHICompareOp::GreaterOrEqual;
    S.ColorBlendModes[0] = ERHIBlendModeType::PremultipliedAlpha;
    S.DebugName = "Billboard.Alpha";
    return S;
}

struct FBasis
{
    FVec3 Forward, Right, Up;

    bool Initialize(const FView& View)
    {
        for (const auto F : View.ViewProjection.M)
            if (!std::isfinite(F)) return false;
        if (!View.Eye.IsFinite() || !View.Forward.IsFinite() || !View.Up.IsFinite()
            || View.ViewProjection.Row(0) == FVec4{} || View.ViewProjection.Row(1) == FVec4{}
            || View.ViewProjection.Row(3) == FVec4{}) return false;
        Forward = View.Forward.Normalized();
        Right = Forward.Cross(View.Up.Normalized()).Normalized();
        Up = Right.Cross(Forward);
        return Up.LengthSq() > .99f;
    }

    // At the poles a cross product has no direction. Project a camera basis
    // vector into the required plane, keeping the authored axis unchanged.
    FVec3 FallbackRight(FVec3 Normal) const
    {
        auto R = Right - Normal * Right.Dot(Normal);
        if (R.LengthSq() < .01f) R = Up - Normal * Up.Dot(Normal);
        return R.Normalized();
    }
};

unsigned Outside(FVec4 P)
{
    return (P.X < -P.W) | ((P.X > P.W) << 1) | ((P.Y < -P.W) << 2)
        | ((P.Y > P.W) << 3) | ((P.Z < 0) << 4) | ((P.Z > P.W) << 5) | ((P.W <= 0) << 6);
}

struct FItem
{
    std::int32_t Layer, Order;
    float Depth;
    std::uint64_t Object;
    FRDGTextureHandle Atlas;
    FQuad Quad;

    bool operator<(const FItem& B) const
    {
        if (Layer != B.Layer) return Layer < B.Layer;
        if (Order != B.Order) return Order < B.Order;
        if (Depth != B.Depth) return Depth > B.Depth;
        return Object < B.Object;
    }
};

bool Project(const FRenderProxy& P, const FBillboardProxy& B, const FView& View, const FBasis& Basis,
             FRHIExtent2D Size, FItem& Item, bool& Visible)
{
    const auto Delta = P.RelativePosition - View.Eye;
    Item.Depth = Delta.Dot(Basis.Forward);
    if (!std::isfinite(Item.Depth)) return false;
    const auto& VP = View.ViewProjection;
    const auto Center = VP * FVec4(P.RelativePosition);
    auto& Q = Item.Quad;
    const float Width = P.Scale.X * B.Size.X, Height = P.Scale.Y * B.Size.Y;
    if (B.Units == EBillboardSize::Pixels)
    {
        Q.StepX = {Width * (2.f / Size.Width) * Center.W, 0, 0, 0};
        Q.StepY = {0, Height * (2.f / Size.Height) * Center.W, 0, 0};
    }
    else
    {
        FVec3 Right = Basis.Right, Up = Basis.Up;
        if (B.Facing != EBillboardFacing::ViewPlane)
        {
            if (!std::isfinite(Delta.LengthSq())) return false;
            const auto Aim = Delta.LengthSq() > KMathEpsilonSq ? Delta.Normalized() : Basis.Forward;
            const bool Locked = B.Facing == EBillboardFacing::LockedAxis;
            if (Locked) Up = B.Axis.Normalized();
            Right = Aim.Cross(Up);
            Right = Right.LengthSq() > KMathEpsilonSq ? Right.Normalized() : Basis.FallbackRight(Locked ? Up : Aim);
            if (!Locked) Up = Right.Cross(Aim);
        }
        Q.StepX = VP * FVec4(Right * Width, 0);
        Q.StepY = VP * FVec4(Up * -Height, 0);
    }
    Q.Corner = Center - Q.StepX * B.Pivot.X - Q.StepY * B.Pivot.Y;
    Q.Rect = B.UV;
    Q.Tint = B.Tint;
    unsigned Mask = ~0u;
    for (auto C : {Q.Corner, Q.Corner + Q.StepX, Q.Corner + Q.StepY, Q.Corner + Q.StepX + Q.StepY})
    {
        if (!C.IsFinite()) return false;
        Mask &= Outside(C);
    }
    Visible = !Mask;
    return true;
}

using FAtlases = std::unordered_map<FAssetGuid, FRDGTextureHandle, FAssetGuidHasher>;
} // namespace

struct FBillboardRenderFeature::FState
{
    TCompiledShader<FShader> Compiled{};
    TGraphicsPipeline<FShader> Pipeline{};
    std::weak_ptr<const Gameplay::FRenderScenePacket> Last;

    struct FPageRows
    {
        static_assert(Gameplay::FRenderProxyPage::Capacity <= UINT8_MAX + 1u);
        std::weak_ptr<const Gameplay::FRenderProxyPage> Source;
        std::array<std::uint8_t, Gameplay::FRenderProxyPage::Capacity> Offsets{};
        std::size_t Count = 0;
    };
    std::vector<FPageRows> Pages;
    std::size_t RowCount = 0;

    // Cache only membership, never transform, view order or a graph handle.
    bool Index(const Gameplay::FRenderSceneSnapshot& Scene, FStats& Stats)
    {
        using namespace Gameplay;
        if (!Scene || Scene->Dimension != ESpaceDimType::Space3D) return false;
        const auto Previous = Last.lock();
        if (Previous == Scene) return true;
        // A producer can construct packets manually. A delta never proves a
        // row exists or still has the same kind. Only an identical immutable
        // page can reuse offsets without inspecting its contents.
        const auto Changes = Scene->ChangesSince(Previous);
        const bool Stable = Changes && std::ranges::all_of(*Changes,
            [](const auto& C){ return C.Before == C.After; });
        if (Stable && Scene->Pages.size() != Previous->Pages.size()) return false;

        std::vector<FPageRows> Next;
        Next.reserve(Scene->Pages.size());
        std::size_t Total = 0;
        for (std::size_t I = 0; I < Scene->Pages.size(); ++I)
        {
            const auto& Page = Scene->Pages[I];
            if (!Page || Page->Proxies.empty() || Page->Proxies.size() > FRenderProxyPage::Capacity
                || (I + 1 < Scene->Pages.size() && Page->Proxies.size() != FRenderProxyPage::Capacity)) return false;
            if (I < Pages.size() && Pages[I].Source.lock() == Page)
                Next.push_back(Pages[I]);
            else
            {
                const auto& Proxies = Page->Proxies;
                if (Stable && Proxies.size() != Previous->Pages[I]->Proxies.size()) return false;
                auto& Entry = Next.emplace_back();
                Entry.Source = Page;
                for (std::size_t J = 0; J < Proxies.size(); ++J)
                {
                    const auto& Proxy = Proxies[J];
                    if (Stable && Proxy.Key() != Previous->Pages[I]->Proxies[J].Key()) return false;
                    if (std::holds_alternative<FBillboardProxy>(Proxy.Payload))
                        Entry.Offsets[Entry.Count++] = static_cast<std::uint8_t>(J);
                }
                Stats.Scanned += Proxies.size();
            }
            if (Next.back().Count > UINT32_MAX - Total) return false;
            Total += Next.back().Count;
        }
        // Publish only after every page passed validation. A rejected update
        // must not poison a retry against the preceding packet.
        Pages.swap(Next);
        RowCount = Total;
        Last = Scene;
        return true;
    }

    bool Draw(const FRenderFrameContext& Ctx, const FRenderViewResources& Target, bool Main,
              const FRequest& Request, const FView& View, const FAtlases& Atlases, FStats& Stats)
    {
        using namespace Gameplay;
        if (Target.bDepthOnly) return false;
        auto& Graph = Ctx.Builder;
        const auto Color = Graph.GetTextureDesc(Target.SceneColor.Texture);
        const auto Depth = Graph.GetTextureDesc(Target.SceneDepth.Texture);
        FBasis Basis;
        if (!Color || !Depth || !Basis.Initialize(View) || !Target.SceneDepth.ReverseZ
            || Target.DisplayColor.Texture.IsValid() || Target.OutputColor.Texture.IsValid()
            || Color->Format != ERHIFormat::R16G16B16A16_SFloat
            || !HasFlag(Color->Usage, ERHITextureUsage::ColorAttachment)
            || !IsSampledViewColor(*Color, Main ? Ctx.TargetExtent : FRHIExtent2D{Color->Width, Color->Height},
                                   Target.SceneColor.Alpha)
            || Depth->Width != Color->Width || Depth->Height != Color->Height
            || Depth->Dimension != ERHITextureDimension::Texture2D || Depth->ArrayLayers != 1 || Depth->Depth != 1
            || Depth->SampleCount != ERHISampleCount::Count1 || Depth->Format != ERHIFormat::D32_SFloat
            || !HasFlag(Depth->Usage, ERHITextureUsage::DepthStencilAttachment)
            || HasFlag(Depth->Usage, ERHITextureUsage::Transient)) return false;

        const auto Intent = Main && !Request.bCapture ? ERenderParticipation::MainView : ERenderParticipation::Capture;
        if (!RowCount) return true;
        std::vector<FItem> Items;
        for (std::size_t I = 0; I < Pages.size(); ++I)
        for (const auto J : std::span(Pages[I].Offsets).first(Pages[I].Count))
        {
            const auto& P = Request.Scene->Pages[I]->Proxies[J];
            const auto* B = std::get_if<FBillboardProxy>(&P.Payload);
            if (!B || !B->IsValid() || !P.RelativePosition.IsFinite() || !P.Scale.IsFinite()
                || !P.Intent.IsValid()) return false;
            if (!(View.VisibilityMask & P.VisibilityMask) || !P.Intent.Allows(Intent)
                || !P.Scale.X || !P.Scale.Y || !B->Tint.W) continue;
            FItem Item{P.SortingLayer, P.OrderInLayer, 0, P.Object, {}, {}};
            bool Visible = false;
            if (!Project(P, *B, View, Basis, {Color->Width, Color->Height}, Item, Visible)) return false;
            if (!Visible) continue;
            const auto It = Atlases.find(B->Texture);
            if (It == Atlases.end()) return false;
            Item.Atlas = It->second;
            if (Items.empty()) Items.reserve((std::min)(RowCount, std::size_t{16384}));
            Items.push_back(Item);
        }
        Stats.Culled += RowCount - Items.size();
        if (Items.empty()) return true;
        if (!std::is_sorted(Items.begin(), Items.end())) std::sort(Items.begin(), Items.end());
        if (!Pipeline.IsValid())
        {
            if (!Compiled) return false;
            Pipeline = Ctx.Pipelines.PrepareGraphicsPipeline(Compiled, RasterState());
            if (!Pipeline.IsValid()) return false;
            Compiled = {};
        }

        const auto Capacity = std::bit_ceil(static_cast<std::uint64_t>(Items.size()) * sizeof(FQuad));
        if (!Ctx.Budget.ReserveBytes(Capacity)) return false;
        Ctx.Budget.Charge(Items.size());
        std::vector<FQuad> Quads;
        Quads.reserve(Items.size());
        for (const auto& Item : Items) Quads.push_back(Item.Quad);
        const auto Data = std::as_bytes(std::span(Quads));
        FShader::FParameters P{};
        P.Quads = Graph.CreateTransientBuffer({Capacity, ERHIBufferUsage::Vertex,
            ERHIMemoryUsage::CpuToGpu, "Billboard.Instances"}, Data);
        if (!P.Quads.IsValid()) return false;
        P.RenderTargets[0] = {Target.SceneColor.Texture, ERHILoadOp::Load, ERHIStoreOp::Store};
        P.RenderTargets.DepthStencil = {Target.SceneDepth.Texture, ERHILoadOp::Load, ERHIStoreOp::Store};
        P.RenderTargets.DepthStencil.ReadOnly = true;
        Stats.Visible += Items.size();
        Stats.UploadBytes += Data.size();
        // Adjacent runs only. Global texture sorting would break source-over.
        for (std::uint32_t First = 0; First < Items.size();)
        {
            auto End = First + 1;
            while (End < Items.size() && Items[End].Atlas == Items[First].Atlas) ++End;
            P.Atlas = Items[First].Atlas;
            if (!Graph.AddPass("Billboard.Draw", Pipeline, P, [First, Count = End - First](FGraphicsPassContext& Cmd)
                { Cmd.Draw(6, Count, 0, First); })) return false;
            First = End;
            ++Stats.Draws;
        }
        return true;
    }

    bool Record(const FRenderFrameContext& Ctx, const FRequest& Request, const FRenderViews& Views, FStats& Stats)
    {
        if (Request.Captures.size() != Views.Captures.size() || !Index(Request.Scene, Stats)) return false;
        FAtlases Atlases;
        for (const auto& A : Request.Textures)
        {
            const auto D = Ctx.Builder.GetTextureDesc(A.Texture);
            if (!D || !A.Id.IsValid() || !Atlases.emplace(A.Id, A.Texture).second
                || (D->Format != ERHIFormat::R8G8B8A8_UNorm && D->Format != ERHIFormat::R8G8B8A8_SRGB)
                || !IsSampledViewColor(*D, {D->Width, D->Height}, ERenderAlpha::Opaque)) return false;
        }
        if (!Draw(Ctx, Views.Main, true, Request, Request.Main, Atlases, Stats)) return false;
        const auto Enabled = [&](std::size_t I)
        {
            return Request.Captures[I].VisibilityMask && !Views.Captures[I].bDepthOnly;
        };
        for (std::size_t I = 0; I < Views.Captures.size(); ++I)
        {
            if (!Enabled(I)) continue;
            const auto& Capture = Views.Captures[I];
            if (Capture.SceneColor.Texture == Views.Main.SceneColor.Texture) return false;
            for (std::size_t J = 0; J < I; ++J)
                if (Enabled(J) && Capture.SceneColor.Texture == Views.Captures[J].SceneColor.Texture) return false;
            if (!Draw(Ctx, Capture, false, Request, Request.Captures[I], Atlases, Stats)) return false;
        }
        return true;
    }
};

FBillboardRenderFeature::FBillboardRenderFeature() = default;
FBillboardRenderFeature::~FBillboardRenderFeature() = default;

bool FBillboardRenderFeature::OnAttach(const FRenderContext& Ctx)
{
    if (!Ctx.ShaderCompiler || State) return false;
    Error.clear();
    auto Next = std::make_unique<FState>();
    Next->Compiled = Ctx.ShaderCompiler->Compile<FShader>(Error);
    if (!Next->Compiled) return false;
    State = std::move(Next);
    return true;
}

void FBillboardRenderFeature::OnDetach(const FRenderContext&) noexcept { OnDeviceFault(); }
void FBillboardRenderFeature::OnDeviceFault() noexcept { State.reset(); Stats = {}; }

void FBillboardRenderFeature::OnRecord(const FRenderFrameContext& Ctx)
{
    Stats = {};
    const auto* Request = Ctx.Blackboard ? Ctx.Blackboard->Find<FRequest>() : nullptr;
    const auto* Views = Ctx.Blackboard ? Ctx.Blackboard->Find<FRenderViews>() : nullptr;
    FStats Current{};
    if (!State || !Request || !Views || !State->Record(Ctx, *Request, *Views, Current)) return Ctx.RequestAbort();
    Stats = Current;
}
} // namespace Maho::Billboard
