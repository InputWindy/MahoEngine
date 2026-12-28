// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <SpriteRenderFeature/SpriteRenderFeature.h>

#include <Material/SurfaceProgram.h>

#include <algorithm>
#include <bit>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <utility>

namespace Maho::Sprite::Detail
{
template<class TPlane> struct TLighting;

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

struct FProgramQuad
{
    FQuad Sprite;
    std::uint32_t Program;
    FShaderFloat4 Custom0, Custom1;
};
static_assert(sizeof(FProgramQuad) == 80 && offsetof(FProgramQuad, Sprite) == 0);

MAHO_BEGIN_SHADER_PARAMETERS(FSpriteParameters)
    MAHO_SAMPLED_TEXTURE_2D(BaseAtlas, NearestClamp)
    MAHO_SAMPLED_TEXTURE_2D(OverlayAtlas, NearestClamp)
    MAHO_SHADER_VALUE(FShaderFloat2, PixelScale)
MAHO_END_SHADER_PARAMETERS()

inline constexpr auto SpriteFields = GetShaderFields<FSpriteParameters>();
static_assert(SpriteFields.size() == 3 && SpriteFields[0].Name == "BaseAtlas"
    && SpriteFields[1].Name == "OverlayAtlas" && SpriteFields[2].Name == "PixelScale");

inline constexpr std::string_view QuadSource = R"(
layout(location=0) in vec4 Rect;
layout(location=1) in vec4 UVRect;
layout(location=2) in vec2 Axis;
layout(location=3) in uint MaterialIndex;
#ifdef MAHO_SPRITE_PROGRAMS
layout(location=4) in uint Program;
layout(location=5) in vec4 Input0;
layout(location=6) in vec4 Input1;
#endif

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

inline constexpr std::string_view VertexMain = R"(
layout(location=0) out vec2 UV;
layout(location=1) flat out uint Instance;
#ifdef MAHO_SPRITE_PROGRAMS
layout(location=2) flat out uint SurfaceId;
layout(location=3) flat out vec4 Data0;
layout(location=4) flat out vec4 Data1;
#endif
void main() {
    FetchQuad(gl_Position, UV);
    Instance = MaterialIndex;
#ifdef MAHO_SPRITE_PROGRAMS
    SurfaceId = Program;
    Data0 = Input0;
    Data1 = Input1;
#endif
}
)";

inline constexpr std::string_view FragmentMain = R"(
layout(location=0) in vec2 UV;
layout(location=1) flat in uint Instance;
#ifdef MAHO_SPRITE_PROGRAMS
layout(location=2) flat in uint SurfaceId;
layout(location=3) flat in vec4 Data0;
layout(location=4) flat in vec4 Data1;
#endif
layout(location=0) out vec4 Color;
void main() {
#ifdef MAHO_SPRITE_RECEIVER
    uint row = Instance & 0x7fffffffu;
#else
    uint row = Instance;
#endif
    FMaterialPixelParams mp = FMaterialPixelParams(SpriteWorld(), SpriteNormal(), UV, row, 0.0, vec4(0),vec3(0),vec2(0));
    FMaterialSurfaceOut surf = MahoDefaultSurface();
    Surface(mp, surf);
#ifdef MAHO_SPRITE_RECEIVER
    float visibility = (Instance & 0x80000000u)==0u ? SpriteVisibility(mp) : 1.0;
#else
    float visibility = SpriteVisibility(mp);
#endif
#ifdef MAHO_SPRITE_PROGRAMS
    vec2 dx = dFdx(UV), dy = dFdy(UV);
    if (SurfaceId != 0u && surf.Opacity > 0.0) {
        // Atlas crossfade is premultiplied. A shared authored program reads
        // straight linear albedo. Coverage remains owned by the atlas/tint.
        float coverage = surf.Opacity;
        surf.BaseColor /= coverage;
        surf.Normal = mp.WorldNormal;
        float ao = 1.0;
        shadeSprite(SurfaceId, mp, UV, dx, dy, Data0, Data1, surf, ao);
        vec3 light = surf.BaseColor * (visibility * clamp(ao, 0.0, 1.0)) + surf.Emissive;
        Color = vec4(clamp(light * coverage, vec3(0.0), vec3(65504.0)), coverage);
        return;
    }
#endif
    Color = MahoEvaluateShading(surf, mp);
    Color.rgb *= visibility;
}
)";

