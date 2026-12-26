// Copyright (c) 2026 Maho Engine contributors.
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <UIRenderFeature/IUIRenderFeature.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;

// The packet is already a GPU vertex stream. Unpack the color in the vertex
// shader so interpolation operates on straight RGBA, with no CPU expansion.
static_assert(std::is_trivially_copyable_v<FUIDrawVertex> && sizeof(FUIDrawVertex) == 20);
constexpr std::string_view VertexShader = R"(#version 450
layout(location = 0) in vec2 inPos;
layout(location = 1) in vec2 inUV;
layout(location = 2) in uint inColor;
layout(push_constant) uniform PC { vec2 Size; vec2 Rotation; } pc;
layout(location = 0) out vec2 UV;
layout(location = 1) out vec4 Color;
void main()
{
    vec2 ndc = (inPos / pc.Size) * 2.0 - 1.0;
    vec2 rotated = ndc.x * pc.Rotation + ndc.y * vec2(-pc.Rotation.y, pc.Rotation.x);
    gl_Position = vec4(rotated, 0.0, 1.0);
    UV = inUV;
    Color = unpackUnorm4x8(inColor);
}
)";

constexpr std::string_view FragmentShader = R"(#version 450
layout(set = 0, binding = 4) uniform sampler2D Image;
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
        && D.Format != ERHIFormat::Unknown && D.Format != ERHIFormat::D32_SFloat
        && D.Format != ERHIFormat::D24_UNorm_S8_UInt && D.Format != ERHIFormat::R32_UInt
        && D.Format != ERHIFormat::R32G32_UInt;
}

std::uint64_t ImageKey(FUITextureHandle H) noexcept
{
    return (static_cast<std::uint64_t>(H.Generation) << 32) | H.Index;
}

struct FBatch
{
    FRDGTextureHandle Texture;
    FScissor Scissor;
    std::uint32_t FirstIndex, IndexCount;
};

struct FDrawPass
{
    FRDGTextureHandle Target;
    FRHIExtent2D Extent;
    FProjection Projection;
    bool Load;
    FRHIPipelineHandle Pipeline{};
    FRDGBufferHandle Vertices{}, Indices{};
    std::vector<FBatch> Batches;

    bool Declare(IRDGPassBuilder& Pass) const
    {
        constexpr auto Color = ERHITextureState::ColorAttachment;
        if ((Load && !Pass.ReadTexture(Target, Color)) || !Pass.WriteTexture(Target, Color)
            || !Pass.ReadBuffer(Vertices, ERHIBufferState::VertexInput)
            || !Pass.ReadBuffer(Indices, ERHIBufferState::IndexInput)) return false;
        for (const auto& Batch : Batches)
            if (!Pass.ReadTexture(Batch.Texture)) return false;
        return true;
    }

    void operator()(const FRDGPassContext& Pass) const
    {
        FRHIRenderingColorAttachment Color{};
        Color.Texture = Pass.GetRHITexture(Target);
        Color.LoadOp = Load ? ERHILoadOp::Load : ERHILoadOp::Clear;
        Color.StoreOp = ERHIStoreOp::Store;
        Color.ClearValue = {0.05f, 0.06f, 0.08f, 1.0f};
        FRHIRenderingInfo Info{};
        Info.RenderArea = Extent;
        Info.ColorAttachments = std::span(&Color, 1);

        auto& List = Pass.CommandList;
        List.BeginRendering(Info);
        List.SetViewport(0, 0, static_cast<float>(Extent.Width), static_cast<float>(Extent.Height));
        List.BindPipeline(Pipeline);
        List.BindVertexBuffer(0, Pass.GetRHIBuffer(Vertices));
        List.BindIndexBuffer(Pass.GetRHIBuffer(Indices), 0, true);
        List.PushConstants(Pipeline, 0, sizeof(Projection), &Projection);

        FRDGTextureHandle Bound{};
        FScissor Clip{};
        for (const auto& Batch : Batches)
        {
            if (Batch.Texture != Bound)
            {
                Bound = Batch.Texture;
                List.BindSampledTexture(0, Pass.GetRHITexture(Bound), ERHISamplerType::LinearClamp);
            }
            if (Batch.Scissor != Clip)
            {
                Clip = Batch.Scissor;
                List.SetScissor(static_cast<std::int32_t>(Clip.X), static_cast<std::int32_t>(Clip.Y),
                    Clip.Width, Clip.Height);
            }
            List.DrawIndexed(Batch.IndexCount, 1, Batch.FirstIndex);
        }
        List.EndRendering();
    }
};

