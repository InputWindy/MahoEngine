// Copyright (c) 2026 Maho Engine contributors.
#include "Canvas2D.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include <string>
#include <utility>

namespace Maho::PCCanvas
{
namespace
{
// Per-instance vertex fetch avoids a GPU lookup for geometry. The material
// index is independent of draw order, draw base and the public handle index.
struct FQuad
{
    FVec4 Rect;
    FVec4 UV;
    FShaderFloat2 Axis;
    std::uint32_t MaterialIndex;
};
static_assert(sizeof(FQuad) == 44);

MAHO_BEGIN_SHADER_PARAMETERS(FSpriteParameters)
    MAHO_SAMPLED_TEXTURE_2D(BaseAtlas, NearestClamp)
    MAHO_SAMPLED_TEXTURE_2D(OverlayAtlas, NearestClamp)
    MAHO_SHADER_VALUE(FShaderFloat2, PixelScale)
MAHO_END_SHADER_PARAMETERS()

constexpr auto SpriteFields = GetShaderFields<FSpriteParameters>();
static_assert(SpriteFields.size() == 3 && SpriteFields[0].Name == "BaseAtlas"
    && SpriteFields[1].Name == "OverlayAtlas" && SpriteFields[2].Name == "PixelScale");

constexpr std::string_view QuadSource = R"(
layout(location=0) in vec4 Rect;
layout(location=1) in vec4 UVRect;
layout(location=2) in vec2 Axis;
layout(location=3) in uint MaterialIndex;

void FetchQuad(out vec4 clip, out vec2 uv) {
    const vec2 corners[6] = vec2[](vec2(0,0), vec2(1,0), vec2(1,1),
                                  vec2(0,0), vec2(1,1), vec2(0,1));
    vec2 p = corners[gl_VertexIndex];
    mat2 rotation = mat2(Axis, vec2(-Axis.y, Axis.x));
    vec2 pixel = Rect.xy + Rect.zw * 0.5 + rotation * ((p - 0.5) * Rect.zw);
    clip = vec4(pixel * Params.PixelScale - 1.0, 0.0, 1.0);
    uv = mix(UVRect.xy, UVRect.zw, p);
}
)";

constexpr std::string_view VertexMain = R"(
layout(location=0) out vec2 UV;
layout(location=1) flat out uint Instance;
void main() {
    FetchQuad(gl_Position, UV);
    Instance = MaterialIndex;
}
)";

constexpr std::string_view FragmentMain = R"(
layout(location=0) in vec2 UV;
layout(location=1) flat in uint Instance;
layout(location=0) out vec4 Color;
void main() {
    FMaterialPixelParams mp = FMaterialPixelParams(vec3(gl_FragCoord.xy, 0.0),
        vec3(0, 0, 1), UV, vec4(1.0), Instance);
    FMaterialSurfaceOut surf = MahoDefaultSurface();
    Surface(mp, surf);
    Color = MahoEvaluateShading(surf, mp);
}
)";

MAHO_BEGIN_SHADER_PARAMETERS(FQuadGeometry)
    MAHO_VERTEX_BUFFER(0, Quads)
MAHO_END_SHADER_PARAMETERS()

class FQuadFactory final : public TMaterialVertexFactory<FQuadGeometry>
{
public:
    std::string_view GetName() const noexcept override { return FactoryName; }
    std::string_view GetUsageTag() const noexcept override { return FactoryName; }

    void GetVertexInputLayout(FVertexInputLayout& Out) const override
    {
        Out.Bindings = {{0, sizeof(FQuad), true}};
        Out.Attributes = {
            {0, 0, ERHIVertexFormat::Float4, offsetof(FQuad, Rect)},
            {1, 0, ERHIVertexFormat::Float4, offsetof(FQuad, UV)},
            {2, 0, ERHIVertexFormat::Float2, offsetof(FQuad, Axis)},
            {3, 0, ERHIVertexFormat::UInt32, offsetof(FQuad, MaterialIndex)}
        };
    }

    void EmitGlsl(EShaderStageType Stage, const FMaterialEmitContext&, std::string& Out) const override
    {
        Out = Stage == EShaderStageType::Vertex ? QuadSource : std::string_view{};
    }

