// Copyright (c) 2026 Maho Engine contributors.
#include <UIRenderFeature/UIRenderFeature.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Maho
{
namespace
{

// The packet is already a GPU vertex stream. Unpack the color in the vertex
// shader so interpolation operates on straight RGBA, with no CPU expansion.
static_assert(std::is_trivially_copyable_v<FUIDrawVertex> && sizeof(FUIDrawVertex) == 20);
constexpr std::string_view VertexShader = R"(#version 450
layout(location = 0) in vec2 inPos;
layout(location = 1) in vec2 inUV;
layout(location = 2) in uint inColor;
#include <Maho/Parameters.glsl>
layout(location = 0) out vec2 UV;
layout(location = 1) out vec4 Color;
void main()
{
    gl_Position = vec4((inPos / Params.CanvasSize) * 2.0 - 1.0, 0.0, 1.0);
    UV = inUV;
    Color = unpackUnorm4x8(inColor);
    if (Params.DecodeVertex != 0u) {
        vec3 c = Color.rgb;
        Color.rgb = mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), greaterThan(c,vec3(0.04045)));
    }
}
)";

constexpr std::string_view FragmentShader = R"(#version 450
#include <Maho/Parameters.glsl>
layout(location = 0) in vec2 UV;
layout(location = 1) in vec4 Color;
layout(location = 0) out vec4 outColor;
void main() { outColor = texture(Image, UV) * Color; }
)";

struct FScissor
{
    std::uint32_t X, Y, Width, Height;
    bool operator==(const FScissor&) const noexcept = default;
};

// Project the half-open rectangle into framebuffer coordinates. Clamp before
// conversion so negative or oversized client clips cannot wrap to large ints.
FScissor ProjectClip(const FUIDrawCommand& Cmd, const FUIDrawPacket& Packet, FRHIExtent2D Extent)
{
    if (Cmd.Left >= Cmd.Right || Cmd.Top >= Cmd.Bottom) return {};
    const auto X = [&](double N) { return std::clamp(N / Packet.Width, 0.0, 1.0) * Extent.Width; };
    const auto Y = [&](double N) { return std::clamp(N / Packet.Height, 0.0, 1.0) * Extent.Height; };
    // Include exactly the pixels whose centers lie inside the clip.
    const auto Edge = [](double N) { return static_cast<std::uint32_t>(std::ceil(N - 0.5)); };
    const auto Left = Edge(X(Cmd.Left));
    const auto Top = Edge(Y(Cmd.Top));
    return {Left, Top, Edge(X(Cmd.Right)) - Left, Edge(Y(Cmd.Bottom)) - Top};
}

bool IsColor2D(const FRHITextureDesc& D)
{
    return D.Dimension == ERHITextureDimension::Texture2D && D.ArrayLayers == 1 && D.Depth == 1
        && D.Width && D.Height && D.Width <= INT32_MAX && D.Height <= INT32_MAX
        && D.Format != ERHIFormat::Unknown && !IsDepthFormat(D.Format) && !IsIntegerColorFormat(D.Format);
}

std::uint64_t ImageKey(FUITextureHandle H) noexcept
{
    return (static_cast<std::uint64_t>(H.Generation) << 32) | H.Index;
}

MAHO_BEGIN_SHADER_PARAMETERS(FBatch)
    MAHO_SAMPLED_TEXTURE_2D(Image, LinearClamp)
    FScissor Scissor;
    std::uint32_t FirstIndex, IndexCount, AtlasIndex;
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_PASS_PARAMETERS(FDrawPass)
    MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_VERTEX_BUFFER(0, Vertices)
    MAHO_INDEX_BUFFER(Indices)
    MAHO_SHADER_VALUE(FShaderFloat2, CanvasSize)
    MAHO_SHADER_VALUE(std::uint32_t, DecodeVertex)
    MAHO_DRAW_LIST(FBatch, Batches)
MAHO_END_PASS_PARAMETERS()

struct FUIShader
{
    using FParameters = FDrawPass;
    static constexpr auto VertexSource = VertexShader;
    static constexpr auto FragmentSource = FragmentShader;
};

