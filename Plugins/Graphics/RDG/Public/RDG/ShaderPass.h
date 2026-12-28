// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RDG/IRDG.h>
#include <algorithm>
#include <bit>
#include <stdexcept>

namespace Maho
{
namespace ShaderDetail
{
struct FResolvedTargets
{
    FRHIRenderTargetLayout Layout{};
    FRHIExtent2D Extent{};
};

// Resolve only logical descriptors. The same function handles typed shader
// passes, material passes and layout queries. No driver or pipeline cache calls.
inline std::optional<FResolvedTargets> ResolveTargets(const Detail::IRDGRecording& Graph,
    const FRDGRenderTargetBindingSlots& Slots) noexcept
{
    FResolvedTargets Result;
    auto& Layout = Result.Layout;
    struct FView
    {
        FRDGTextureHandle Texture;
        std::uint32_t Mip, Layer;
        bool operator==(const FView&) const = default;
    };
    std::array<FView, 2 * KMaxRHIColorAttachments + 1> Seen;
    std::size_t Used = 0;
    const auto Inspect = [&](FView View, ERHITextureUsage Usage, bool Resolve = false)
        -> std::optional<ERHIFormat>
    {
        for (std::size_t I = 0; I < Used; ++I) if (Seen[I] == View) return {};
        Seen[Used++] = View;
        const auto D = Graph.GetTextureDesc(View.Texture);
        if (!D || D->Depth != 1 || !D->Width || !D->Height || !D->ArrayLayers
            || !D->HasValidUsage() || !HasFlag(D->Usage, Usage) || View.Mip >= D->MipLevels
            || D->MipLevels > static_cast<unsigned>(std::bit_width((std::max)(D->Width, D->Height)))
            || (D->SampleCount != ERHISampleCount::Count1 && D->MipLevels != 1)) return {};
        switch (D->Dimension)
        {
        case ERHITextureDimension::Texture2D:
            if (View.Layer || D->ArrayLayers != 1) return {};
            break;
        case ERHITextureDimension::Texture2DArray:
            if (View.Layer >= D->ArrayLayers) return {};
            break;
        case ERHITextureDimension::TextureCube:
            if (View.Layer >= 6 || (D->ArrayLayers != 1 && D->ArrayLayers != 6)
                || D->Width != D->Height || D->SampleCount != ERHISampleCount::Count1) return {};
            break;
        default: return {};
        }
        const FRHIExtent2D Size{(std::max)(1u, D->Width >> View.Mip), (std::max)(1u, D->Height >> View.Mip)};
        if (!Result.Extent.Width)
        {
            Result.Extent = Size;
            Layout.SampleCount = D->SampleCount;
        }
        if (Size.Width != Result.Extent.Width || Size.Height != Result.Extent.Height
            || D->SampleCount != (Resolve ? ERHISampleCount::Count1 : Layout.SampleCount)) return {};
        return D->Format;
    };

    for (std::uint32_t I = 0; I < Slots.Colors.size(); ++I)
    {
        const auto& C = Slots[I];
        if (!C.Texture.IsValid())
        {
            if (C.Texture.Index || C.ResolveTexture != FRDGTextureHandle{} || C.MipLevel || C.ArrayLayer
                || C.ResolveMipLevel || C.ResolveArrayLayer || C.Load != ERHILoadOp::Load
                || C.Store != ERHIStoreOp::Store) return {};
            continue;
        }
        if (Layout.ColorAttachmentCount != I || C.Load > ERHILoadOp::DontCare
            || C.Store > ERHIStoreOp::DontCare) return {};
        const auto Format = Inspect({C.Texture, C.MipLevel, C.ArrayLayer}, ERHITextureUsage::ColorAttachment);
        if (!Format || (C.Load == ERHILoadOp::Clear && !IsValidColorClear(*Format, C.Clear))) return {};
        Layout.ColorFormats[Layout.ColorAttachmentCount++] = *Format;
        if (C.ResolveTexture.IsValid())
        {
            if (Layout.SampleCount == ERHISampleCount::Count1
                || Inspect({C.ResolveTexture, C.ResolveMipLevel, C.ResolveArrayLayer},
                    ERHITextureUsage::ColorAttachment, true) != Format) return {};
        }
        else if (C.ResolveTexture.Index || C.ResolveMipLevel || C.ResolveArrayLayer) return {};
    }
    const auto& D = Slots.DepthStencil;
    if (D.Texture.IsValid())
    {
        const auto Format = Inspect({D.Texture, D.MipLevel, D.ArrayLayer}, ERHITextureUsage::DepthStencilAttachment);
        if (!Format || *Format == ERHIFormat::Unknown
            || D.Load > ERHILoadOp::DontCare || D.Store > ERHIStoreOp::DontCare
            || D.StencilLoad > ERHILoadOp::DontCare || D.StencilStore > ERHIStoreOp::DontCare
            || (D.Load == ERHILoadOp::Clear && !(D.Clear >= 0 && D.Clear <= 1))
            || (D.ReadOnly && (D.Load == ERHILoadOp::Clear || D.StencilLoad == ERHILoadOp::Clear))
            || (*Format != ERHIFormat::D24_UNorm_S8_UInt && (D.StencilLoad != ERHILoadOp::DontCare
                || D.StencilStore != ERHIStoreOp::DontCare))) return {};
        Layout.DepthFormat = *Format;
    }
    else if (D.Texture.Index || D.ReadOnly || D.MipLevel || D.ArrayLayer || D.Load != ERHILoadOp::Load
        || D.Store != ERHIStoreOp::Store || D.StencilLoad != ERHILoadOp::DontCare
        || D.StencilStore != ERHIStoreOp::DontCare) return {};
    if (!Layout.IsValid()) return {};
    return Result;
}

inline bool DeclareTargets(IRDGPassBuilder& Pass, const FRDGRenderTargetBindingSlots& Slots,
    const FResolvedTargets& Targets)
{
    using T = ERHITextureState;
    // Dependencies are tracked for the whole texture. Declare loads before
    // writes even when multiple views refer to distinct layers of one image.
    const auto Colors = std::span(Slots.Colors).first(Targets.Layout.ColorAttachmentCount);
    for (const auto& C : Colors)
        if (C.Load == ERHILoadOp::Load && !Pass.ReadTexture(C.Texture, T::ColorAttachment)) return false;
    for (const auto& C : Colors)
    {
        if (!Pass.WriteTexture(C.Texture, T::ColorAttachment)
            || (C.ResolveTexture.IsValid() && !Pass.WriteTexture(C.ResolveTexture, T::ColorAttachment))) return false;
    }
    const auto& D = Slots.DepthStencil;
    if (!D.Texture.IsValid()) return true;
    if (D.ReadOnly) return Pass.ReadTexture(D.Texture, T::DepthReadOnly);
    return ((D.Load != ERHILoadOp::Load && D.StencilLoad != ERHILoadOp::Load)
        || Pass.ReadTexture(D.Texture, T::DepthStencilAttachment))
        && Pass.WriteTexture(D.Texture, T::DepthStencilAttachment);
}

inline void BeginTargets(const FRDGPassContext& Context, const FRDGRenderTargetBindingSlots& Slots,
    FRHIExtent2D Extent, std::uint32_t Count)
{
    std::array<FRHIRenderingColorAttachment, KMaxRHIColorAttachments> Colors{};
    for (std::uint32_t I = 0; I < Count; ++I)
    {
        const auto& C = Slots[I];
        Colors[I] = {Context.GetRHITexture(C.Texture), C.Load, C.Store, C.Clear, C.MipLevel, C.ArrayLayer,
            C.ResolveTexture.IsValid() ? Context.GetRHITexture(C.ResolveTexture) : FRHITextureHandle{},
            C.ResolveMipLevel, C.ResolveArrayLayer};
    }
    FRHIRenderingDepthAttachment Depth{};
    const auto& D = Slots.DepthStencil;
    if (D.Texture.IsValid())
        Depth = {Context.GetRHITexture(D.Texture), D.Load, D.Store, D.Clear, D.StencilLoad,
            D.StencilStore, D.ClearStencil, D.MipLevel, D.ArrayLayer, D.ReadOnly};
    Context.CommandList.BeginRendering({Extent, std::span(Colors).first(Count), D.Texture.IsValid() ? &Depth : nullptr});
}

// Preparation copies all caller-owned views. The graph driver alone accesses
// the variants, after culling. Alternating output formats then need neither
// bytecode hashing nor a global lock. The service owns each physical pipeline.
// Concurrent declarations read only the immutable vertex and depth requirements.
class FPreparedRaster final
{
    std::vector<std::uint32_t> Vertex, Fragment;
    std::vector<FRHIVertexBinding> Inputs;
    std::vector<FRHIVertexAttribute> Attributes;
    std::string Name;
    FRHIGraphicsPipelineDesc Desc;
    std::vector<std::pair<FRHIRenderTargetLayout, FRHIPipelineHandle>> Variants;

public:
    const std::uint64_t VertexSlots;
    const bool WritesDepth;