MAHO_BEGIN_SHADER_PARAMETERS(FQuadGeometry)
    MAHO_VERTEX_BUFFER(0, Quads)
MAHO_END_SHADER_PARAMETERS()

template<bool Authored>
class TQuadFactory final : public TMaterialVertexFactory<FQuadGeometry>
{
public:
    std::string_view GetName() const noexcept override { return FactoryName; }
    std::string_view GetUsageTag() const noexcept override { return FactoryName; }

    void GetVertexInputLayout(FVertexInputLayout& Out) const override
    {
        using FVertex = std::conditional_t<Authored, FProgramQuad, FQuad>;
        Out.Bindings = {{0, sizeof(FVertex), true}};
        Out.Attributes = {
            {0, 0, ERHIVertexFormat::Float4, offsetof(FQuad, Rect)},
            {1, 0, ERHIVertexFormat::Float4, offsetof(FQuad, UV)},
            {2, 0, ERHIVertexFormat::Float2, offsetof(FQuad, Axis)},
            {3, 0, ERHIVertexFormat::UInt32, offsetof(FQuad, MaterialIndex)}
        };
        if constexpr (Authored)
        {
            Out.Attributes.push_back({4, 0, ERHIVertexFormat::UInt32, offsetof(FProgramQuad, Program)});
            Out.Attributes.push_back({5, 0, ERHIVertexFormat::Float4, offsetof(FProgramQuad, Custom0)});
            Out.Attributes.push_back({6, 0, ERHIVertexFormat::Float4, offsetof(FProgramQuad, Custom1)});
        }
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
            H.AppendU32(Authored ? sizeof(FProgramQuad) : sizeof(FQuad));
            return H.Finalize128();
        }();
        return Hash;
    }
};

template<class TPlane, bool Authored>
struct TSpritePass final : public IMaterialPassTemplate
{
    using FLighting = TLighting<TPlane>;
    using FLightInputs = typename FLighting::FParameters;

    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_INCLUDE_SHADER_PARAMETERS(FSpriteParameters, Sprite)
        MAHO_INCLUDE_SHADER_PARAMETERS(FLightInputs, Lighting)
    MAHO_END_SHADER_PARAMETERS()

    std::string_view GetName() const noexcept override { return PassName; }

    bool ShouldCompile(const FMaterialAsset& Asset, const FMaterialStaticAnalysisResult&,
        const IMaterialVertexFactory& Factory) const noexcept override
    {
        return Asset.Domain == "Sprite" && Asset.ShadingModel == "Unlit"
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
        return FMaterialPassBindingLayout::FromParameters<FParameters>(VF, Bindless, {.Texture2D = 0});
    }

    bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
        std::string& Out, std::string&) const override try
    {
        Out = Ctx.VersionHeaderGlsl + Ctx.StaticSwitchDefinesGlsl + Ctx.ParameterAbiGlsl;
        if constexpr (Authored) Out += "\n#define MAHO_SPRITE_PROGRAMS\n";
        if constexpr (!std::same_as<TPlane, FNoPlane>) Out += "\n#define MAHO_SPRITE_RECEIVER\n";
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
        if constexpr (Authored)
        {
            for (const auto& [Name, Body] : Ctx.WrappedCodeBlocks)
                if (Name.starts_with("SpriteVariant")) AppendMaterialVariant(Out, Name, Body);
            Out += Ctx.FindWrappedCodeBlock("SpritePrograms");
        }
        std::string Evaluate;
        Ctx.ShadingModel->EmitEvaluateGlsl(Ctx, Evaluate);
        Out += Evaluate;
        FLighting::Emit(Out);
        Out += FragmentMain;
        return true;
    }
    catch (...) { return false; }

    FMaterialHash128 GetCodeHash() const noexcept override
    {
        FMaterialHasher H;
        H.AppendText("Sprite.Batch.v4");
        H.AppendU32(Authored);
        if constexpr (Authored) H.AppendText(MaterialSurfaceABI);
        FLighting::Hash(H);
        H.AppendText(VertexMain);
        H.AppendText(FragmentMain);
        return H.Finalize128();
    }
};