    FMaterialHash128 GetCodeHash() const noexcept override
    {
        static const auto Hash = []() noexcept
        {
            FMaterialHasher H;
            H.AppendText(QuadSource);
            H.AppendU32(sizeof(FQuad));
            return H.Finalize128();
        }();
        return Hash;
    }
};

class FSpritePass final : public IMaterialPassTemplate
{
public:
    std::string_view GetName() const noexcept override { return PassName; }

    bool ShouldCompile(const FMaterialAsset& Asset, const FMaterialStaticAnalysisResult&,
        const IMaterialVertexFactory& Factory) const noexcept override
    {
        return Asset.Domain == "PCCanvas" && Asset.ShadingModel == "Unlit"
            && Factory.GetName() == FactoryName && Asset.HasUsageTag(FactoryName);
    }

    std::vector<EShaderStageType> GetRequiredStages(const FMaterialAsset&,
        const FMaterialStaticAnalysisResult&) const override
    {
        return {EShaderStageType::Vertex, EShaderStageType::Fragment};
    }

    FMaterialPassBindingLayout GetBindingLayout(const FMaterialAsset&,
        const IMaterialVertexFactory& VF, bool Bindless) const noexcept override
    {
        // The two atlases are explicit pass resources even on bindless devices.
        return FMaterialPassBindingLayout::FromParameters<FSpriteParameters>(VF, Bindless, {.Texture2D = 0});
    }

    bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
        std::string& Out, std::string&) const override try
    {
        Out = Ctx.VersionHeaderGlsl + Ctx.StaticSwitchDefinesGlsl + Ctx.ParameterAbiGlsl;
        if (Stage == EShaderStageType::Vertex)
        {
            Out += Ctx.VertexFactoryGlsl;
            Out += VertexMain;
            return true;
        }
        if (Stage != EShaderStageType::Fragment || !Ctx.ShadingModel) return false;
        Out += Ctx.ShadingModelLibraryGlsl;
        Out += "void Surface(in FMaterialPixelParams mp, inout FMaterialSurfaceOut surf) {\n";
        Out += Ctx.FindWrappedCodeBlock("Surface");
        Out += "}\n";
        std::string Evaluate;
        Ctx.ShadingModel->EmitEvaluateGlsl(Ctx, Evaluate);
        Out += Evaluate;
        Out += FragmentMain;
        return true;
    }
    catch (...) { return false; }

    FMaterialHash128 GetCodeHash() const noexcept override
    {
        FMaterialHasher H;
        H.AppendText("PCCanvas.Unlit.v1");
        H.AppendText(VertexMain);
        H.AppendText(FragmentMain);
        return H.Finalize128();
    }
};

// Service registrations borrow these objects. They also outlive fault teardown,
// where OnDeviceFault must not access the device or request normal destruction.
const FQuadFactory QuadFactory;
const FSpritePass SpritePass;

FMaterialAsset MakeMaster()
{
    FMaterialAsset M;
    M.Name = "PCCanvas.Crossfade";
    M.Guid = {0xe92754f703ac42ffull, 0x981c763c133202d9ull};
    M.Domain = "PCCanvas";
    M.ShadingModel = "Unlit";
    M.UsageTags.emplace_back(FactoryName);
    M.BlendMode = EMaterialBlendModeType::PremultipliedAlpha;
    M.bTwoSided = true;
    M.bDepthTest = M.bDepthWrite = false;
    M.Params = {
        {"Tint", EMaterialParamType::Float4, EMaterialParamSpaceType::Uniform, {1, 1, 1, 1}},
        {"Overlay", EMaterialParamType::Float, EMaterialParamSpaceType::Uniform, {}}
    };
    M.SetCodeBlock("Surface", R"(
    vec4 base = texture(BaseAtlas, mp.UV0);
    vec4 overlay = texture(OverlayAtlas, mp.UV0);
    base.rgb *= base.a;
    overlay.rgb *= overlay.a;
    vec4 c = mix(base, overlay, clamp(PARAM_Overlay, 0.0, 1.0));
    vec4 tint = PARAM_Tint;
    surf.BaseColor = c.rgb * tint.rgb * tint.a;
    surf.Opacity = c.a * tint.a;
)");
    return M;
}