void DrawUI(FGraphicsPassContext& Cmd, const FDrawPass& Pass)
{
    FScissor Clip{};
    for (const auto& Batch : Pass.Batches)
    {
        Cmd.BindDrawParameters(Batch);
        if (Batch.Scissor != Clip)
        {
            Clip = Batch.Scissor;
            Cmd.SetScissor(static_cast<std::int32_t>(Clip.X), static_cast<std::int32_t>(Clip.Y),
                Clip.Width, Clip.Height);
        }
        Cmd.DrawIndexed(Batch.IndexCount, 1, Batch.FirstIndex);
    }
}

struct FAtlasTexture
{
    IRHIResources& Device;
    FRHITextureDesc Desc{};
    FRHITextureHandle Handle{};
    std::weak_ptr<const FUIDrawAtlas> Page;

    FAtlasTexture(IRHIResources& Rhi, const FUIDrawAtlas& Atlas) : Device(Rhi)
    {
        Desc.Width = Atlas.Width;
        Desc.Height = Atlas.Height;
        Desc.Format = ERHIFormat::R8G8B8A8_UNorm;
        Desc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
        Desc.DebugName = "UI.Atlas";
        Handle = Device.CreateTexture(Desc);
    }
    FAtlasTexture(const FAtlasTexture&) = delete;
    FAtlasTexture& operator=(const FAtlasTexture&) = delete;
    ~FAtlasTexture()
    {
        if (Handle.IsValid()) Device.DestroyResources(std::span(&Handle, 1), {});
    }
};

using FSlot = std::vector<std::unique_ptr<FAtlasTexture>>;
struct FUpload
{
    std::uint32_t Index;
    std::unique_ptr<FAtlasTexture> Replacement;
};

// Revisions can repeat across producers and restarts. Compare live objects
// without pinning geometry or pixels between graphs or reusing stale addresses.
template<class T>
bool IsSameObject(const std::weak_ptr<const T>& Cached, const std::shared_ptr<const T>& Source)
{
    return !Cached.owner_before(Source) && !Source.owner_before(Cached) && Cached.lock() == Source;
}

struct FAtlasBindings
{
    struct FPage
    {
        FRDGTextureHandle Imported{};
        bool Required = false;
    };
    std::vector<FPage> Uses;
    std::vector<FUpload> Uploads;
    std::uint64_t UploadBytes = 0;

    // Atlas indices follow first use in a packet. Reorder owning pointers before
    // importing any textures. GPU resources stay alive even if this graph aborts.
    static void MatchPages(FSlot& Slot, const FUIDrawPacket& Packet)
    {
        const auto& Pages = Packet.Atlases;
        if (Slot.size() < Pages.size()) Slot.resize(Pages.size());
        if (Slot.size() < 2) return;

        std::size_t First = 0;
        while (First < Pages.size() && Slot[First] && IsSameObject(Slot[First]->Page, Pages[First])) ++First;
        if (First == Pages.size()) return;

        // Only build the permutation on a miss. Matching all resident pages
        // also preserves B when a new page X is inserted before B.
        std::unordered_map<const FUIDrawAtlas*, std::size_t> Destinations;
        for (auto I = First; I < Pages.size(); ++I)
            if (Pages[I]) Destinations.emplace(Pages[I].get(), I);
        for (auto I = First; I < Slot.size(); ++I)
        {
            while (Slot[I])
            {
                const auto Page = Slot[I]->Page.lock();
                const auto It = Destinations.find(Page.get());
                if (It == Destinations.end()) break;
                const auto To = It->second;
                Destinations.erase(It);
                if (I == To) break;
                std::swap(Slot[I], Slot[To]);
            }
        }
    }

    // Budget only pages used by visible commands. Complete preflight before
    // touching slot ownership or allocating replacement textures.
    bool Require(const FRenderFrameContext& Ctx, const FUIDrawPacket& Packet, std::uint32_t Index)
    {
        if (!Ctx.Caps || Index >= Packet.Atlases.size() || !Packet.Atlases[Index]
            || !Packet.Atlases[Index].use_count()) return false;
        if (Uses.empty()) Uses.resize(Packet.Atlases.size());
        if (Uses[Index].Required) return true;
        const auto& Atlas = *Packet.Atlases[Index];
        const auto Limit = Ctx.Caps->Raw.MaxTextureDimension2D;
        if (!Atlas.Width || !Atlas.Height || Atlas.Width > Limit || Atlas.Height > Limit
            || Atlas.RGBA.size() % 4 || Atlas.RGBA.size() / 4 != std::uint64_t{Atlas.Width} * Atlas.Height
            || !Ctx.Budget.ReserveBytes(Atlas.RGBA.size())) return false;
        Uses[Index].Required = true;
        return true;
    }