    FPreparedRaster(const FShaderProgram& Program,
        const FRHIGraphicsPipelineState& State, std::uint64_t Slots)
        : Vertex(Program.Vertex), Fragment(Program.Fragment),
          Inputs(State.VertexBindings.begin(), State.VertexBindings.end()),
          Attributes(State.VertexAttributes.begin(), State.VertexAttributes.end()), Name(State.DebugName),
          VertexSlots(Slots), WritesDepth(State.WritesDepthStencil())
    {
        static_cast<FRHIGraphicsPipelineState&>(Desc) = State;
        Desc.VertexShader = {Program.Format, std::as_bytes(std::span(Vertex))};
        Desc.FragmentShader = {Program.Format, std::as_bytes(std::span(Fragment))};
        Desc.VertexBindings = Inputs;
        Desc.VertexAttributes = Attributes;
        Desc.DebugName = Name;
        Desc.Layout = Program.Layout;
    }
    FPreparedRaster(const FPreparedRaster&) = delete;
    FPreparedRaster& operator=(const FPreparedRaster&) = delete;

    [[nodiscard]] FRHIPipelineHandle Resolve(IRDGPipelineCache& Cache, const FRHIRenderTargetLayout& Layout)
    {
        for (const auto& [Key, Handle] : Variants)
            if (Key == Layout) return Handle;
        // Publish only after success, including when an implementation throws.
        auto Request = Desc;
        Request.Targets = Layout;
        auto Created = Cache.GetOrCreateGraphicsPipeline(Request);
        if (Created.IsValid()) Variants.emplace_back(Layout, Created);
        return Created;
    }
};

// A compiled program starts at zero and may drop unused resources. A
// read-only parameter group keeps every binding, starting after the pass
// fields in each category. Both use the same packing and device limits.
inline bool ValidateBindings(std::span<const FShaderField> FieldsToBind,
    std::span<const FShaderBinding> Bindings, const FShaderProgram* Program = nullptr)
{
    if (Bindings.size() != FieldsToBind.size()) return false;
    FShaderLayout Expected{};
    Expected.bUseBindless = Program && Program->Layout.bUseBindless;
    for (std::size_t I = 0; I < FieldsToBind.size(); ++I)
    {
        const auto& Field = FieldsToBind[I];
        const auto& B = Bindings[I];
        if (!B.Active)
        {
            if (!Program || GetShaderValueLayout(Field.Kind).Size) return false;
            continue;
        }
        const auto Accept = [&](std::uint32_t& Next, std::uint32_t Limit)
        {
            if (B.Slot >= Limit || ((Program || Next) && B.Slot != Next)) return false;
            Next = B.Slot + 1;
            return true;
        };
        using K = EShaderField;
        switch (Field.Kind)
        {
        case K::SampledTexture:
        case K::SampledUIntTexture:
            if (!Field.HasValidTextureDimension() || !Field.HasValidSampler()
                || !Accept(Expected.SampledTextureBindingCount, KMaxSampledTextureBindings)) return false;
            break;
        case K::ReadTexture:
        case K::WriteTexture:
        case K::ReadWriteTexture:
            if (!Program || Program->Compute.empty() || !Field.HasValidTextureDimension()
                || !Accept(Expected.StorageImageBindingCount, KMaxStorageImageBindings)) return false;
            break;
        case K::UniformBuffer:
            if (!Field.UniformVectors || Field.UniformVectors > UINT32_MAX / 16
                || !Accept(Expected.UniformBindingCount, KMaxUniformBindings)) return false;
            break;
        case K::ReadBufferU64:
        case K::WriteBufferU64:
        case K::ReadWriteBufferU64:
        case K::ReadBuffer:
        case K::WriteBuffer:
        case K::ReadWriteBuffer:
            if ((!Program && Field.Kind != K::ReadBuffer && Field.Kind != K::ReadBufferU64)
                || !Accept(Expected.StorageBufferBindingCount, KMaxStorageBufferBindings)) return false;
            break;
        default:
        {
            const auto [Alignment, Size] = GetShaderValueLayout(Field.Kind);
            const auto End = Expected.PushConstantBytes;
            if (!Alignment || B.Offset < End || ((Program || End) && B.Offset - End >= Alignment)
                || B.Offset % Alignment || B.Offset > UINT32_MAX - Size) return false;
            Expected.PushConstantBytes = B.Offset + Size;
            break;
        }
        }
    }
    return !Program || Expected == Program->Layout;
}

inline bool ValidateBindings(std::span<const FShaderField> Declarations, const FShaderProgram& Program)
{
    return ValidateBindings(Declarations, Program.Bindings, &Program);
}
} // namespace ShaderDetail

/// A prepared shader belongs to one service lifetime. Raster shaders specialize
/// against each live pass's attachment layout during graph compilation.
template<class S, bool Compute>
class TShaderPipeline
{
    friend class IRDGPipelineCache;
    friend class FRDGGraphView;
    std::conditional_t<Compute, FRHIComputePipelineHandle, std::shared_ptr<ShaderDetail::FPreparedRaster>> Prepared{};
    const void* Owner = nullptr;
    std::uint64_t Generation = 0;
    bool UsesBindless = false;
    std::array<FShaderBinding, GetShaderFields<typename S::FParameters>().size()> Bindings{};
public:
    [[nodiscard]] bool IsValid() const noexcept
    {
        if constexpr (Compute) return Prepared.IsValid();
        else return static_cast<bool>(Prepared);
    }
};

template<class S>
TComputePipeline<S> IRDGPipelineCache::GetOrCreateComputePipeline(const TCompiledShader<S>& Shader)
{
    static_assert(S::GroupSize.X && S::GroupSize.Y && S::GroupSize.Z);
    TComputePipeline<S> Pipeline;
    const auto& Program = Shader.GetProgram();
    if (!Shader || !ShaderDetail::ValidateBindings(GetShaderFields<typename S::FParameters>(), Program)) return {};
    FRHIComputePipelineDesc Desc{};
    Desc.ComputeShader = {Program.Format, std::as_bytes(std::span(Program.Compute))};
    Desc.Layout = Program.Layout;
    Pipeline.Prepared = GetOrCreateComputePipeline(Desc);
    Pipeline.Owner = this;
    Pipeline.Generation = PipelineGeneration;
    Pipeline.UsesBindless = Program.Layout.bUseBindless;
    std::copy(Program.Bindings.begin(), Program.Bindings.end(), Pipeline.Bindings.begin());
    return Pipeline;
}

template<class S, class State>
    requires std::is_same_v<State, FRHIGraphicsPipelineState>
TGraphicsPipeline<S> IRDGPipelineCache::PrepareGraphicsPipeline(const TCompiledShader<S>& Shader,
    const State& Raster)
{
    static_assert(!requires { S::GroupSize; });
    TGraphicsPipeline<S> Pipeline;
    const auto& Program = Shader.GetProgram();
    if (!Shader || !ShaderDetail::ValidateBindings(GetShaderFields<typename S::FParameters>(), Program)) return {};
    std::uint64_t Slots = 0;
    for (const auto& Attribute : Raster.VertexAttributes)
    {
        if (Attribute.Binding >= KMaxVertexBindings) return {};
        Slots |= std::uint64_t{1} << Attribute.Binding;
    }
    Pipeline.Prepared = std::make_shared<ShaderDetail::FPreparedRaster>(Program, Raster, Slots);
    Pipeline.Owner = this;
    Pipeline.Generation = PipelineGeneration;
    Pipeline.UsesBindless = Program.Layout.bUseBindless;
    std::copy(Program.Bindings.begin(), Program.Bindings.end(), Pipeline.Bindings.begin());
    return Pipeline;
}

namespace ShaderDetail
{
// Walk exactly the same typed fields for graph admission and recording.
// A repeated draw group occupies one set of slots, independent of draw count.
template<class P, class Visitor>
bool Walk(const P& Parameters, std::size_t& Index, Visitor& V)
{
    bool Ok = true;
    VisitMembers<P>([&](auto M)
    {
        if (!Ok) return;
        using F = decltype(M);
        const auto& Value = Parameters.*F::Member;
        if constexpr (F::Role == ERole::Include) Ok = Walk(Value, Index, V);
        else if constexpr (F::Role == ERole::Shared)
            Ok = Value && V.Owns(Value) && Walk(*Value, Index, V);
        else if constexpr (F::Role == ERole::Draws)
        {
            using Draw = typename std::remove_cvref_t<decltype(Value)>::value_type;
            Ok = V.Draws(Value, Index);
            Index += Fields<Draw>.size();
        }
        else if constexpr (F::Role == ERole::Shader)
            Ok = V.Parameter(Value, M.Info, Index++);
        else Ok = V.Fixed(M, Value);
    });
    return Ok;
}

struct FSetup
{
    Detail::IRDGRecording& Graph;
    IRDGPassBuilder& Pass;
    std::span<const FShaderBinding> Bindings;
    const FPreparedRaster* Raster = nullptr;
    FResolvedTargets Targets{};
    std::uint64_t VertexMask = 0;
    bool HasTargets = false, HasDraws = false, InsideDraw = false, HasIndex = false;
    struct FImageBinding
    {
        FRDGStorageImage View;
        bool Write;
    };
    std::array<FImageBinding, KMaxStorageImageBindings> Images{};
    std::size_t ImageCount = 0;
    bool InputsOnly = false;
    bool HasTextureReads = false;
    std::span<const FRHIVertexBinding> InputStreams{};
    bool Owns(const void* Ptr) const noexcept { return Graph.OwnsObject(Ptr); }