bool Resize(IRDGTargets& Targets, FRHIExtent2D Size)
{
    FRHITextureDesc Desc;
    Desc.Width = Size.Width;
    Desc.Height = Size.Height;
    Desc.DebugName = ColorName;
    Desc.Usage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc | ERHITextureUsage::Sampled;
    return Size.Width && Size.Height && Targets.CreateOrResizeRenderTarget(ColorName, Desc);
}

struct FBatch
{
    FRDGTextureHandle Base, Overlay;
    std::uint32_t First, Count;
};
} // namespace

bool FCanvasFeature::IsCompatible(const FResolvedRenderCaps& Caps) const noexcept
{
    return Caps.ColorFormat == FTraits::ColorFormat && Caps.EffectiveSampleCount == ERHISampleCount::Count1;
}

bool FCanvasFeature::OnAttach(const FRenderContext& Ctx)
{
    if (Material || !Ctx.RHI || !Ctx.RDG || !Ctx.Material || !Ctx.Material->IsGpuReady()
        || !Ctx.Material->FindShadingModel("Unlit") || Ctx.RDG->HasRenderTarget(ColorName)) return false;
    RHI = Ctx.RHI;
    Material = Ctx.Material;
    bClean = false;
    try
    {
        const auto Asset = MakeMaster();
        const bool Bindless = RHI->GetCapabilities().bBindless;
        Bindings = SpritePass.GetBindingLayout(Asset, QuadFactory, Bindless);
        if (Bindings.IsValid(Bindless) && Bindings.GetParameterBindings().size() == SpriteFields.size())
        {
            bFactory = Material->RegisterVertexFactory(&QuadFactory);
            bPass = bFactory && Material->RegisterPassTemplate(&SpritePass);
            if (bPass) Master = Material->RegisterMaterial(Asset);
            bTarget = Master.IsValid() && Resize(*Ctx.RDG, Ctx.CurrentExtent);
            if (bTarget) return true;
        }
    }
    catch (...)
    {
        OnDetach(Ctx);
        throw;
    }
    OnDetach(Ctx);
    return false;
}

void FCanvasFeature::OnResize(const FRenderContext& Ctx, FRHIExtent2D Size)
{
    if (!Resize(*Ctx.RDG, Size)) throw std::runtime_error("Unable to resize PCCanvas.Color");
}

std::optional<std::uint32_t> FCanvasFeature::AddAtlas(FRHIExtent2D Size, std::span<const std::byte> Pixels)
{
    if (!RHI || !Size.Width || !Size.Height || Atlases.size() >= UINT32_MAX
        || Pixels.size() % 4 || Pixels.size() / 4 != std::uint64_t{Size.Width} * Size.Height) return {};
    FRHITextureDesc Desc;
    Desc.Width = Size.Width;
    Desc.Height = Size.Height;
    Desc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
    Desc.DebugName = "PCCanvas.Atlas";
    const auto Texture = RHI->CreateTexture(Desc);
    if (!Texture.IsValid()) return {};
    try
    {
        if (RHI->UploadTextureBlocking(Texture, Pixels))
        {
            Atlases.push_back({Texture, Desc});
            return static_cast<std::uint32_t>(Atlases.size() - 1);
        }
    }
    catch (...)
    {
        RHI->DestroyTexture(Texture);
        throw;
    }
    RHI->DestroyTexture(Texture);
    return {};
}

FMaterialInstanceHandle FCanvasFeature::CreateInstance(FVec4 Tint, float Overlay)
{
    if (!Material) return {};
    FMaterialInstanceAsset Desc;
    Desc.ParentMaterial = Master;
    Desc.Vectors.push_back({"Tint", Tint});
    Desc.Scalars.push_back({"Overlay", Overlay});
    if (Instances.size() == Instances.capacity()) Instances.reserve(Instances.size() * 2 + 1);
    const auto Instance = Material->CreateInstance(Desc);
    if (Instance.IsValid()) Instances.push_back(Instance);
    return Instance;
}

