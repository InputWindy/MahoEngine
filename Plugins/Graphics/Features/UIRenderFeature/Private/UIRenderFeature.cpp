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
    vec2 ndc = (inPos / Params.Projection.xy) * 2.0 - 1.0;
    vec2 rotated = ndc.x * Params.Projection.zw + ndc.y * vec2(-Params.Projection.w, Params.Projection.z);
    gl_Position = vec4(rotated, 0.0, 1.0);
    UV = inUV;
    Color = unpackUnorm4x8(inColor);
}
)";

constexpr std::string_view FragmentShader = R"(#version 450
#include <Maho/Parameters.glsl>
layout(location = 0) in vec2 UV;
layout(location = 1) in vec4 Color;
layout(location = 0) out vec4 outColor;
void main() { outColor = texture(Image, UV) * Color; }
)";

struct FProjection
{
    float Width, Height;
    float Cos = 1, Sin = 0;

    FProjection(const FUIDrawPacket& Packet, ERHISurfaceTransform Transform)
        : Width(Packet.Width), Height(Packet.Height)
    {
        switch (Transform)
        {
        case ERHISurfaceTransform::Rotate90:  Cos = 0; Sin = 1; break;
        case ERHISurfaceTransform::Rotate180: Cos = -1; break;
        case ERHISurfaceTransform::Rotate270: Cos = 0; Sin = -1; break;
        default: break;
        }
    }
};
static_assert(sizeof(FProjection) == 16);

struct FScissor
{
    std::uint32_t X, Y, Width, Height;
    bool operator==(const FScissor&) const noexcept = default;
};

// Project the half-open rectangle into framebuffer coordinates. Clamp before
// conversion so negative or oversized client clips cannot wrap to large ints.
FScissor ProjectClip(const FUIDrawCommand& Cmd, const FProjection& P, FRHIExtent2D Extent)
{
    if (Cmd.Left >= Cmd.Right || Cmd.Top >= Cmd.Bottom) return {};
    const auto Project = [&](double X, double Y)
    {
        X = X / P.Width - 0.5;
        Y = Y / P.Height - 0.5;
        return std::pair{
            std::clamp(X * P.Cos - Y * P.Sin + 0.5, 0.0, 1.0) * Extent.Width,
            std::clamp(X * P.Sin + Y * P.Cos + 0.5, 0.0, 1.0) * Extent.Height };
    };
    const auto [X0, Y0] = Project(Cmd.Left, Cmd.Top);
    const auto [X1, Y1] = Project(Cmd.Right, Cmd.Bottom);
    if (X0 == X1 || Y0 == Y1) return {};
    // Include exactly the pixels whose centers lie inside the clip.
    const auto Edge = [](double N) { return static_cast<std::uint32_t>(std::ceil(N - 0.5)); };
    const auto X = Edge(std::min(X0, X1));
    const auto Y = Edge(std::min(Y0, Y1));
    return {X, Y, Edge(std::max(X0, X1)) - X, Edge(std::max(Y0, Y1)) - Y};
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
    std::uint32_t FirstIndex, IndexCount;
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_PASS_PARAMETERS(FDrawPass)
    MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_VERTEX_BUFFER(0, Vertices)
    MAHO_INDEX_BUFFER(Indices)
    MAHO_SHADER_VALUE(FShaderFloat4, Projection)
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
    std::vector<FRDGTextureHandle> Imported;
    std::vector<FUpload> Uploads;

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

    FRDGTextureHandle Bind(FRDGGraphView& Graph, IRHIResources& Device, FSlot& Slot,
        const FUIDrawPacket& Packet, std::uint32_t Index)
    {
        if (Index >= Packet.Atlases.size() || !Packet.Atlases[Index]) return {};
        if (Imported.empty())
        {
            Imported.resize(Packet.Atlases.size());
            MatchPages(Slot, Packet);
        }
        if (Imported[Index].IsValid()) return Imported[Index];

        const auto& Atlas = *Packet.Atlases[Index];
        const auto Limit = Device.GetCapabilities().MaxTextureDimension2D;
        if (!Atlas.Width || !Atlas.Height || Atlas.Width > Limit || Atlas.Height > Limit
            || Atlas.RGBA.size() % 4 || Atlas.RGBA.size() / 4 != std::uint64_t{Atlas.Width} * Atlas.Height) return {};

        auto* Texture = Slot[Index].get();
        if (!Texture || Texture->Desc.Width != Atlas.Width || Texture->Desc.Height != Atlas.Height)
        {
            Uploads.push_back({Index, std::make_unique<FAtlasTexture>(Device, Atlas)});
            Texture = Uploads.back().Replacement.get();
            if (!Texture->Handle.IsValid()) return {};
        }
        else if (!IsSameObject(Texture->Page, Packet.Atlases[Index]))
        {
            Uploads.push_back({Index, {}});
        }
        return Imported[Index] = Graph.ImportExternalTexture(Texture->Desc.DebugName, Texture->Handle,
            Texture->Desc, ERHITextureState::ShaderRead);
    }
};

} // namespace