    template<class D>
    bool Draws(const std::vector<D>& Items, std::size_t Base)
    {
        if (!Raster || HasDraws) return false;
        HasDraws = InsideDraw = true;
        for (const auto& Draw : Items)
        {
            auto Index = Base;
            if (!Walk(Draw, Index, *this)) return false;
        }
        InsideDraw = false;
        return true;
    }

    static bool Matches(const FRHITextureDesc& Desc, const FShaderField& Field)
    {
        if (Desc.Dimension == ERHITextureDimension::TextureCube)
            return Desc.Dimension == Field.Dimension && Field.Kind == EShaderField::SampledTexture
                && (Desc.ArrayLayers == 1 || Desc.ArrayLayers == 6) && Desc.Width == Desc.Height
                && Desc.Depth == 1 && Desc.SampleCount == ERHISampleCount::Count1;
        return Desc.Dimension == Field.Dimension && Desc.ArrayLayers == 1
            && Desc.SampleCount == ERHISampleCount::Count1
            && (Desc.Dimension == ERHITextureDimension::Texture3D ? Desc.Depth > 0 : Desc.Depth == 1);
    }

    bool Parameter(FRDGTextureHandle Texture, FShaderField Field, std::size_t Index)
    {
        if (!Bindings[Index].Active) return true;
        const auto Desc = Graph.GetTextureDesc(Texture);
        return Desc && Matches(*Desc, Field)
            && IsIntegerColorFormat(Desc->Format) == (Field.Kind == EShaderField::SampledUIntTexture)
            && Pass.ReadTexture(Texture);
    }