// Each attachment owns the device lease until after all its slot resources.
// A replacement is provisional until OnSlotReady. Cancellation drops only the
// never-submitted replacement, preserving the old slot even on a resize.
struct FAtlasTexture
{
    IRHI& Device;
    FRHITextureDesc Desc{};
    FRHITextureHandle Handle{};
    std::uint64_t Revision = 0;

    FAtlasTexture(IRHI& Rhi, const FUIDrawAtlas& Atlas) : Device(Rhi)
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

struct FLeasedPacket
{
    TServiceLease<IUIService> Service;
    std::shared_ptr<const FUIDrawPacket> Packet; // destroyed before Service
};

struct FAtlasBindings
{
    std::vector<FRDGTextureHandle> Imported;
    std::vector<FUpload> Uploads;

    FRDGTextureHandle Bind(FRDGGraphView& Graph, IRHI& Device, FSlot& Slot,
        const FUIDrawPacket& Packet, std::uint32_t Index)
    {
        if (Index >= Packet.Atlases.size() || !Packet.Atlases[Index]) return {};
        if (Imported.empty()) Imported.resize(Packet.Atlases.size());
        if (Imported[Index].IsValid()) return Imported[Index];

        const auto& Atlas = *Packet.Atlases[Index];
        const auto Limit = Device.GetCapabilities().MaxTextureDimension2D;
        if (!Atlas.Revision || !Atlas.Width || !Atlas.Height || Atlas.Width > Limit || Atlas.Height > Limit
            || Atlas.RGBA.size() % 4 || Atlas.RGBA.size() / 4 != std::uint64_t{Atlas.Width} * Atlas.Height) return {};

        if (Slot.size() <= Index) Slot.resize(static_cast<std::size_t>(Index) + 1);
        auto* Texture = Slot[Index].get();
        if (!Texture || Texture->Desc.Width != Atlas.Width || Texture->Desc.Height != Atlas.Height)
        {
            Uploads.push_back({Index, std::make_unique<FAtlasTexture>(Device, Atlas)});
            Texture = Uploads.back().Replacement.get();
            if (!Texture->Handle.IsValid()) return {};
        }
        else if (Texture->Revision != Atlas.Revision)
        {
            Uploads.push_back({Index, {}});
        }
        return Imported[Index] = Graph.ImportExternalTexture(Texture->Desc.DebugName, Texture->Handle,
            Texture->Desc, ERHITextureState::ShaderRead);
    }
};

class FUIRenderFeature final : public IUIRenderFeatureProvider, public IRenderFeature
{
public:
    explicit FUIRenderFeature(FServiceRegistry& Registry) : Services(Registry) {}

    void MarkStopping() noexcept { Stopping.store(true, std::memory_order_release); }

    void SetConfig(const FUIRenderFeatureConfig& Value) override
    {
        const std::lock_guard Lock(Mutex);
        Config = Value;
    }
    FUIRenderFeatureConfig GetConfig() const override
    {
        const std::lock_guard Lock(Mutex);
        return Config;
    }
    bool RegisterImageTexture(FUITextureHandle Image, std::string_view Key) override
    {
        if (!Image.IsValid() || Key.empty() || Stopping.load()) return false;
        const std::lock_guard Lock(Mutex);
        Images.insert_or_assign(ImageKey(Image), std::string(Key));
        return true;
    }
    void UnregisterImageTexture(FUITextureHandle Image) noexcept override
    {
        const std::lock_guard Lock(Mutex);
        Images.erase(ImageKey(Image));
    }
    IRenderFeature* GetRenderFeature() noexcept override { return this; }
    FUIRenderStats GetLastFrameStats() const noexcept override
    {
        const std::lock_guard Lock(Mutex);
        return LastStats;
    }

    std::string_view GetName() const noexcept override { return "UIRenderFeature"; }
    std::int32_t GetOrder() const noexcept override
    {
        const std::lock_guard Lock(Mutex);
        return Config.RenderOrder;
    }