    FRDGTextureHandle Bind(FRDGGraphView& Graph, IRHIResources& Device, FSlot& Slot,
        const FUIDrawPacket& Packet, std::uint32_t Index)
    {
        auto& Imported = Uses[Index].Imported;
        if (Imported.IsValid()) return Imported;
        const auto& Atlas = *Packet.Atlases[Index];
        auto* Texture = Slot[Index].get();
        const bool Replace = !Texture || Texture->Desc.Width != Atlas.Width || Texture->Desc.Height != Atlas.Height;
        if (Replace || !IsSameObject(Texture->Page, Packet.Atlases[Index]))
        {
            Uploads.push_back({Index, {}});
            UploadBytes += Atlas.RGBA.size();
            if (Replace)
            {
                Uploads.back().Replacement = std::make_unique<FAtlasTexture>(Device, Atlas);
                Texture = Uploads.back().Replacement.get();
                if (!Texture->Handle.IsValid()) return {};
            }
        }
        return Imported = Graph.ImportExternalTexture(Texture->Desc.DebugName, Texture->Handle,
            Texture->Desc, ERHITextureState::ShaderRead);
    }
};

} // namespace

struct FUIDrawBackend::FImpl
{
    explicit FImpl(FUIRenderFeatureConfig Settings) : VertexEncoding(Settings.VertexEncoding) {}
    explicit FImpl(FUICanvasConfig Settings)
        : VertexEncoding(Settings.VertexEncoding), CanvasClear(Settings.CanvasClear) {}

    const EOutputEncoding VertexEncoding;
    const std::optional<FRHIClearColor> CanvasClear{};
    std::unordered_map<std::uint64_t, std::string> Images;
    FUIRenderStats LastStats{};

    // RenderFramework's device lease covers OnAttach through OnDetach.
    IRHIResources* Device = nullptr;
    std::vector<FSlot> Slots;
    std::weak_ptr<const FUIDrawPacket> Validated;
    TCompiledShader<FUIShader> PendingShader;
    TGraphicsPipeline<FUIShader> Pipeline;

    void ResetAttachment() noexcept
    {
        Slots.clear();
        Device = nullptr;
        Pipeline = {};
        Validated.reset();
        PendingShader = {};
        LastStats = {};
    }

    bool PreparePipeline(IRDGPipelineCache& Cache)
    {
        if (Pipeline.IsValid()) return true;

        constexpr std::array Bindings{FRHIVertexBinding{0, sizeof(FUIDrawVertex), false}};
        constexpr std::array Attributes{
            FRHIVertexAttribute{0, 0, ERHIVertexFormat::Float2, offsetof(FUIDrawVertex, X)},
            FRHIVertexAttribute{1, 0, ERHIVertexFormat::Float2, offsetof(FUIDrawVertex, U)},
            FRHIVertexAttribute{2, 0, ERHIVertexFormat::UInt32, offsetof(FUIDrawVertex, Color)},
        };
        FRHIGraphicsPipelineState State{};
        State.VertexBindings = Bindings;
        State.VertexAttributes = Attributes;
        State.ColorBlendModes[0] = ERHIBlendModeType::AlphaBlend;
        State.bDepthTest = State.bDepthWrite = false;
        State.CullMode = ERHICullMode::None;
        State.DebugName = "UI.Pipeline";
        Pipeline = Cache.PrepareGraphicsPipeline(PendingShader, State);
        if (!Pipeline.IsValid()) return false;
        PendingShader = {}; // RDG owns the program for all attachment variants.
        return true;
    }

    FRDGTextureHandle ResolveImage(const FRenderFrameContext& Ctx, FUITextureHandle Image) const
    {
        const auto It = Images.find(ImageKey(Image));
        if (It == Images.end() || !Ctx.Blackboard) return {};
        const auto Handle = Ctx.Blackboard->FindTexture(It->second);
        const auto Desc = Ctx.Builder.GetTextureDesc(Handle);
        if (!Desc || !IsColor2D(*Desc) || Desc->SampleCount != ERHISampleCount::Count1
            || !HasFlag(Desc->Usage, ERHITextureUsage::Sampled)) return {};
        return Handle;
    }