    bool Parameter(FRDGStorageImage View, FShaderField Field, std::size_t Index)
    {
        if (!Bindings[Index].Active) return true;
        const auto Desc = Graph.GetTextureDesc(View.Texture);
        if (!Desc || !Matches(*Desc, Field) || Desc->Format != Field.Format
            || View.MipLevel >= Desc->MipLevels || ImageCount == Images.size()) return false;
        // Multiple descriptors may name disjoint mips. A writable mip must
        // have a single binding (use ReadWriteTexture for in-place updates).
        const bool Write = Field.Kind != EShaderField::ReadTexture;
        for (std::size_t I = 0; I < ImageCount; ++I)
            if (Images[I].View == View && (Images[I].Write || Write)) return false;
        Images[ImageCount++] = {View, Write};
        return Field.Kind == EShaderField::WriteTexture
            || Pass.ReadTexture(View.Texture, ERHITextureState::StorageWrite);
    }

    bool Parameter(FRDGBufferHandle Buffer, FShaderField Field, std::size_t Index)
    {
        if (!Bindings[Index].Active) return true;
        using B = ERHIBufferState;
        if (Field.Kind == EShaderField::UniformBuffer)
            return Graph.GetBufferSize(Buffer) >= 16u * Field.UniformVectors && Pass.ReadBuffer(Buffer, B::UniformRead);
        using K = EShaderField;
        const bool Wide = Field.Kind == K::ReadBufferU64 || Field.Kind == K::WriteBufferU64
            || Field.Kind == K::ReadWriteBufferU64;
        const auto Bytes = Graph.GetBufferSize(Buffer);
        if (Wide ? (Bytes < 8 || Bytes % 8) : Bytes < 4) return false;
        if (Field.Kind == K::ReadBuffer || Field.Kind == K::ReadBufferU64) return Pass.ReadBuffer(Buffer);
        const bool ReadWrite = Field.Kind == K::ReadWriteBuffer || Field.Kind == K::ReadWriteBufferU64;
        return (!ReadWrite || Pass.ReadBuffer(Buffer, B::StorageReadWrite))
            && Pass.WriteBuffer(Buffer, B::StorageReadWrite);
    }