bool FCanvasFeature::DestroyInstance(FMaterialInstanceHandle Handle)
{
    const auto It = std::find(Instances.begin(), Instances.end(), Handle);
    if (It == Instances.end() || !Material->DestroyInstance(Handle)) return false;
    *It = Instances.back();
    Instances.pop_back();
    return true;
}

void FCanvasFeature::Reset() noexcept
{
    RHI = nullptr;
    Material = nullptr;
    Master = {};
    Instances.clear();
    Atlases.clear();
    DrawCount = 0;
    bFactory = bPass = bTarget = false;
}

void FCanvasFeature::OnDeviceFault() noexcept { Reset(); }

void FCanvasFeature::OnDetach(const FRenderContext& Ctx) noexcept
{
    bClean = true;
    const auto Release = [this](auto Fn) noexcept
    {
        try { if (!Fn()) bClean = false; }
        catch (...) { bClean = false; }
    };
    if (bTarget) Release([&] { return Ctx.RDG->DestroyRenderTarget(ColorName); });
    for (const auto& A : Atlases) RHI->DestroyTexture(A.Texture);
    for (auto H : Instances) Release([&] { return Material->DestroyInstance(H); });
    if (Master.IsValid()) Release([&] { return Material->UnregisterMaterial(Master); });
    if (bPass) Release([&] { return Material->UnregisterPassTemplate(PassName); });
    if (bFactory) Release([&] { return Material->UnregisterVertexFactory(FactoryName); });
    Reset();
}

void FCanvasFeature::OnRecord(const FRenderFrameContext& Ctx)
{
    DrawCount = 0;
    const auto* Frame = static_cast<const FFrame*>(Ctx.UserFrameData);
    if (!Frame || !Record(Ctx, *Frame)) Ctx.RequestAbort();
}