    bool PrepareSlot(FRDGGraphView& Graph, const FUIDrawSnapshot& Source, std::vector<FUpload> Uploads)
    {
        const std::size_t SlotIndex = Graph.GetSlot();
        // No synchronous slot callback on clean reuse. Atlas versions are only
        // committed after a successful upload, independent of later graph failure.
        // An image-only graph need not evict a warm font atlas.
        if (Uploads.empty() && (Source->Atlases.empty() || Slots[SlotIndex].size() <= Source->Atlases.size()))
            return true;
        return Graph.OnSlotReady([this, SlotIndex, Source, Changes = std::move(Uploads)]() mutable
        {
            auto& Slot = Slots[SlotIndex];
            const auto& Atlases = Source->Atlases;
            if (Slot.size() > Atlases.size()) Slot.resize(Atlases.size());
            for (auto& Change : Changes)
            {
                auto& Current = Slot[Change.Index];
                auto& Destination = Change.Replacement ? Change.Replacement : Current;
                const auto& Page = Atlases[Change.Index];
                Destination->Page.reset();
                if (!Device->UploadTextureBlocking(Destination->Handle, Page->RGBA)) return false;
                Destination->Page = Page;
                if (Change.Replacement) Current = std::move(Change.Replacement);
                ++LastStats.AtlasUploads;
            }
            return true;
        });
    }