    template<class T> bool Parameter(const T&, FShaderField, std::size_t) { return true; }

    template<class M, class T>
    bool Fixed(M, const T& Item)
    {
        if (InsideDraw) return false;
        if constexpr (M::Role == ERole::TextureReads)
        {
            HasTextureReads = true;
            for (const auto& Texture : Item) if (!Pass.ReadTexture(Texture)) return false;
            return true;
        }
        else if constexpr (M::Role == ERole::Indirect)
            return Pass.ReadBuffer(Item, ERHIBufferState::IndirectRead);
        else if (!Raster && !InputsOnly) return false;
        else if constexpr (M::Role == ERole::Targets)
        {
            if (!Raster || HasTargets || (Item.DepthStencil.ReadOnly && Raster->WritesDepth)) return false;
            const auto Resolved = ResolveTargets(Graph, Item);
            if (!Resolved || !DeclareTargets(Pass, Item, *Resolved)) return false;
            HasTargets = true;
            Targets = *Resolved;
            return true;
        }
        else if constexpr (M::Role == ERole::Vertex)
        {
            static_assert(M::Index < 64);
            constexpr auto Mask = std::uint64_t{1} << M::Index;
            if (VertexMask & Mask) return false;
            if (InputsOnly)
            {
                const auto It = std::ranges::find(InputStreams, M::Index, &FRHIVertexBinding::Binding);
                if (It == InputStreams.end() || !It->Stride || Graph.GetBufferSize(Item) < It->Stride) return false;
            }
            VertexMask |= Mask;
            return Pass.ReadBuffer(Item, ERHIBufferState::VertexInput);
        }
        else if constexpr (M::Role == ERole::Index)
            return !std::exchange(HasIndex, true) && (!InputsOnly || Graph.GetBufferSize(Item) >= (M::Index ? 2u : 4u))
                && Pass.ReadBuffer(Item, ERHIBufferState::IndexInput);
        else return false;
    }

    [[nodiscard]] bool Complete() const
    {
        // Reads precede writes regardless of the order of the fields.
        for (std::size_t I = 0; I < ImageCount; ++I)
            if (Images[I].Write && !Pass.WriteTexture(Images[I].View.Texture, ERHITextureState::StorageWrite))
                return false;
        if (InputsOnly) return static_cast<std::size_t>(std::popcount(VertexMask)) == InputStreams.size();
        return !Raster || (HasTargets && (VertexMask & Raster->VertexSlots) == Raster->VertexSlots);
    }
};

struct FRecording
{
    const FRDGPassContext& Context;
    std::span<const FShaderBinding> Bindings;
    const FRDGRenderTargetBindingSlots* Targets = nullptr;
    std::array<FRDGTextureHandle, KMaxSampledTextureBindings> BoundTextures{};
    const void* DrawList = nullptr;
    std::size_t DrawStart = 0;
    void (*Bind)(FRecording&, const void*, std::size_t) = nullptr;
    bool DrawBound = false;