    bool OnAttach(const FRenderContext& Ctx) override
    {
        try
        {
            if (Device || Stopping.load() || !Ctx.RDG || !Ctx.RDG->GetSlotCount()) return false;
            auto Rhi = Services.Acquire<IRHI>();
            if (!Rhi || &*Rhi != Ctx.RHI || !Rhi->IsInitialized()
                || Rhi->GetCapabilities().ShaderFormat != ERHIShaderFormat::SpirV) return false;

            auto Compiler = Services.Acquire<IShaderCompiler>();
            if (!Compiler) return false;
            std::string Error;
            if (!Compiler->CompileGlslStageToSpirvWithDiagnostics(VertexShader,
                    EShaderStageType::Vertex, "MahoUI", VertexCode, Error)
                || !Compiler->CompileGlslStageToSpirvWithDiagnostics(FragmentShader,
                    EShaderStageType::Fragment, "MahoUI", FragmentCode, Error))
            {
#if MAHO_WITH_LOGGING
                if (auto Log = Services.Acquire<ILog>())
                    Log->LogRaw(ELogLevel::Error, GetName(), Error);
#endif
                return false;
            }
            Slots = std::vector<FSlot>(Ctx.RDG->GetSlotCount());
            Device = std::move(Rhi);
            return true;
        }
        catch (...) { return false; }
    }

    void OnRecord(const FRenderFrameContext& Ctx) override
    {
        try
        {
            FLeasedPacket Source{Services.Acquire<IUIService>(), {}};
            if (Source.Service) Source.Packet = Source.Service->GetDrawPacket();

            const std::lock_guard Lock(Mutex);
            LastStats = {};
            if (!Source.Service || !Device || Stopping.load() || !Ctx.Builder
                || (Source.Packet && !Source.Packet->Commands.empty() && !Record(Ctx, Source)))
            {
                Ctx.RequestAbort();
            }
        }
        catch (...)
        {
            const std::lock_guard Lock(Mutex);
            LastStats = {};
            Ctx.RequestAbort();
        }
    }

    void OnDetach(const FRenderContext&) noexcept override
    {
        // Framework joins all CPU submissions and waits for the GPU before detach.
        ResetAttachment();
    }

    void OnDeviceFault() noexcept override
    {
        // The faulted device owns final retirement. Disarm the slot destructors
        // before dropping the lease because GPU completion could not be proven.
        for (auto& Slot : Slots)
            for (auto& Atlas : Slot)
                if (Atlas) Atlas->Handle = {};
        ResetAttachment();
    }

private:
    void ResetAttachment() noexcept
    {
        Slots.clear();
        Device.Reset();
        Pipeline = {};
        ValidatedRevision = 0;
        VertexCode.clear();
        FragmentCode.clear();
        const std::lock_guard Lock(Mutex);
        LastStats = {};
    }