    bool Record(const FRenderFrameContext& Ctx, const FUIDrawSnapshot& Source, FDisplayColor& Out)
    {
        auto& Graph = Ctx.Builder;
        auto* Views = Ctx.Blackboard->Find<FRenderViews>();
        if (Graph.GetPresentSource().IsValid() || (Views && Views->Main.OutputColor.Texture.IsValid())) return false;
        const auto Extent = Ctx.GetDisplayExtent();
        FRDGTextureHandle Target{};
        FDrawPass Draw{};
        if (CanvasClear)
        {
            const auto Pixels = std::uint64_t{Extent.Width} * Extent.Height;
            if (Views || Pixels > UINT64_MAX / 8 || !Ctx.Budget.ReserveBytes(Pixels * 8)) return false;
            Target = Graph.CreateTransientTexture({Extent.Width, Extent.Height, 1, ERHIFormat::R16G16B16A16_SFloat,
                ERHITextureUsage::Sampled | ERHITextureUsage::ColorAttachment, "UI.DisplayColor"});
            if (!Target.IsValid()) return false;
            Out = {Target, ERenderAlpha::Premultiplied};
            const auto C = *CanvasClear;
            Draw.RenderTargets[0] = {Target, ERHILoadOp::Clear, ERHIStoreOp::Store, {C.R*C.A, C.G*C.A, C.B*C.A, C.A}};
        }
        else
        {
            if (!Views) return false;
            const auto& Main = Views->Main;
            if (Main.bDepthOnly)
            {
                const auto Depth = Graph.GetTextureDesc(Main.SceneDepth.Texture);
                return Depth && IsDepthFormat(Depth->Format)
                    && !Main.SceneColor.Texture.IsValid() && !Main.DisplayColor.Texture.IsValid();
            }
            const auto Display = Main.DisplayColor;
            if (Display.Texture == Main.SceneColor.Texture
                || (Display.Alpha != ERenderAlpha::Opaque && Display.Alpha != ERenderAlpha::Premultiplied)) return false;
            Target = Display.Texture;
            Out = Display;
            const auto Published = Graph.GetTextureDesc(Target);
            if (!Published || !IsColor2D(*Published) || !HasFlag(Published->Usage, ERHITextureUsage::ColorAttachment)
                || HasFlag(Published->Usage, ERHITextureUsage::Transient)
                || Published->Width != Extent.Width || Published->Height != Extent.Height) return false;
            Draw.RenderTargets[0] = {Target, ERHILoadOp::Load, ERHIStoreOp::Store};
        }

        const auto Empty = [&]
        {
            return !CanvasClear || Graph.AddPass("UI.Clear", Draw.RenderTargets,
                [](IRDGPassBuilder&, const FRHIRenderTargetLayout&) -> FRDGExecuteFn
                {
                    return [](const FRDGPassContext&) {};
                });
        };
        if (!Source || Source->Commands.empty()) return Empty();
        const auto& Packet = *Source;
        if (!(Packet.Width > 0 && Packet.Height > 0) || !std::isfinite(Packet.Width)
            || !std::isfinite(Packet.Height) || Packet.Vertices.size() > UINT32_MAX
            || Packet.Indices.size() > UINT32_MAX || Packet.Commands.size() > UINT32_MAX
            || Graph.GetSlot() >= Slots.size()) return false;

        Draw.CanvasSize = {Packet.Width, Packet.Height};
        Draw.DecodeVertex = VertexEncoding == EOutputEncoding::SRGB;
        FUIRenderStats Stats{};
        FAtlasBindings Textures;
        Draw.Batches.reserve(Packet.Commands.size());
        for (const auto& Cmd : Packet.Commands)
        {
            if (!Cmd.IndexCount) continue;
            if (Cmd.FirstIndex > Packet.Indices.size() || Cmd.IndexCount > Packet.Indices.size() - Cmd.FirstIndex
                || Cmd.IndexCount % 3 || !std::isfinite(Cmd.Left) || !std::isfinite(Cmd.Top)
                || !std::isfinite(Cmd.Right) || !std::isfinite(Cmd.Bottom)) return false;
            const auto Clip = ProjectClip(Cmd, Packet, Extent);
            if (!Clip.Width || !Clip.Height) continue;

            const bool Image = Cmd.Image.IsValid();
            FRDGTextureHandle Texture{};
            if (Image)
            {
                Texture = ResolveImage(Ctx, Cmd.Image);
                if (!Texture.IsValid() || Texture == Target) return false;
            }
            else if (!Textures.Require(Ctx, Packet, Cmd.AtlasIndex)) return false;
            if (!Draw.Batches.empty())
            {
                auto& Last = Draw.Batches.back();
                if (Last.Image == Texture && (Image || Last.AtlasIndex == Cmd.AtlasIndex) && Last.Scissor == Clip
                    && Last.FirstIndex + Last.IndexCount == Cmd.FirstIndex)
                {
                    Last.IndexCount += Cmd.IndexCount;
                    continue;
                }
            }
            Draw.Batches.push_back({Texture, Clip, Cmd.FirstIndex, Cmd.IndexCount, Cmd.AtlasIndex});
            if (Image) ++Stats.ImageDrawCalls;
        }
        if (Draw.Batches.empty()) return Empty();
        if (!IsSameObject(Validated, Source))
        {
            if (std::any_of(Packet.Indices.begin(), Packet.Indices.end(),
                    [&](std::uint32_t I) { return I >= Packet.Vertices.size(); })
                || std::any_of(Packet.Vertices.begin(), Packet.Vertices.end(), [](const FUIDrawVertex& V)
                {
                    return !std::isfinite(V.X) || !std::isfinite(V.Y)
                        || !std::isfinite(V.U) || !std::isfinite(V.V);
                })) return false;
            Validated = Source;
        }

        // The pool rounds each stream separately. Upload work is its actual
        // payload, independent of the larger logical capacity.
        const auto Vertices = std::as_bytes(std::span(Packet.Vertices));
        const auto Indices = std::as_bytes(std::span(Packet.Indices));
        const auto VCapacity = std::bit_ceil(std::uint64_t{Vertices.size()});
        const auto ICapacity = std::bit_ceil(std::uint64_t{Indices.size()});
        if (!Ctx.Budget.ReserveBytes(VCapacity + ICapacity) || !PreparePipeline(Ctx.Pipelines)) return false;
        if (!Textures.Uses.empty())
        {
            auto& Slot = Slots[Graph.GetSlot()];
            Textures.MatchPages(Slot, Packet);
            for (auto& Batch : Draw.Batches)
            {
                if (Batch.Image.IsValid()) continue;
                Batch.Image = Textures.Bind(Graph, *Device, Slot, Packet, Batch.AtlasIndex);
                if (!Batch.Image.IsValid() || Batch.Image == Target) return false;
            }
        }
        Draw.Vertices = Graph.CreateTransientBuffer(
            {VCapacity, ERHIBufferUsage::Vertex, ERHIMemoryUsage::CpuToGpu, "UI.Vertices"}, Vertices);
        Draw.Indices = Graph.CreateTransientBuffer(
            {ICapacity, ERHIBufferUsage::Index, ERHIMemoryUsage::CpuToGpu, "UI.Indices"}, Indices);
        if (!Draw.Vertices.IsValid() || !Draw.Indices.IsValid()) return false;

        Stats.PacketRevision = Packet.Revision;
        Stats.TotalVertexCount = static_cast<std::uint32_t>(Packet.Vertices.size());
        Stats.TotalIndexCount = static_cast<std::uint32_t>(Packet.Indices.size());
        Stats.DrawCalls = static_cast<std::uint32_t>(Draw.Batches.size());
        if (!PrepareSlot(Graph, Source, std::move(Textures.Uploads))) return false;
        if (!Graph.AddPass("UI.Render", Pipeline, std::move(Draw), &DrawUI)) return false;

        // Defer no visible upload. Usage tracks declaration even if a later
        // feature cancels the graph. Only PrepareSlot commits page identity.
        Ctx.Budget.Charge(Textures.UploadBytes + Vertices.size() + Indices.size());
        LastStats = Stats;
        return true;
    }
};