    // Ownership and state were checked before freezing the pass.
    bool Owns(const void*) const noexcept { return true; }

    template<class D>
    bool Draws(const std::vector<D>& Items, std::size_t Base)
    {
        DrawStart = Base;
        DrawList = &Items;
        Bind = [](FRecording& Self, const void* Address, std::size_t Stride)
        {
            const auto& List = *static_cast<const std::vector<D>*>(Self.DrawList);
            const auto Bytes = reinterpret_cast<std::uintptr_t>(Address) - reinterpret_cast<std::uintptr_t>(List.data());
            const auto Index = Bytes / sizeof(D);
            if (Stride != sizeof(D) || Index >= List.size() || &List[Index] != Address)
                throw std::invalid_argument("Draw parameters do not belong to this pass");
            auto Cursor = Self.DrawStart;
            if (!Walk(List[Index], Cursor, Self)) throw std::invalid_argument("Invalid draw parameters");
            Self.DrawBound = true;
        };
        return true;
    }

    template<class T> bool Parameter(const T& Value, FShaderField Field, std::size_t Index)
    {
        const auto& Binding = Bindings[Index];
        if (!Binding.Active) return true;
        auto& Commands = Context.CommandList;
        if constexpr (std::is_same_v<T, FRDGTextureHandle>)
        {
            auto& Previous = BoundTextures[Binding.Slot];
            if (Previous != Value)
            {
                Commands.BindSampledTexture(Binding.Slot, Context.GetRHITexture(Value), Field.Sampler);
                Previous = Value;
            }
        }
        else if constexpr (std::is_same_v<T, FRDGStorageImage>)
            Commands.BindStorageTexture(Binding.Slot, Context.GetRHITexture(Value.Texture), Value.MipLevel);
        else if constexpr (std::is_same_v<T, FRDGBufferHandle>)
        {
            if (Field.Kind == EShaderField::UniformBuffer)
                Commands.BindUniformBuffer(Binding.Slot, Context.GetRHIBuffer(Value), 0, 16u * Field.UniformVectors);
            else Commands.BindStorageBuffer(Binding.Slot, Context.GetRHIBuffer(Value));
        }
        else
        {
            static_assert(std::is_trivially_copyable_v<T>);
            Commands.PushConstants(Binding.Offset, std::as_bytes(std::span(&Value, 1)));
        }
        return true;
    }

    template<class M, class T>
    bool Fixed(M, const T& Item)
    {
        if constexpr (M::Role == ERole::Targets)
            Targets = &Item;
        else if constexpr (M::Role == ERole::Vertex)
            Context.CommandList.BindVertexBuffer(M::Index, Context.GetRHIBuffer(Item, ERHIBufferState::VertexInput));
        else if constexpr (M::Role == ERole::Index)
            Context.CommandList.BindIndexBuffer(Context.GetRHIBuffer(Item, ERHIBufferState::IndexInput), 0, M::Index == 0);
        return true;
    }
};

template<class F, class C, class P>
void Invoke(const F& Callback, C& Cmd, const P& Params)
{
    if constexpr (std::is_invocable_v<const F&, C&, const P&>)
    {
        static_assert(std::is_void_v<std::invoke_result_t<const F&, C&, const P&>>);
        std::invoke(Callback, Cmd, Params);
    }
    else
    {
        static_assert(std::is_void_v<std::invoke_result_t<const F&, C&>>);
        std::invoke(Callback, Cmd);
    }
}
} // namespace ShaderDetail

// Reuses the normal typed setup and recording visitors. No pipeline, service
// pointer or user-supplied binding span survives preparation.
template<class P>
class TRDGPassInputs final
{
    friend class FRDGGraphView;
    std::uint64_t GraphId;
    P Frozen;
    std::array<FShaderBinding, ShaderDetail::Fields<P>.size()> Map{};