// Service registrations borrow these objects. They also outlive fault teardown,
// where OnDeviceFault must not access the device or request normal destruction.
template<bool Authored>
inline const TQuadFactory<Authored> QuadFactory;

template<class TPlane, bool Authored>
inline const TSpritePass<TPlane, Authored> SpritePass;

inline void SetPrograms(FMaterialAsset& Asset, std::span<const std::string_view> Bodies)
{
    std::string Dispatch = R"glsl(
void shadeSprite(uint id, in FMaterialPixelParams mp, vec2 uv, vec2 dx, vec2 dy,
                 vec4 custom0, vec4 custom1, inout FMaterialSurfaceOut surf, inout float ao) {
    switch (id) {
)glsl";
    for (std::size_t I = 0; I < Bodies.size(); ++I)
    {
        const auto Id = std::to_string(I + 1);
        const auto Name = "SpriteVariant" + Id;
        Asset.SetCodeBlock(Name, std::string(Bodies[I]));
        AppendMaterialCase(Dispatch, Id, Name);
    }
    Dispatch += "    }\n}\n";
    Asset.SetCodeBlock("SpritePrograms", std::move(Dispatch));
}

inline FMaterialAsset MakeMaster()
{
    FMaterialAsset M;
    M.Name = "Sprite.Crossfade";
    M.Guid = {0xe92754f703ac42ffull, 0x981c763c133202d9ull};
    M.Domain = "Sprite";
    M.ShadingModel = "Unlit";
    M.UsageTags.emplace_back(FactoryName);
    M.BlendMode = EMaterialBlendModeType::PremultipliedAlpha;
    M.bTwoSided = true;
    M.bDepthTest = M.bDepthWrite = false;
    M.Params = {
        {.Name = "Tint", .Type = EMaterialParamType::Float4, .DefaultFloat4 = {1, 1, 1, 1}, .UiGroup = {}},
        {.Name = "Overlay", .Type = EMaterialParamType::Float, .DefaultFloat4 = {}, .UiGroup = {}}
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

struct FBatch
{
    FRDGTextureHandle Base, Overlay;
    std::uint32_t First, Count;
};
} // namespace Maho::Sprite::Detail

namespace Maho::Sprite
{
using namespace Detail;

template<class TPlane, bool Authored>
bool TBatchBackend<TPlane, Authored>::Initialize(const FRenderContext& Ctx,
                                                std::span<const std::string_view> Programs)
{
    AttachError.clear();
    if (Material || !Ctx.RHI || !Ctx.Caps || !Ctx.Material || !Ctx.Material->IsGpuReady()
        || !Ctx.Material->FindShadingModel("Unlit"))
    {
        AttachError = "Expected one attachment to a GPU material service with Unlit";
        return false;
    }
    if (Authored != (Programs.size() > 0) || Programs.size() > UINT32_MAX)
    {
        AttachError = "Program count does not match the sprite backend";
        return false;
    }
    if constexpr (Authored)
    {
        for (std::size_t I = 0; I < Programs.size(); ++I)
        {
            if (Programs[I].empty() || !FMaterialSurfaceProgram::IsPortable(Programs[I], true))
            {
                AttachError = "Unsupported Unlit sprite program " + std::to_string(I + 1);
                return false;
            }
        }
    }
    RHI = Ctx.RHI;
    Material = Ctx.Material;
    bClean = false;
    try
    {
        auto Asset = MakeMaster();
        if constexpr (Authored)
        {
            SetPrograms(Asset, Programs);
            ProgramCount = static_cast<std::uint32_t>(Programs.size());
        }
        // Match Material's device-level binding ABI even when policy disables
        // bindless. Sprite atlases are explicitly bound on both paths.
        const bool Bindless = Ctx.Caps->Raw.bBindless;
        Bindings = SpritePass<TPlane, Authored>.GetBindingLayout(Asset, QuadFactory<Authored>, Bindless);
        if (Bindings.IsValid(Bindless) && Bindings.GetParameterBindings().size()
            == GetShaderFields<typename TSpritePass<TPlane, Authored>::FParameters>().size())
        {
            bFactory = Material->RegisterVertexFactory(&QuadFactory<Authored>);
            bPass = bFactory && Material->RegisterPassTemplate(&SpritePass<TPlane, Authored>);
            FMaterialCompileDiagnostic Diagnostic;
            if (bPass) Master = Material->RegisterMaterial(Asset, &Diagnostic);
            if (Master.IsValid()) return true;
            AttachError = Diagnostic.Message.empty() ? "Sprite material registration failed" : Diagnostic.Message;
        }
        else AttachError = "Invalid sprite material binding layout";
    }
    catch (...)
    {
        Shutdown(Ctx);
        throw;
    }
    Shutdown(Ctx);
    return false;
}

template<class TPlane, bool Authored>
std::optional<std::uint32_t> TBatchBackend<TPlane, Authored>::AddAtlas(FRHIExtent2D Size, std::span<const std::byte> Pixels)
{
    if (!RHI || !Size.Width || !Size.Height || Atlases.size() >= UINT32_MAX
        || Pixels.size() % 4 || Pixels.size() / 4 != std::uint64_t{Size.Width} * Size.Height) return {};
    FRHITextureDesc Desc;
    Desc.Width = Size.Width;
    Desc.Height = Size.Height;
    Desc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
    Desc.DebugName = "Sprite.Atlas";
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

template<class TPlane, bool Authored>
FMaterialInstanceHandle TBatchBackend<TPlane, Authored>::CreateInstance(FVec4 Tint, float Overlay)
{
    if (!Material || !(Tint.W >= 0 && Tint.W <= 1) || !(Overlay >= 0 && Overlay <= 1)) return {};
    for (float V : {Tint.X, Tint.Y, Tint.Z}) if (!(V >= 0 && V <= 65504.f)) return {};
    FMaterialInstanceAsset Desc;
    Desc.ParentMaterial = Master;
    Desc.Vectors.push_back({"Tint", Tint});
    Desc.Scalars.push_back({"Overlay", Overlay});
    if (Instances.size() == Instances.capacity()) Instances.reserve(Instances.size() * 2 + 1);
    const auto Instance = Material->CreateInstance(Desc);
    if (Instance.IsValid()) Instances.push_back(Instance);
    return Instance;
}

template<class TPlane, bool Authored>
bool TBatchBackend<TPlane, Authored>::DestroyInstance(FMaterialInstanceHandle Handle)
{
    const auto It = std::find(Instances.begin(), Instances.end(), Handle);
    if (It == Instances.end() || !Material->DestroyInstance(Handle)) return false;
    *It = Instances.back();
    Instances.pop_back();
    return true;
}

template<class TPlane, bool Authored>
void TBatchBackend<TPlane, Authored>::Reset() noexcept
{
    RHI = nullptr;
    Material = nullptr;
    Master = {};
    ProgramCount = 0;
    Instances.clear();
    Atlases.clear();
    Stats = {};
    bFactory = bPass = false;
}

template<class TPlane, bool Authored>
void TBatchBackend<TPlane, Authored>::DeviceFault() noexcept { Reset(); }

template<class TPlane, bool Authored>
void TBatchBackend<TPlane, Authored>::Shutdown(const FRenderContext&) noexcept
{
    bClean = true;
    const auto Release = [this](auto Fn) noexcept
    {
        try { if (!Fn()) bClean = false; }
        catch (...) { bClean = false; }
    };
    for (const auto& A : Atlases) RHI->DestroyTexture(A.Texture);
    for (auto H : Instances) Release([&] { return Material->DestroyInstance(H); });
    if (Master.IsValid()) Release([&] { return Material->UnregisterMaterial(Master); });
    if (bPass) Release([&] { return Material->UnregisterPassTemplate(PassName); });
    if (bFactory) Release([&] { return Material->UnregisterVertexFactory(FactoryName); });
    Reset();
}

template<class TPlane, bool Authored>
bool TBatchBackend<TPlane, Authored>::Record(const FRenderFrameContext& Ctx, std::span<const FItem> Sprites,
                                    FRDGRenderTargetBinding Target, const TPlane& Plane,
                                    std::uint32_t VisibilityMask, bool bCapture)
{
    Stats = {};
    auto& Graph = Ctx.Builder;
    if (!Material || !Graph || !Target.Texture.IsValid() || !Ctx.TargetExtent.Width
        || !Ctx.TargetExtent.Height || Sprites.size() > UINT32_MAX) return false;
    const auto Desc = Graph.GetTextureDesc(Target.Texture);
    if (!Desc || !Desc->Width || !Desc->Height || Desc->SampleCount != ERHISampleCount::Count1
        || Desc->Format != ERHIFormat::R16G16B16A16_SFloat
        || !HasFlag(Desc->Usage, ERHITextureUsage::ColorAttachment)) return false;
    typename TLighting<TPlane>::FParameters Lighting{};
    if (!TLighting<TPlane>::Prepare(Ctx, Plane, Lighting)) return false;

    FRDGRenderTargetBindingSlots Slots{};
    Slots[0] = Target;

    const auto Empty = [&]
    {
        Stats.Culled = Sprites.size();
        if (Target.Load == ERHILoadOp::Load) return true;
        return Graph.AddPass(PassName, Slots, [](IRDGPassBuilder&, const FRHIRenderTargetLayout&) -> FRDGExecuteFn
            { return [](const FRDGPassContext&) {}; });
    };
    if (Sprites.empty()) return Empty();

    const auto& Snapshot = Ctx.Parameters;
    const auto& Constants = Snapshot.Constants;
    if (!Snapshot.Buffer.IsValid() || !Snapshot.Revision || Constants.LayoutMagic != KMaterialLayoutMagic) return false;

    using FVertex = std::conditional_t<Authored, FProgramQuad, FQuad>;
    std::vector<FVertex> Quads;
    Quads.reserve(std::min<std::size_t>(Sprites.size(), 4096));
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

    using E = Gameplay::ERenderParticipation;
    const auto Purpose = bCapture ? E::Capture : E::MainView;
    // Adjacent runs only. Never sort transparent sprites by texture or material.
    for (const auto& Sprite : Sprites)
    {
        if constexpr (Authored)
        {
            if (Sprite.Program > ProgramCount) return false;
            for (const auto& Input : {Sprite.Custom0, Sprite.Custom1})
                for (const auto Value : Input)
                    if (!std::isfinite(Value) || (!Sprite.Program && Value != 0.f)) return false;
        }
        if (Sprite.BaseAtlas >= Atlases.size() || Sprite.OverlayAtlas >= Atlases.size()) return false;
        const auto Index = Material->GetInstanceIndex(Sprite.Material, Master);
        if (Index == KMaterialInvalidSlot || Index >= Constants.MaxInstances) return false;
        // A stale handle or malformed packet always fails the whole graph,
        // even if that instance would otherwise be outside the viewport.
        const auto& R = Sprite.Rect;
        constexpr float Limit = std::numeric_limits<float>::max() / 8;
        if (!(R.Z > 0 && R.W > 0) || !std::isfinite(Sprite.Radians)) return false;
        for (float V : {R.X, R.Y, R.Z, R.W, Sprite.UV.X, Sprite.UV.Y, Sprite.UV.Z, Sprite.UV.W})
            if (!(std::abs(V) <= Limit)) return false;
        if (!Sprite.Intent.IsValid()) return false;
        if (!(Sprite.VisibilityMask & VisibilityMask) || !Sprite.Intent.Allows(Purpose)) continue;
        FShaderFloat2 Axis{1.f, 0.f};
        if (Sprite.Radians != 0.f) Axis = {std::cos(Sprite.Radians), std::sin(Sprite.Radians)};
        const float X = R.X + .5f * R.Z, Y = R.Y + .5f * R.W;
        const float W = .5f * (std::abs(Axis[0]) * R.Z + std::abs(Axis[1]) * R.W);
        const float H = .5f * (std::abs(Axis[0]) * R.W + std::abs(Axis[1]) * R.Z);
        if (X + W <= 0 || X - W >= Desc->Width
            || Y + H <= 0 || Y - H >= Desc->Height) continue;

        const auto Base = Import(Sprite.BaseAtlas);
        const auto Overlay = Import(Sprite.OverlayAtlas);
        if (!Base.IsValid() || !Overlay.IsValid()) return false;
        if (Batches.empty() || Base != Batches.back().Base || Overlay != Batches.back().Overlay)
            Batches.push_back({Base, Overlay, static_cast<std::uint32_t>(Quads.size()), 0});
        ++Batches.back().Count;
        // A plane draw can mix shadow receivers and unshadowed sprites.
        // Keep the 44/80 byte stride and pass only the row to the material.
        auto Row = Index;
        if constexpr (!std::same_as<TPlane, FNoPlane>)
        {
            if (Index >= 0x80000000u) return false;
            if (!Sprite.Intent.Allows(E::ReceiveShadow)) Row |= 0x80000000u;
        }
        const FQuad Quad{Sprite.Rect, Sprite.UV, Axis, Row};
        if constexpr (Authored) Quads.push_back({Quad, Sprite.Program, Sprite.Custom0, Sprite.Custom1});
        else Quads.push_back(Quad);
    }

    if (Quads.empty()) return Empty();

    // RDG copies both transient payloads here. TRenderFramework uploads the dirty
    // table only after slot admission with this same allocation's revision.
    const auto Data = std::as_bytes(std::span(Quads));
    // Exact payload length varies with culling. Adjacent visible counts can
    // share the same physical allocation, only the live prefix is uploaded.
    const auto Capacity = std::bit_ceil(static_cast<std::uint64_t>(Data.size()));
    if (!Ctx.Budget.ReserveBytes(Capacity + sizeof(Constants))) return false;
    Ctx.Budget.Charge(Quads.size());
    const auto Vertices = Graph.CreateTransientBuffer({Capacity, ERHIBufferUsage::Vertex,
        ERHIMemoryUsage::CpuToGpu, "Sprite.Instances"}, Data);
    const auto Globals = Graph.CreateTransientBuffer({sizeof(Constants), ERHIBufferUsage::Uniform,
        ERHIMemoryUsage::CpuToGpu, "Sprite.Globals"}, std::as_bytes(std::span(&Constants, 1)));
    const auto Table = Graph.ImportExternalBuffer("Sprite.Table", Snapshot.Buffer, Snapshot.BufferDesc);
    if (!Vertices.IsValid() || !Globals.IsValid() || !Table.IsValid()) return false;

    const auto Count = Batches.size();
    const bool Added = Graph.AddPass(PassName, Slots,
        [&](IRDGPassBuilder& Pass, const FRHIRenderTargetLayout& Layout) -> FRDGExecuteFn
        {
            auto Geometry = Bindings.PrepareGeometry(Graph, Pass, QuadFactory<Authored>, FQuadGeometry{Vertices});
            if (!Geometry || !Pass.ReadBuffer(Globals, ERHIBufferState::UniformRead)
                || !Pass.ReadBuffer(Table, ERHIBufferState::ShaderRead)) return {};
            for (auto H : Imported) if (H.IsValid() && !Pass.ReadTexture(H)) return {};

            // One target layout and one master with no static switches. Every
            // instance in every run uses this exact permutation.
            const auto First = Sprites.front().Material;
            const FMaterialPipelineTargetDesc PipelineTarget{.Targets = Layout};
            const auto Pipeline = Material->GetGraphicsPipeline(First, FactoryName, PassName, PipelineTarget);
            if (!Pipeline.IsValid()) return {};

            const auto Fields = Bindings.GetParameterBindings();
            auto Light = Graph.PrepareInputs(Pass, Lighting, Fields.subspan(SpriteFields.size()), {});
            if (!Light) return {};
            const auto BaseSlot = Fields[0].Slot, OverlaySlot = Fields[1].Slot;
            const auto ScaleOffset = Fields[2].Offset;
            const auto UniformSlot = Bindings.MaterialGlobalsUboSlot, TableSlot = Bindings.MaterialParamSsboSlot;
            const FShaderFloat2 Scale{2.f / Desc->Width, 2.f / Desc->Height};
            return [Geometry = std::move(Geometry), Light = std::move(*Light), Draws = std::move(Batches),
                    Pipeline, Globals, Table,
                    BaseSlot, OverlaySlot, ScaleOffset, UniformSlot, TableSlot, Scale](const FRDGPassContext& Exec)
            {
                auto& Cmd = Exec.CommandList;
                Cmd.BindPipeline(Pipeline);
                Geometry->Bind(Exec);
                Light.Bind(Exec);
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
    Stats = {Quads.size(), Sprites.size() - Quads.size(), Count};
    return true;
}
} // namespace Maho::Sprite