FUIDrawBackend::FUIDrawBackend(FUIRenderFeatureConfig Config)
    : Impl(std::make_unique<FImpl>(std::move(Config))) {}

FUIDrawBackend::FUIDrawBackend(FUICanvasConfig Config)
    : Impl(std::make_unique<FImpl>(std::move(Config))) {}

FUIDrawBackend::~FUIDrawBackend() = default;

bool FUIDrawBackend::RegisterImageTexture(FUITextureHandle Image, std::string_view Key)
{
    if (!Image.IsValid() || Key.empty()) return false;
    Impl->Images.insert_or_assign(ImageKey(Image), std::string(Key));
    return true;
}

void FUIDrawBackend::UnregisterImageTexture(FUITextureHandle Image) noexcept
{
    Impl->Images.erase(ImageKey(Image));
}

FUIRenderStats FUIDrawBackend::GetLastFrameStats() const noexcept { return Impl->LastStats; }

bool FUIDrawBackend::Initialize(const FRenderContext& Ctx)
{
    if (Impl->Device || !Ctx.Caps || !Ctx.RHI || !Ctx.RHI->IsInitialized() || !Ctx.RDG || !Ctx.RDG->GetSlotCount()
        || !Ctx.ShaderCompiler || (Impl->VertexEncoding != EOutputEncoding::Linear
            && Impl->VertexEncoding != EOutputEncoding::SRGB))
        return false;
    if (Impl->CanvasClear)
    {
        const auto C = *Impl->CanvasClear;
        for (const auto V : {C.R, C.G, C.B, C.A})
            if (!(V >= 0 && V <= 1)) return false;
    }
    try
    {
        std::string Error;
        auto Shader = Ctx.ShaderCompiler->Compile<FUIShader>(Error);
        if (!Shader || Shader.GetProgram().Format != Ctx.Caps->Raw.ShaderFormat) return false;
        Impl->Slots = std::vector<FSlot>(Ctx.RDG->GetSlotCount());
        Impl->PendingShader = std::move(Shader);
        Impl->Device = Ctx.RHI;
        return true;
    }
    catch (...) { Impl->ResetAttachment(); return false; }
}

bool FUIDrawBackend::Record(const FRenderFrameContext& Ctx, const FUIDrawSnapshot& Source, FDisplayColor& Out)
{
    Impl->LastStats = {};
    if (!Impl->Device || !Ctx.Builder || !Ctx.Blackboard || (Source && !Source.use_count())) return false;
    if (!Impl->CanvasClear && (!Source || Source->Commands.empty())) return true;
    return Impl->Record(Ctx, Source, Out);
}

void FUIDrawBackend::Shutdown(const FRenderContext&) noexcept
{
    // The framework has drained CPU and GPU users of all slots.
    Impl->ResetAttachment();
}

void FUIDrawBackend::DeviceFault() noexcept
{
    // No safe device access. Leave retirement to device teardown.
    for (auto& Slot : Impl->Slots)
        for (auto& Atlas : Slot)
            if (Atlas) Atlas->Handle = {};
    Impl->ResetAttachment();
}

} // namespace Maho