    TRDGPassInputs(std::uint64_t Id, P&& Values, std::span<const FShaderBinding> Bindings)
        : GraphId(Id), Frozen(std::move(Values))
    {
        std::copy(Bindings.begin(), Bindings.end(), Map.begin());
    }
public:
    void Bind(const FRDGPassContext& Context) const
    {
        if (Context.GraphId != GraphId) throw std::invalid_argument("Foreign graph inputs");
        ShaderDetail::FRecording Visitor{Context, Map};
        std::size_t Index = 0;
        if (!ShaderDetail::Walk(Frozen, Index, Visitor)) throw std::invalid_argument("Invalid pass inputs");
    }
};

template<class P>
std::optional<TRDGPassInputs<P>> FRDGGraphView::PrepareInputs(
    IRDGPassBuilder& Pass, P Parameters, std::span<const FShaderBinding> Bindings,
    std::span<const FRHIVertexBinding> Streams)
{
    if (!IsValid() || HasBuildError() || Pass.HasError()
        || !ShaderDetail::ValidateBindings(ShaderDetail::Fields<P>, Bindings)) return {};
    ShaderDetail::FSetup Visitor{*Recording, Pass, Bindings};
    Visitor.InputsOnly = true;
    Visitor.InputStreams = Streams;
    std::size_t Index = 0;
    if (!ShaderDetail::Walk(Parameters, Index, Visitor) || !Visitor.Complete() || Pass.HasError()) return {};
    return TRDGPassInputs<P>(GetGraphId(), std::move(Parameters), Bindings);
}

/// Typed callbacks receive only the operations relevant to their pass.
/// Exactly one dispatch per compute pass. Thread extents round up. The shader guards the final partial workgroup.
class FComputePassContext final
{
    friend class FRDGGraphView;
    const FRDGPassContext& Context;
    FShaderGroupSize Group;
    bool Dispatched = false;
    void BeginDispatch()
    {
        if (std::exchange(Dispatched, true))
            throw std::invalid_argument("Dependent dispatches require separate compute passes");
    }
    FComputePassContext(const FRDGPassContext& C, FShaderGroupSize G) : Context(C), Group(G) {}
public:
    FComputePassContext(const FComputePassContext&) = delete;
    void DispatchThreads(std::uint32_t X, std::uint32_t Y = 1, std::uint32_t Z = 1)
    {
        if (!X || !Y || !Z) throw std::invalid_argument("Empty dispatch extent");
        BeginDispatch();
        Context.CommandList.Dispatch((X-1)/Group.X + 1, (Y-1)/Group.Y + 1, (Z-1)/Group.Z + 1);
    }
    void DispatchIndirect(FRDGBufferHandle Args, std::uint64_t Offset = 0)
    {
        BeginDispatch();
        Context.CommandList.DispatchIndirect(Context.GetRHIBuffer(Args, ERHIBufferState::IndirectRead), Offset);
    }
};

[[nodiscard]] inline auto Dispatch2D(FRHIExtent2D Extent)
{
    return [Extent](FComputePassContext& Cmd) { Cmd.DispatchThreads(Extent.Width, Extent.Height); };
}

class FGraphicsPassContext final
{
    friend class FRDGGraphView;
    ShaderDetail::FRecording& Recording;
    explicit FGraphicsPassContext(ShaderDetail::FRecording& R) : Recording(R) {}
    IRHIPassCommands& Drawing()
    {
        if (Recording.DrawList && !Recording.DrawBound)
            throw std::invalid_argument("Missing draw parameters");
        return Recording.Context.CommandList;
    }
public:
    FGraphicsPassContext(const FGraphicsPassContext&) = delete;
    template<class D> void BindDrawParameters(const D& Draw)
    {
        if (!Recording.Bind) throw std::invalid_argument("Missing draw list");
        Recording.Bind(Recording, std::addressof(Draw), sizeof(D));
    }
    void SetScissor(std::int32_t X, std::int32_t Y, std::uint32_t Width, std::uint32_t Height)
    {
        Recording.Context.CommandList.SetScissor(X, Y, Width, Height);
    }
    void SetViewport(float X, float Y, float Width, float Height, float MinDepth = 0, float MaxDepth = 1)
    {
        Recording.Context.CommandList.SetViewport(X, Y, Width, Height, MinDepth, MaxDepth);
    }
    void SetStencilReference(std::uint32_t Reference)
    {
        Recording.Context.CommandList.SetStencilReference(Reference);
    }
    void Draw(std::uint32_t Count, std::uint32_t Instances = 1, std::uint32_t First = 0, std::uint32_t FirstInstance = 0)
    {
        Drawing().Draw(Count, Instances, First, FirstInstance);
    }
    void DrawIndexed(std::uint32_t Count, std::uint32_t Instances = 1, std::uint32_t First = 0,
        std::int32_t BaseVertex = 0, std::uint32_t FirstInstance = 0)
    {
        Drawing().DrawIndexed(Count, Instances, First, BaseVertex, FirstInstance);
    }
    void DrawIndexedIndirect(FRDGBufferHandle Args, std::uint64_t Offset, std::uint32_t Count,
        std::uint32_t Stride = sizeof(FRHIDrawIndexedIndirectCommand))
    {
        Drawing().DrawIndexedIndirect(Recording.Context.GetRHIBuffer(Args, ERHIBufferState::IndirectRead), Offset, Count, Stride);
    }
    void DrawIndexedIndirectCount(FRDGBufferHandle Args, std::uint64_t Offset,
        FRDGBufferHandle Count, std::uint64_t CountOffset, std::uint32_t MaxCount,
        std::uint32_t Stride = sizeof(FRHIDrawIndexedIndirectCommand))
    {
        Drawing().DrawIndexedIndirectCount(Recording.Context.GetRHIBuffer(Args, ERHIBufferState::IndirectRead), Offset,
            Recording.Context.GetRHIBuffer(Count, ERHIBufferState::IndirectRead), CountOffset, MaxCount, Stride);
    }
};

inline std::optional<FRHIRenderTargetLayout> FRDGGraphView::GetRenderTargetLayout(
    const FRDGRenderTargetBindingSlots& Targets) const noexcept
{
    if (!IsValid()) return {};
    const auto Resolved = ShaderDetail::ResolveTargets(*Recording, Targets);
    if (!Resolved) return {};
    return Resolved->Layout;
}

inline bool FRDGGraphView::AddPass(std::string_view Name, const FRDGRenderTargetBindingSlots Targets,
    TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&, const FRHIRenderTargetLayout&)> SetupFn,
    ERDGPassFlags Flags)
{
    auto Setup = [&](IRDGPassBuilder& Pass) -> FRDGExecuteFn
    {
        // Destroy captures before a reentrant abort can release graph objects.
        auto UserSetup = std::move(SetupFn);
        if (!UserSetup || HasFlag(Flags, ERDGPassFlags::AsyncCompute)) return {};
        const auto Info = ShaderDetail::ResolveTargets(*Recording, Targets);
        if (!Info || !ShaderDetail::DeclareTargets(Pass, Targets, *Info)) return {};
        auto Execute = UserSetup(Pass, Info->Layout);
        if (!Execute) return {};
        return [Slots = Targets, Extent = Info->Extent, Count = Info->Layout.ColorAttachmentCount,
                Draw = std::move(Execute)](const FRDGPassContext& Context)
        {
            ShaderDetail::BeginTargets(Context, Slots, Extent, Count);
            Draw(Context.WithViewport(Extent));
            Context.CommandList.EndRendering();
        };
    };
    return AddPass(Name, std::ref(Setup), Flags);
}