    bool SelectPipeline(IRDGPipelineCache& Cache, const FRHITextureDesc& Target)
    {
        if (Pipeline.IsValid() && Format == Target.Format && Samples == Target.SampleCount) return true;

        constexpr std::array Bindings{FRHIVertexBinding{0, sizeof(FUIDrawVertex), false}};
        constexpr std::array Attributes{
            FRHIVertexAttribute{0, 0, ERHIVertexFormat::Float2, offsetof(FUIDrawVertex, X)},
            FRHIVertexAttribute{1, 0, ERHIVertexFormat::Float2, offsetof(FUIDrawVertex, U)},
            FRHIVertexAttribute{2, 0, ERHIVertexFormat::UInt32, offsetof(FUIDrawVertex, Color)},
        };
        FRHIGraphicsPipelineDesc Pso{};
        Pso.VertexShader = FRHIShaderBytecode::FromSpirV(VertexCode);
        Pso.FragmentShader = FRHIShaderBytecode::FromSpirV(FragmentCode);
        Pso.VertexBindings = Bindings;
        Pso.VertexAttributes = Attributes;
        Pso.ColorFormats[0] = Target.Format;
        Pso.SampleCount = Target.SampleCount;
        Pso.DepthFormat = ERHIFormat::Unknown;
        Pso.PushConstantBytes = sizeof(FProjection);
        Pso.SampledTextureBindingCount = 1;
        Pso.ColorBlendModes[0] = ERHIBlendModeType::AlphaBlend;
        Pso.bDepthTest = Pso.bDepthWrite = false;
        Pso.CullMode = ERHICullMode::None;
        Pso.DebugName = "UI.Pipeline";
        Pipeline = Cache.GetOrCreateGraphicsPipeline(Pso);
        Format = Target.Format;
        Samples = Target.SampleCount;
        return Pipeline.IsValid();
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

    bool PrepareSlot(FRDGGraphView& Graph, FLeasedPacket& Source, std::vector<FUpload> Uploads)
    {
        const std::size_t SlotIndex = Graph.GetSlot();
        // No synchronous slot callback on clean reuse. Atlas versions are only
        // committed after a successful upload, independent of later graph failure.
        // An image-only graph need not evict a warm font atlas.
        if (Uploads.empty()) return true;
        return Graph.OnSlotReady([this, SlotIndex, Input = std::move(Source), Changes = std::move(Uploads)]() mutable
        {
            if (Stopping.load()) return false;
            auto& Slot = Slots[SlotIndex];
            const auto& Atlases = Input.Packet->Atlases;
            if (Slot.size() > Atlases.size()) Slot.resize(Atlases.size());
            for (auto& Change : Changes)
            {
                auto& Current = Slot[Change.Index];
                auto& Destination = Change.Replacement ? Change.Replacement : Current;
                const auto& Atlas = *Atlases[Change.Index];
                Destination->Revision = 0;
                if (!Device->UploadTextureBlocking(Destination->Handle, Atlas.RGBA)) return false;
                Destination->Revision = Atlas.Revision;
                if (Change.Replacement) Current = std::move(Change.Replacement);
                const std::lock_guard Lock(Mutex);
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

    bool Record(const FRenderFrameContext& Ctx, FLeasedPacket& Source)
    {
        auto& Graph = Ctx.Builder;
        const auto& Packet = *Source.Packet;
        if (!(Packet.Width > 0 && Packet.Height > 0) || !std::isfinite(Packet.Width)
            || !std::isfinite(Packet.Height) || Packet.Vertices.size() > UINT32_MAX
            || Packet.Indices.size() > UINT32_MAX || Packet.Commands.size() > UINT32_MAX
            || Graph.GetSlot() >= Slots.size()) return false;

        FRDGTextureHandle Target{};
        if (Ctx.Blackboard) Target = Ctx.Blackboard->FindTexture(Config.TargetBlackboardKey);
        const bool Load = Target.IsValid();
        FRHITextureDesc Desc{};
        if (Load)
        {
            const auto Published = Graph.GetTextureDesc(Target);
            if (!Published || !IsColor2D(*Published) || !HasFlag(Published->Usage, ERHITextureUsage::ColorAttachment)
                || HasFlag(Published->Usage, ERHITextureUsage::Transient)) return false;
            Desc = *Published;
        }
        else
        {
            const auto Extent = Graph.GetSwapchainExtent();
            if (!Config.bFallbackToSwapchain || Graph.GetPresentSource().IsValid()
                || !Device->HasPresentationSurface() || !Device->GetCapabilities().bSupportsDirectSwapchainRender
                || !Extent.Width || !Extent.Height || Graph.GetSwapchainFormat() == ERHIFormat::Unknown) return true;
            Desc.Width = Extent.Width;
            Desc.Height = Extent.Height;
            Desc.Format = Graph.GetSwapchainFormat();
        }

        const auto Transform = (!Load || Target == Graph.GetPresentSource())
            ? Graph.GetSwapchainTransform() : ERHISurfaceTransform::Identity;
        FDrawPass Draw{Target, {Desc.Width, Desc.Height}, FProjection(Packet, Transform), Load, {}, {}, {}, {}};
        FUIRenderStats Stats{};
        FAtlasBindings Textures;
        Draw.Batches.reserve(Packet.Commands.size());
        for (const auto& Cmd : Packet.Commands)
        {
            if (!Cmd.IndexCount) continue;
            if (Cmd.FirstIndex > Packet.Indices.size() || Cmd.IndexCount > Packet.Indices.size() - Cmd.FirstIndex
                || Cmd.IndexCount % 3 || !std::isfinite(Cmd.Left) || !std::isfinite(Cmd.Top)
                || !std::isfinite(Cmd.Right) || !std::isfinite(Cmd.Bottom)) return false;
            const auto Clip = ProjectClip(Cmd, Draw.Projection, Draw.Extent);
            if (!Clip.Width || !Clip.Height) continue;

            const bool Image = Cmd.Image.IsValid();
            const auto Texture = Image ? ResolveImage(Ctx, Cmd.Image)
                : Textures.Bind(Graph, *Device, Slots[Graph.GetSlot()], Packet, Cmd.AtlasIndex);
            if (!Texture.IsValid() || Texture == Target) return false;
            if (!Draw.Batches.empty())
            {
                auto& Last = Draw.Batches.back();
                if (Last.Texture == Texture && Last.Scissor == Clip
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
        if (!Packet.Revision || ValidatedRevision != Packet.Revision)
        {
            if (std::any_of(Packet.Indices.begin(), Packet.Indices.end(),
                    [&](std::uint32_t I) { return I >= Packet.Vertices.size(); })
                || std::any_of(Packet.Vertices.begin(), Packet.Vertices.end(), [](const FUIDrawVertex& V)
                {
                    return !std::isfinite(V.X) || !std::isfinite(V.Y)
                        || !std::isfinite(V.U) || !std::isfinite(V.V);
                })) return false;
            ValidatedRevision = Packet.Revision;
        }

        if (!Load) Draw.Target = Graph.ImportSwapchainTexture();
        if (!Draw.Target.IsValid() || !SelectPipeline(Ctx.Pipelines, Desc)) return false;
        Draw.Pipeline = Pipeline;
        Draw.Vertices = Geometry(Graph, std::as_bytes(std::span(Packet.Vertices)), ERHIBufferUsage::Vertex, "UI.Vertices");
        Draw.Indices = Geometry(Graph, std::as_bytes(std::span(Packet.Indices)), ERHIBufferUsage::Index, "UI.Indices");
        if (!Draw.Vertices.IsValid() || !Draw.Indices.IsValid()) return false;

        Stats.PacketRevision = Packet.Revision;
        Stats.ViewsRendered = Packet.Views;
        Stats.WidgetsVisited = Packet.Widgets;
        Stats.TotalVertexCount = static_cast<std::uint32_t>(Packet.Vertices.size());
        Stats.TotalIndexCount = static_cast<std::uint32_t>(Packet.Indices.size());
        Stats.DrawCalls = static_cast<std::uint32_t>(Draw.Batches.size());
        if (!PrepareSlot(Graph, Source, std::move(Textures.Uploads))) return false;
        if (!Graph.AddPass("UI.Render", [Pass = std::move(Draw)](IRDGPassBuilder& Builder) mutable -> FRDGExecuteFn
        {
            if (!Pass.Declare(Builder)) return {};
            return std::move(Pass);
        })) return false;

        LastStats = Stats;
        return true;
    }

    FServiceRegistry& Services;
    std::atomic<bool> Stopping{false};

    mutable std::mutex Mutex;
    FUIRenderFeatureConfig Config{};
    std::unordered_map<std::uint64_t, std::string> Images;
    FUIRenderStats LastStats{};

    TServiceLease<IRHI> Device;
    std::vector<FSlot> Slots;
    std::uint64_t ValidatedRevision = 0;
    std::vector<std::uint32_t> VertexCode, FragmentCode;
    FRHIPipelineHandle Pipeline{};
    ERHIFormat Format = ERHIFormat::Unknown;
    ERHISampleCount Samples = ERHISampleCount::Count1;
};

class FUIRenderFeatureModule final : public IModule
{
public:
    bool Startup(FModuleContext& Context) override
    {
        Service = std::make_unique<FUIRenderFeature>(Context.Services);
        return Context.Services.Register<IUIRenderFeatureProvider>(Service.get());
    }
    void RequestStop(FModuleContext&) noexcept override
    {
        if (Service) Service->MarkStopping();
    }
    void Shutdown(FModuleContext& Context) override
    {
        Context.Services.Unregister<IUIRenderFeatureProvider>(Service.get());
        Service.reset();
    }

private:
    std::unique_ptr<FUIRenderFeature> Service;
};

constexpr const char* Dependencies[] = {"UI", "RHI", "RDG", "ShaderCompiler", nullptr};
} // namespace

MAHO_IMPLEMENT_MODULE(FUIRenderFeatureModule, "UIRenderFeature", Dependencies)