bool FCanvasFeature::Record(const FRenderFrameContext& Ctx, const FFrame& Frame)
{
    auto& Graph = Ctx.Builder;
    FRDGRenderTargetBindingSlots Slots;
    Slots[0] = {Graph.ImportRenderTarget(ColorName), ERHILoadOp::Clear, ERHIStoreOp::Store, Frame.Clear};
    if (!Slots[0].Texture.IsValid() || !Ctx.Blackboard || !Ctx.TargetExtent.Width || !Ctx.TargetExtent.Height
        || Graph.GetTextureExtent(Slots[0].Texture) != Ctx.TargetExtent) return false;

    if (Frame.Sprites.empty())
    {
        if (!Graph.AddPass(PassName, Slots, [](IRDGPassBuilder&, const FRHIRenderTargetLayout&) -> FRDGExecuteFn
            { return [](const FRDGPassContext&) {}; })) return false;
        Ctx.Blackboard->SetTexture(ColorName, Slots[0].Texture);
        return true;
    }

    const auto& Snapshot = Ctx.Parameters;
    const auto& Constants = Snapshot.Constants;
    if (!Snapshot.Buffer.IsValid() || !Snapshot.Revision || Constants.LayoutMagic != KMaterialLayoutMagic
        || Frame.Sprites.size() > UINT32_MAX) return false;

    std::vector<FQuad> Quads;
    Quads.reserve(Frame.Sprites.size());
    std::vector<FBatch> Batches;
    std::vector<FRDGTextureHandle> Imported(Atlases.size());
    const auto Import = [&](std::uint32_t Index)
    {
        auto& Result = Imported[Index];
        const auto& A = Atlases[Index];
        if (!Result.IsValid())
            Result = Graph.ImportExternalTexture(A.Desc.DebugName, A.Texture, A.Desc);
        return Result;
    };

    // Adjacent runs only. Never sort transparent sprites by texture or material.
    for (const auto& Sprite : Frame.Sprites)
    {
        if (Sprite.BaseAtlas >= Atlases.size() || Sprite.OverlayAtlas >= Atlases.size()) return false;
        const auto Index = Material->GetInstanceIndex(Sprite.Material, Master);
        if (Index == KMaterialInvalidSlot || Index >= Constants.MaxInstances) return false;
        const auto Base = Import(Sprite.BaseAtlas);
        const auto Overlay = Import(Sprite.OverlayAtlas);
        if (!Base.IsValid() || !Overlay.IsValid()) return false;
        if (Batches.empty() || Base != Batches.back().Base || Overlay != Batches.back().Overlay)
            Batches.push_back({Base, Overlay, static_cast<std::uint32_t>(Quads.size()), 0});
        ++Batches.back().Count;
        Quads.push_back({Sprite.Rect, Sprite.UV, {std::cos(Sprite.Radians), std::sin(Sprite.Radians)}, Index});
    }

    // RDG copies both transient payloads here. TRenderFramework uploads the dirty
    // table only after slot admission with this same allocation's revision.
    const auto Data = std::as_bytes(std::span(Quads));
    const auto Vertices = Graph.CreateTransientBuffer({Data.size(), ERHIBufferUsage::Vertex,
        ERHIMemoryUsage::CpuToGpu, "PCCanvas.Instances"}, Data);
    const auto Globals = Graph.CreateTransientBuffer({sizeof(Constants), ERHIBufferUsage::Uniform,
        ERHIMemoryUsage::CpuToGpu, "PCCanvas.Globals"}, std::as_bytes(std::span(&Constants, 1)));
    const auto Table = Graph.ImportExternalBuffer("PCCanvas.Table", Snapshot.Buffer, Snapshot.BufferDesc);
    if (!Vertices.IsValid() || !Globals.IsValid() || !Table.IsValid()) return false;

    const auto Count = Batches.size();
    const bool Added = Graph.AddPass(PassName, Slots,
        [&](IRDGPassBuilder& Pass, const FRHIRenderTargetLayout& Layout) -> FRDGExecuteFn
        {
            auto Geometry = Bindings.PrepareGeometry(Graph, Pass, QuadFactory, FQuadGeometry{Vertices});
            if (!Geometry || !Pass.ReadBuffer(Globals, ERHIBufferState::UniformRead)
                || !Pass.ReadBuffer(Table, ERHIBufferState::ShaderRead)) return {};
            for (auto H : Imported) if (H.IsValid() && !Pass.ReadTexture(H)) return {};

            // One target layout and one master with no static switches. Every
            // instance in every run uses this exact permutation.
            const auto First = Frame.Sprites.front().Material;
            const FMaterialPipelineTargetDesc Target{.Targets = Layout};
            const auto Pipeline = Material->GetGraphicsPipeline(First, FactoryName, PassName, Target);
            if (!Pipeline.IsValid()) return {};

            const auto Fields = Bindings.GetParameterBindings();
            const auto BaseSlot = Fields[0].Slot, OverlaySlot = Fields[1].Slot;
            const auto ScaleOffset = Fields[2].Offset;
            const auto UniformSlot = Bindings.MaterialGlobalsUboSlot, TableSlot = Bindings.MaterialParamSsboSlot;
            const FShaderFloat2 Scale{2.f / Ctx.TargetExtent.Width, 2.f / Ctx.TargetExtent.Height};
            return [Geometry = std::move(Geometry), Draws = std::move(Batches), Pipeline, Globals, Table,
                    BaseSlot, OverlaySlot, ScaleOffset, UniformSlot, TableSlot, Scale](const FRDGPassContext& Exec)
            {
                auto& Cmd = Exec.CommandList;
                Cmd.BindPipeline(Pipeline);
                Geometry->Bind(Exec);
                Cmd.BindUniformBuffer(UniformSlot, Exec.GetRHIBuffer(Globals, ERHIBufferState::UniformRead));
                Cmd.BindStorageBuffer(TableSlot, Exec.GetRHIBuffer(Table, ERHIBufferState::ShaderRead));
                Cmd.PushConstants(ScaleOffset, std::as_bytes(std::span(Scale)));
                for (const auto& Draw : Draws)
                {
                    Cmd.BindSampledTexture(BaseSlot, Exec.GetRHITexture(Draw.Base), SpriteFields[0].Sampler);
                    Cmd.BindSampledTexture(OverlaySlot, Exec.GetRHITexture(Draw.Overlay), SpriteFields[1].Sampler);
                    Cmd.Draw(6, Draw.Count, 0, Draw.First);
                }
            };
        });
    if (!Added) return false;
    DrawCount = Count;
    Ctx.Blackboard->SetTexture(ColorName, Slots[0].Texture);
    return true;
}
} // namespace Maho::PCCanvas