template<class S, bool Compute, class P, class F>
bool FRDGGraphView::AddPass(std::string_view Name, const TShaderPipeline<S, Compute>& Pipeline,
    P Parameters, F&& Record, ERDGPassFlags Flags)
{
    static_assert(std::ranges::equal(ShaderDetail::Fields<P>, GetShaderFields<typename S::FParameters>()),
        "The pass must include the shader's parameters in declaration order");
    if (!IsValid()) return false;
    auto Setup = [&](IRDGPassBuilder& Pass) -> FRDGExecuteFn
    {
        if (!Pipeline.IsValid() || Pipeline.Owner != Recording->PipelineOwner
            || Pipeline.Generation != Recording->PipelineGeneration) return {};
        if constexpr (std::is_pointer_v<std::decay_t<F>>) if (!Record) return {};
        ShaderDetail::FSetup Visitor{*Recording, Pass, Pipeline.Bindings};
        if constexpr (!Compute)
        {
            if (HasFlag(Flags, ERDGPassFlags::AsyncCompute)) return {};
            Visitor.Raster = Pipeline.Prepared.get();
        }
        std::size_t Cursor = 0;
        if (!ShaderDetail::Walk(Parameters, Cursor, Visitor) || (Pipeline.UsesBindless && !Visitor.HasTextureReads)
            || !Visitor.Complete()) return {};
        if constexpr (Compute)
        {
            return [Handle = Pipeline.Prepared, Map = Pipeline.Bindings,
                    Frozen = std::move(Parameters), Fn = std::forward<F>(Record)](const FRDGPassContext& Context)
            {
                Context.CommandList.BindComputePipeline(Handle);
                ShaderDetail::FRecording Bindings{Context, Map};
                std::size_t Index = 0;
                if (!ShaderDetail::Walk(Frozen, Index, Bindings)) throw std::invalid_argument("Invalid parameters");
                FComputePassContext Cmd(Context, S::GroupSize);
                ShaderDetail::Invoke(Fn, Cmd, Frozen);
                if (!Cmd.Dispatched) throw std::invalid_argument("Compute pass did not dispatch");
            };
        }
        else
        {
            FRDGExecuteFn Result;
            Result.Record = [Raster = Pipeline.Prepared, Owner = Recording->PipelineOwner,
                Handle = FRHIPipelineHandle{}, Map = Pipeline.Bindings,
                Info = Visitor.Targets, Frozen = std::move(Parameters), Fn = std::forward<F>(Record)]
                (const FRDGPassContext* Context) mutable -> bool
            {
                if (!Context)
                {
                    if (Handle.IsValid()) return true;
                    Handle = Raster->Resolve(*Owner, Info.Layout);
                    if (Handle.IsValid()) Raster.reset();
                    return Handle.IsValid();
                }
                if (!Handle.IsValid()) throw std::logic_error("Raster pass was not prepared");
                Context->CommandList.BindPipeline(Handle);
                ShaderDetail::FRecording Bindings{*Context, Map};
                std::size_t Index = 0;
                if (!ShaderDetail::Walk(Frozen, Index, Bindings) || !Bindings.Targets)
                    throw std::invalid_argument("Invalid parameters");
                ShaderDetail::BeginTargets(*Context, *Bindings.Targets, Info.Extent, Info.Layout.ColorAttachmentCount);
                FGraphicsPassContext Cmd(Bindings);
                ShaderDetail::Invoke(Fn, Cmd, Frozen);
                Context->CommandList.EndRendering();
                return true;
            };
            return Result;
        }
    };
    return AddPass(Name, std::ref(Setup), Flags);
}
} // namespace Maho