struct FUIRenderFeature::FImpl
{
    explicit FImpl(FUIRenderFeatureConfig Settings) : Config(std::move(Settings)) {}

    const FUIRenderFeatureConfig Config;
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

    static FRDGBufferHandle Geometry(FRDGGraphView& Graph, std::span<const std::byte> Bytes,
        ERHIBufferUsage Usage, std::string_view Name)
    {
        // A small change in vertex count can still reuse the same RDG pool entry.
        // The 32-bit element count bounds the next power of two well below UINT64_MAX.
        const auto Capacity = std::bit_ceil(static_cast<std::uint64_t>(Bytes.size()));
        return Graph.CreateTransientBuffer({Capacity, Usage, ERHIMemoryUsage::CpuToGpu, Name}, Bytes);
    }

    bool Record(const FRenderFrameContext& Ctx, const FUIDrawSnapshot& Source)
    {
        auto& Graph = Ctx.Builder;
        const auto& Packet = *Source;
        if (!(Packet.Width > 0 && Packet.Height > 0) || !std::isfinite(Packet.Width)
            || !std::isfinite(Packet.Height) || Packet.Vertices.size() > UINT32_MAX
            || Packet.Indices.size() > UINT32_MAX || Packet.Commands.size() > UINT32_MAX
            || Graph.GetSlot() >= Slots.size()) return false;

        FRDGTextureHandle Target{};
        const bool Load = !Config.bDrawToSwapchain;
        if (Load) Target = Ctx.Blackboard->FindTexture(Config.TargetBlackboardKey);
        FRHIExtent2D Extent{};
        if (Load)
        {
            const auto Published = Graph.GetTextureDesc(Target);
            if (!Published || !IsColor2D(*Published) || !HasFlag(Published->Usage, ERHITextureUsage::ColorAttachment)
                || HasFlag(Published->Usage, ERHITextureUsage::Transient)) return false;
            Extent = {Published->Width, Published->Height};
        }
        else
        {
            Extent = Graph.GetSwapchainExtent();
            if (Graph.GetPresentSource().IsValid()
                || !Device->HasPresentationSurface() || !Device->GetCapabilities().bSupportsDirectSwapchainRender
                || !Extent.Width || !Extent.Height || Graph.GetSwapchainFormat() == ERHIFormat::Unknown) return false;
        }

        const auto Transform = (!Load || Target == Graph.GetPresentSource())
            ? Graph.GetSwapchainTransform() : ERHISurfaceTransform::Identity;
        const FProjection Projection(Packet, Transform);
        FDrawPass Draw{};
        Draw.Projection = {Projection.Width, Projection.Height, Projection.Cos, Projection.Sin};
        FUIRenderStats Stats{};
        FAtlasBindings Textures;
        Draw.Batches.reserve(Packet.Commands.size());
        for (const auto& Cmd : Packet.Commands)
        {
            if (!Cmd.IndexCount) continue;
            if (Cmd.FirstIndex > Packet.Indices.size() || Cmd.IndexCount > Packet.Indices.size() - Cmd.FirstIndex
                || Cmd.IndexCount % 3 || !std::isfinite(Cmd.Left) || !std::isfinite(Cmd.Top)
                || !std::isfinite(Cmd.Right) || !std::isfinite(Cmd.Bottom)) return false;
            const auto Clip = ProjectClip(Cmd, Projection, Extent);
            if (!Clip.Width || !Clip.Height) continue;

            const bool Image = Cmd.Image.IsValid();
            const auto Texture = Image ? ResolveImage(Ctx, Cmd.Image)
                : Textures.Bind(Graph, *Device, Slots[Graph.GetSlot()], Packet, Cmd.AtlasIndex);
            if (!Texture.IsValid() || Texture == Target) return false;
            if (!Draw.Batches.empty())
            {
                auto& Last = Draw.Batches.back();
                if (Last.Image == Texture && Last.Scissor == Clip
                    && Last.FirstIndex + Last.IndexCount == Cmd.FirstIndex)
                {
                    Last.IndexCount += Cmd.IndexCount;
                    continue;
                }
            }
            Draw.Batches.push_back({Texture, Clip, Cmd.FirstIndex, Cmd.IndexCount});
            if (Image) ++Stats.ImageDrawCalls;
        }
        if (Draw.Batches.empty()) return true;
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

        if (!Load) Target = Graph.ImportSwapchainTexture();
        if (!Target.IsValid() || !PreparePipeline(Ctx.Pipelines)) return false;
        Draw.RenderTargets[0] = {Target, Load ? ERHILoadOp::Load : ERHILoadOp::Clear, ERHIStoreOp::Store,
            Config.SwapchainClear};
        Draw.Vertices = Geometry(Graph, std::as_bytes(std::span(Packet.Vertices)), ERHIBufferUsage::Vertex, "UI.Vertices");
        Draw.Indices = Geometry(Graph, std::as_bytes(std::span(Packet.Indices)), ERHIBufferUsage::Index, "UI.Indices");
        if (!Draw.Vertices.IsValid() || !Draw.Indices.IsValid()) return false;

        Stats.PacketRevision = Packet.Revision;
        Stats.TotalVertexCount = static_cast<std::uint32_t>(Packet.Vertices.size());
        Stats.TotalIndexCount = static_cast<std::uint32_t>(Packet.Indices.size());
        Stats.DrawCalls = static_cast<std::uint32_t>(Draw.Batches.size());
        if (!PrepareSlot(Graph, Source, std::move(Textures.Uploads))) return false;
        if (!Graph.AddPass("UI.Render", Pipeline, std::move(Draw), &DrawUI)) return false;

        LastStats = Stats;
        return true;
    }
};

FUIRenderFeature::FUIRenderFeature(FUIRenderFeatureConfig Config)
    : Impl(std::make_unique<FImpl>(std::move(Config))) {}

FUIRenderFeature::~FUIRenderFeature() = default;

bool FUIRenderFeature::RegisterImageTexture(FUITextureHandle Image, std::string_view Key)
{
    if (!Image.IsValid() || Key.empty()) return false;
    Impl->Images.insert_or_assign(ImageKey(Image), std::string(Key));
    return true;
}

void FUIRenderFeature::UnregisterImageTexture(FUITextureHandle Image) noexcept
{
    Impl->Images.erase(ImageKey(Image));
}

FUIRenderStats FUIRenderFeature::GetLastFrameStats() const noexcept { return Impl->LastStats; }

std::int32_t FUIRenderFeature::GetOrder() const noexcept { return Impl->Config.RenderOrder; }

bool FUIRenderFeature::OnAttach(const FRenderContext& Ctx)
{
    if (Impl->Device || !Ctx.RHI || !Ctx.RHI->IsInitialized() || !Ctx.RDG || !Ctx.RDG->GetSlotCount()
        || !Ctx.ShaderCompiler || (!Impl->Config.bDrawToSwapchain && Impl->Config.TargetBlackboardKey.empty()))
        return false;
    try
    {
        std::string Error;
        auto Shader = Ctx.ShaderCompiler->Compile<FUIShader>(Error);
        if (!Shader || Shader.GetProgram().Format != Ctx.RHI->GetCapabilities().ShaderFormat) return false;
        Impl->Slots = std::vector<FSlot>(Ctx.RDG->GetSlotCount());
        Impl->PendingShader = std::move(Shader);
        Impl->Device = Ctx.RHI;
        return true;
    }
    catch (...) { Impl->ResetAttachment(); return false; }
}

void FUIRenderFeature::OnRecord(const FRenderFrameContext& Ctx)
{
    Impl->LastStats = {};
    try
    {
        const auto* Source = Ctx.Blackboard ? Ctx.Blackboard->Find<FUIDrawSnapshot>() : nullptr;
        if (!Source || !*Source || (*Source)->Commands.empty()) return;
        if (!Impl->Device || !Ctx.Builder || !Impl->Record(Ctx, *Source)) Ctx.RequestAbort();
    }
    catch (...) { Ctx.RequestAbort(); }
}

void FUIRenderFeature::OnDetach(const FRenderContext&) noexcept
{
    // The framework has drained CPU and GPU users of all slots.
    Impl->ResetAttachment();
}

void FUIRenderFeature::OnDeviceFault() noexcept
{
    // No safe device access. Leave retirement to device teardown.
    for (auto& Slot : Impl->Slots)
        for (auto& Atlas : Slot)
            if (Atlas) Atlas->Handle = {};
    Impl->ResetAttachment();
}

} // namespace Maho
