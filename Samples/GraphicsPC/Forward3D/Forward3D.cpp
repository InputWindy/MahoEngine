// Copyright (c) 2026 Maho Engine contributors.
#include "Forward3D.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <span>
#include <stdexcept>
#include <utility>

namespace Maho::PCForward
{
namespace
{
static_assert(GetShaderFields<FView>().size() == 4);
static_assert(sizeof(FView) == 112 && offsetof(FView, EyeAmbient) == 64
    && offsetof(FView, Sun) == 80 && offsetof(FView, Lamp) == 96);
static_assert(sizeof(FVertex) == 48 && sizeof(FObject) == 36);

constexpr std::string_view MeshGLSL = R"(
layout(location=0) in vec3 Position;
layout(location=1) in vec3 Normal;
layout(location=2) in vec4 Tangent;
layout(location=3) in vec2 UV;
layout(location=4) in vec4 PositionScale;
layout(location=5) in vec4 Rotation;
layout(location=6) in uint SurfaceIndex;

vec3 Rotate(vec3 p) {
    return p + 2.0 * cross(Rotation.xyz, cross(Rotation.xyz, p) + Rotation.w * p);
}
)";

constexpr std::string_view VertexGLSL = R"(
layout(location=0) out vec3 World;
layout(location=1) out vec3 N;
layout(location=2) out vec4 T;
layout(location=3) out vec2 TexCoord;
layout(location=4) flat out uint MaterialIndex;

void main() {
    World = PositionScale.xyz + Rotate(Position * PositionScale.w);
    N = Rotate(Normal);
    T = vec4(Rotate(Tangent.xyz), Tangent.w);
    TexCoord = UV;
    MaterialIndex = SurfaceIndex;
    gl_Position = Params.ViewProjection * vec4(World, 1.0);
}
)";

constexpr std::string_view SurfaceGLSL = R"(
struct Pixel {
    vec3 WorldPos;
    vec2 UV;
    mat3 TBN;
    uint InstanceId;
};
struct Surface {
    vec3 Albedo;
    vec3 Normal;
    vec3 Emission;
    float AO;
    float Roughness;
    float Metallic;
};
)";

constexpr std::string_view EvaluateGLSL = R"(
// GGX normal distribution with Smith-Schlick masking and Schlick Fresnel.
vec3 Direct(Surface s, vec3 V, vec3 L) {
    const float pi = 3.14159265;
    float nv = max(dot(s.Normal, V), 0.0001);
    float nl = max(dot(s.Normal, L), 0.0);
    if (nl <= 0.0) return vec3(0.0);
    vec3 H = normalize(V + L);
    float nh = clamp(dot(s.Normal, H), 0.0, 1.0);
    float vh = clamp(dot(V, H), 0.0, 1.0);
    float a = s.Roughness * s.Roughness;
    float d = nh * nh * (a * a - 1.0) + 1.0;
    float D = a * a / (pi * d * d);
    float k = (s.Roughness + 1.0) * (s.Roughness + 1.0) * 0.125;
    float visibility = 0.25 / ((nv * (1.0 - k) + k) * (nl * (1.0 - k) + k));
    vec3 F0 = mix(vec3(0.04), s.Albedo, s.Metallic);
    vec3 F = F0 + (1.0 - F0) * pow(1.0 - vh, 5.0);
    vec3 diffuse = (1.0 - F) * (1.0 - s.Metallic) * s.Albedo / pi;
    return nl * (diffuse + D * visibility * F);
}

vec3 Evaluate(Surface s, vec3 world) {
    vec3 V = normalize(Params.EyeAmbient.xyz - world);
    vec3 delta = Params.Lamp.xyz - world;
    float distance2 = max(0.0001, dot(delta, delta));
    vec3 color = s.Emission + Params.EyeAmbient.w * s.AO * s.Albedo;
    color += Direct(s, V, normalize(Params.Sun.xyz)) * Params.Sun.w;
    color += Direct(s, V, delta * inversesqrt(distance2)) * (Params.Lamp.w / (1.0 + distance2));
    return color / (1.0 + color);
}
)";

constexpr std::string_view FragmentGLSL = R"(
layout(location=0) in vec3 World;
layout(location=1) in vec3 N;
layout(location=2) in vec4 T;
layout(location=3) in vec2 TexCoord;
layout(location=4) flat in uint MaterialIndex;
layout(location=0) out vec4 Color;

void main() {
    vec3 normal = normalize(N);
    vec3 tangent = normalize(T.xyz - normal * dot(normal, T.xyz));
    mat3 basis = mat3(tangent, cross(normal, tangent) * T.w, normal);
    Pixel mp = Pixel(World, TexCoord, basis, MaterialIndex);
    Surface s;
    ReadSurface(mp, s);
    Color = vec4(Evaluate(s, World), 1.0);
}
)";

FMaterialHash128 CodeHash(std::string_view Code, std::string_view Extra = {}) noexcept
{
    FMaterialHasher Hash;
    Hash.AppendText(Code);
    Hash.AppendText(Extra);
    return Hash.Finalize128();
}

MAHO_BEGIN_SHADER_PARAMETERS(FMeshGeometryParams)
    MAHO_VERTEX_BUFFER(0, Vertices)
    MAHO_VERTEX_BUFFER(1, Objects)
    MAHO_INDEX_BUFFER(Indices)
MAHO_END_SHADER_PARAMETERS()

struct FMeshFactory final : TMaterialVertexFactory<FMeshGeometryParams>
{
    std::string_view GetName() const noexcept override { return "PCForward.Mesh"; }
    std::string_view GetUsageTag() const noexcept override { return GetName(); }
    FMaterialHash128 GetCodeHash() const noexcept override
    {
        static const auto Hash = CodeHash(MeshGLSL, "Vertex48.Object36");
        return Hash;
    }

    void GetVertexInputLayout(FVertexInputLayout& Layout) const override
    {
        using F = ERHIVertexFormat;
        Layout.Bindings = {{0, sizeof(FVertex), false}, {1, sizeof(FObject), true}};
        Layout.Attributes = {
            {0, 0, F::Float3, offsetof(FVertex, Position)},
            {1, 0, F::Float3, offsetof(FVertex, Normal)},
            {2, 0, F::Float4, offsetof(FVertex, Tangent)},
            {3, 0, F::Float2, offsetof(FVertex, UV)},
            {4, 1, F::Float4, offsetof(FObject, PositionScale)},
            {5, 1, F::Float4, offsetof(FObject, Rotation)},
            {6, 1, F::UInt32, offsetof(FObject, Surface)}
        };
    }

    void EmitGlsl(EShaderStageType Stage, const FMaterialEmitContext&, std::string& Out) const override
    {
        Out = Stage == EShaderStageType::Vertex ? MeshGLSL : std::string_view{};
    }
};

struct FLitModel final : IMaterialShadingModel
{
    std::string_view GetName() const noexcept override { return "PCForward.Lit"; }
    FMaterialHash128 GetCodeHash() const noexcept override { return CodeHash(SurfaceGLSL, EvaluateGLSL); }
    void EmitLibraryGlsl(const FMaterialEmitContext&, std::string& Out) const override { Out = SurfaceGLSL; }
    void EmitEvaluateGlsl(const FMaterialEmitContext&, std::string& Out) const override { Out = EvaluateGLSL; }
};

const FMeshFactory Factory;
const FLitModel Model;

struct FOpaquePass final : IMaterialPassTemplate
{
    std::string_view GetName() const noexcept override { return FForwardFeature::PassName; }
    FMaterialHash128 GetCodeHash() const noexcept override { return CodeHash(VertexGLSL, FragmentGLSL); }

    bool ShouldCompile(const FMaterialAsset& Asset, const FMaterialStaticAnalysisResult&,
        const IMaterialVertexFactory& VF) const noexcept override
    {
        return Asset.Domain == "Surface" && Asset.ShadingModel == Model.GetName()
            && Asset.BlendMode == EMaterialBlendModeType::Opaque
            && VF.GetName() == Factory.GetName() && Asset.HasUsageTag(VF.GetUsageTag());
    }

    std::vector<EShaderStageType> GetRequiredStages(const FMaterialAsset&,
        const FMaterialStaticAnalysisResult&) const override
    {
        return {EShaderStageType::Vertex, EShaderStageType::Fragment};
    }

    FMaterialPassBindingLayout GetBindingLayout(const FMaterialAsset&,
        const IMaterialVertexFactory& VF, bool Bindless) const noexcept override
    {
        return FMaterialPassBindingLayout::FromParameters<FView>(VF, Bindless);
    }

    bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
        std::string& Out, std::string& Error) const override
    {
        if (!Ctx.bBindless)
        {
            Error = "PCForward requires Bindless";
            return false;
        }
        Out = Ctx.VersionHeaderGlsl + Ctx.StaticSwitchDefinesGlsl + Ctx.ParameterAbiGlsl;
        if (Stage == EShaderStageType::Vertex)
        {
            Out += Ctx.VertexFactoryGlsl;
            Out += VertexGLSL;
            return true;
        }
        if (Stage != EShaderStageType::Fragment) return false;
        std::string Lighting;
        Ctx.ShadingModel->EmitEvaluateGlsl(Ctx, Lighting);
        Out += Ctx.ShadingModelLibraryGlsl;
        Out += "\nvoid ReadSurface(in Pixel mp, out Surface s) {\n";
        Out += Ctx.FindWrappedCodeBlock("Surface");
        Out += "}\n";
        Out += Lighting;
        Out += FragmentGLSL;
        return true;
    }
};

const FOpaquePass Pass;

constexpr std::string_view DefaultSurfaceGLSL = R"(
    vec3 texel = MahoSampleTexture2D(PARAM_AlbedoMap, mp.UV).rgb;
    vec3 tangentNormal = MahoSampleTexture2D(PARAM_NormalMap, mp.UV).rgb * 2.0 - 1.0;
    tangentNormal.xy *= PARAM_NormalScale;
    vec3 orm = MahoSampleTexture2D(PARAM_OrmMap, mp.UV).rgb;
    s.Albedo = clamp(PARAM_BaseRoughness.rgb * PARAM_Tint.rgb * texel, 0.0, 1.0);
    s.Normal = normalize(mp.TBN * tangentNormal);
    s.Emission = PARAM_EmissionMetallic.rgb * PARAM_Tint.a;
    s.AO = orm.r;
    s.Roughness = clamp(PARAM_BaseRoughness.a * orm.g, 0.09, 1.0);
    s.Metallic = clamp(PARAM_EmissionMetallic.a * orm.b, 0.0, 1.0);
)";

FMaterialAsset BuildMaster(const std::string& Source, std::size_t Index)
{
    FMaterialAsset Master;
    Master.Name = "PCForward.Surface." + std::to_string(Index);
    Master.ShadingModel = Model.GetName();
    Master.UsageTags.emplace_back(Factory.GetUsageTag());
    Master.bTwoSided = true;
    using T = EMaterialParamType;
    Master.Params = {
        {"BaseRoughness", T::Float4}, {"EmissionMetallic", T::Float4},
        {"NormalScale", T::Float, EMaterialParamSpaceType::Uniform, {1, 0, 0, 0}},
        {"Tint", T::Float4, EMaterialParamSpaceType::CustomData},
        {"AlbedoMap", T::Texture2D}, {"NormalMap", T::Texture2D}, {"OrmMap", T::Texture2D}
    };
    Master.SetCodeBlock("Surface", Source);
    return Master;
}

FRHITextureDesc ColorTarget(FRHIExtent2D Extent)
{
    FRHITextureDesc Desc{};
    Desc.Width = Extent.Width;
    Desc.Height = Extent.Height;
    Desc.Format = FPolicy::ColorFormat;
    Desc.Usage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc | ERHITextureUsage::Sampled;
    Desc.DebugName = FForwardFeature::ColorName;
    return Desc;
}
} // namespace

const IMaterialPassTemplate& FForwardFeature::OpaqueTemplate() noexcept
{
    return Pass;
}

std::string_view FForwardFeature::StandardSurface() noexcept
{
    return DefaultSurfaceGLSL;
}

bool FForwardFeature::UpdateProgram(std::size_t Program, std::string Source)
{
    if (Program >= Masters.size() || Source.empty()) return false;
    if (Source == Scene.SurfacePrograms[Program]) return true;
    if (!Material->UpdateMaterial(Masters[Program], BuildMaster(Source, Program))) return false;
    Scene.SurfacePrograms[Program] = std::move(Source);
    return true;
}

FForwardFeature::FForwardFeature(FScene InScene) : Scene(std::move(InScene))
{
    if (Scene.SurfacePrograms.empty()) Scene.SurfacePrograms.emplace_back(StandardSurface());
    for (auto& Tex : Scene.Textures) Tex.Desc.DebugName = "PCForward.Bindless";
}

bool FForwardFeature::IsCompatible(const FResolvedRenderCaps& Caps) const noexcept
{
    return Caps.bBindlessActive && Caps.bReverseZ
        && Caps.ColorFormat == FPolicy::ColorFormat && Caps.DepthFormat == FPolicy::DepthFormat
        && Caps.EffectiveSampleCount == FPolicy::SampleCount;
}

bool FForwardFeature::ValidScene(const FRHICapabilities& Caps) const
{
    if (Scene.Objects.empty() || Scene.Objects.size() > UINT32_MAX
        || Scene.Indices.empty() || Scene.Indices.size() > UINT32_MAX || Scene.Indices.size() % 3
        || Scene.Surfaces.size() > UINT32_MAX) return false;
    for (const auto Index : Scene.Indices)
        if (Index >= Scene.Vertices.size()) return false;
    for (const auto& Object : Scene.Objects)
    {
        float Squared = 0;
        for (const float Component : Object.Rotation) Squared += Component * Component;
        if (Object.Surface >= Scene.Surfaces.size() || !(std::abs(Squared - 1.f) < 0.001f)
            || !(Object.PositionScale[3] > 0)) return false;
    }
    for (const auto& Surface : Scene.Surfaces)
        if (Surface.Program >= Scene.SurfacePrograms.size() || Scene.SurfacePrograms[Surface.Program].empty()
            || Surface.Albedo >= Scene.Textures.size() || Surface.Normal >= Scene.Textures.size()
            || Surface.OcclusionRoughnessMetallic >= Scene.Textures.size()) return false;
    for (const auto& Tex : Scene.Textures)
        if (!Tex.Handle.IsValid() || Tex.BindlessIndex >= Caps.MaxBindlessTextures
            || Tex.BindlessIndex > FMaterialTextureRef::KSlotMask
            || !Tex.Desc.HasValidUsage() || !Tex.Desc.Width || !Tex.Desc.Height || !Tex.Desc.MipLevels
            || Tex.Desc.Depth != 1 || Tex.Desc.Format == ERHIFormat::Unknown
            || IsIntegerColorFormat(Tex.Desc.Format) || IsDepthFormat(Tex.Desc.Format)
            || Tex.Desc.Dimension != ERHITextureDimension::Texture2D || Tex.Desc.ArrayLayers != 1
            || Tex.Desc.SampleCount != ERHISampleCount::Count1 || !HasFlag(Tex.Desc.Usage, ERHITextureUsage::Sampled))
            return false;
    return true;
}

bool FForwardFeature::OnAttach(const FRenderContext& Context)
{
    if (Material || !Context.RHI || !Context.RDG || !Context.Material || !Context.Caps
        || !Context.Material->IsGpuReady() || !IsCompatible(*Context.Caps)
        || !ValidScene(Context.Caps->Raw)) return false;
    Material = Context.Material;
    bReleased = false;
    try
    {
        if (CreateResources(Context)) return true;
    }
    catch (...)
    {
        OnDetach(Context);
        throw;
    }
    OnDetach(Context);
    return false;
}

bool FForwardFeature::CreateResources(const FRenderContext& Context)
{
    if (Context.RDG->HasRenderTarget(ColorName)) return false;
    bTarget = Context.RDG->CreateOrResizeRenderTarget(ColorName, ColorTarget(Context.CurrentExtent));
    if (!bTarget) return false;
    bFactory = Material->RegisterVertexFactory(&Factory);
    if (!bFactory) return false;
    bModel = Material->RegisterShadingModel(&Model);
    if (!bModel) return false;
    bPass = Material->RegisterPassTemplate(&OpaqueTemplate());
    if (!bPass) return false;
    // All surface programs share the same geometry and pass parameter ABI.
    bool NeedLayout = true;
    Masters.resize(Scene.SurfacePrograms.size());
    for (const auto& Surface : Scene.Surfaces)
    {
        auto& Master = Masters[Surface.Program];
        if (Master.IsValid()) continue;
        const auto Asset = BuildMaster(Scene.SurfacePrograms[Surface.Program], Surface.Program);
        if (NeedLayout)
        {
            const bool Bindless = Context.Caps->bBindlessActive;
            Bindings = Pass.GetBindingLayout(Asset, Factory, Bindless);
            const auto Fields = Bindings.GetParameterBindings();
            if (!Bindings.IsValid(Bindless) || Fields.size() != GetShaderFields<FView>().size()
                || Fields[1].Offset != Fields[0].Offset + offsetof(FView, EyeAmbient)
                || Fields[2].Offset != Fields[0].Offset + offsetof(FView, Sun)
                || Fields[3].Offset != Fields[0].Offset + offsetof(FView, Lamp)) return false;
            NeedLayout = false;
        }
        Master = Material->RegisterMaterial(Asset);
        if (!Master.IsValid()) return false;
    }

    const auto Packed = [&](std::uint32_t Texture)
    {
        return FMaterialTextureRef::Make(Scene.Textures[Texture].BindlessIndex).Packed;
    };
    Instances.reserve(Scene.Surfaces.size());
    std::vector<std::uint32_t> Slots;
    Slots.reserve(Scene.Surfaces.size());
    for (const auto& Surface : Scene.Surfaces)
    {
        FMaterialInstanceAsset Desc;
        Desc.Name = "Forward." + std::to_string(Instances.size());
        const auto Master = Masters[Surface.Program];
        Desc.ParentMaterial = Master;
        Desc.Vectors = {{"BaseRoughness", Surface.BaseRoughness}, {"EmissionMetallic", Surface.EmissionMetallic}};
        Desc.CustomData0 = {1, 1, 1, 1};
        Desc.Textures = {
            {"AlbedoMap", {}, Packed(Surface.Albedo)},
            {"NormalMap", {}, Packed(Surface.Normal)},
            {"OrmMap", {}, Packed(Surface.OcclusionRoughnessMetallic)}
        };
        auto Handle = Material->CreateInstance(Desc);
        if (!Handle.IsValid()) return false;
        Instances.push_back(Handle);
        const auto Slot = Material->GetInstanceIndex(Handle, Master);
        if (Slot == KMaterialInvalidSlot) return false;
        Slots.push_back(Slot);
    }

    // Store real material slots, never assume consecutive allocation or use
    // gl_InstanceIndex as an SSBO address. Preserve the CPU scene for reattach.
    Batches.resize(Masters.size());
    for (const auto& Object : Scene.Objects)
        ++Batches[Scene.Surfaces[Object.Surface].Program].Count;
    std::uint32_t Offset = 0;
    for (auto& Batch : Batches)
    {
        Batch.First = Offset;
        Offset += std::exchange(Batch.Count, 0u);
    }
    std::vector<FObject> Stream(Scene.Objects.size());
    for (const auto& Object : Scene.Objects)
    {
        auto& Batch = Batches[Scene.Surfaces[Object.Surface].Program];
        Batch.Representative = Instances[Object.Surface];
        auto& PackedObject = Stream[Batch.First + Batch.Count++];
        PackedObject = Object;
        PackedObject.Surface = Slots[Object.Surface];
    }
    std::erase_if(Batches, [](const FBatch& Batch) { return Batch.Count == 0; });
    using U = ERHIBufferUsage;
    const auto Host = ERHIMemoryUsage::CpuToGpu;
    const std::array Data{std::as_bytes(std::span(Scene.Vertices)),
        std::as_bytes(std::span(Stream)), std::as_bytes(std::span(Scene.Indices))};
    Descriptors[0] = {Data[0].size(), U::Vertex, Host, "PCForward.Vertices"};
    Descriptors[1] = {Data[1].size(), U::Vertex, Host, "PCForward.Objects"};
    Descriptors[2] = {Data[2].size(), U::Index, Host, "PCForward.Indices"};
    std::array<FRHIHostBufferWrite, 3> Writes{};
    for (std::size_t I = 0; I < Writes.size(); ++I)
    {
        Buffers[I] = Context.RHI->CreateBuffer(Descriptors[I]);
        if (!Buffers[I].IsValid()) return false;
        Writes[I] = {Buffers[I], Data[I]};
    }
    return Context.RHI->WriteHostBuffers(Writes);
}

bool FForwardFeature::IsReady() const
{
    if (!Material || Batches.empty()) return false;
    for (const auto& Batch : Batches)
        if (!Material->IsPermutationReady(Batch.Representative, Factory.GetName(), PassName)) return false;
    return true;
}

bool FForwardFeature::SetBaseRoughness(std::size_t Surface, const FVec4& Value)
{
    return Surface < Instances.size() && Material->SetInstanceVector(Instances[Surface], "BaseRoughness", Value);
}

bool FForwardFeature::SetAlbedo(std::size_t Surface, std::size_t Texture)
{
    return Surface < Instances.size() && Texture < Scene.Textures.size()
        && Material->SetInstanceTexture(Instances[Surface], "AlbedoMap",
            FMaterialTextureRef::Make(Scene.Textures[Texture].BindlessIndex));
}

bool FForwardFeature::SetNormalScale(std::size_t Surface, float Value)
{
    return Surface < Instances.size() && Material->SetInstanceScalar(Instances[Surface], "NormalScale", Value);
}

bool FForwardFeature::SetTint(std::size_t Surface, const FVec4& Tint)
{
    return Surface < Instances.size() && Material->SetInstanceCustomData(Instances[Surface], Tint, {}, {}, {});
}

void FForwardFeature::OnResize(const FRenderContext& Context, FRHIExtent2D Extent)
{
    if (!Context.RDG->CreateOrResizeRenderTarget(ColorName, ColorTarget(Extent)))
        throw std::runtime_error("PCForward color target resize failed");
}

void FForwardFeature::OnRecord(const FRenderFrameContext& Context)
{
    const auto& Snapshot = Context.Parameters;
    if (!Context.UserFrameData || !Snapshot.Revision || !Snapshot.Buffer.IsValid() || Batches.empty())
    {
        Context.RequestAbort();
        return;
    }
    auto& Graph = Context.Builder;
    const auto View = *static_cast<const FView*>(Context.UserFrameData);
    const auto Color = Graph.ImportRenderTarget(ColorName);
    FRHITextureDesc Depth{};
    Depth.Width = Context.TargetExtent.Width;
    Depth.Height = Context.TargetExtent.Height;
    Depth.Format = FPolicy::DepthFormat;
    Depth.Usage = ERHITextureUsage::DepthStencilAttachment;
    Depth.DebugName = "PCForward.Depth";
    FRDGRenderTargetBindingSlots Targets{};
    Targets[0] = {Color, ERHILoadOp::Clear, ERHIStoreOp::Store, {0, 0, 0, 0}};
    Targets.DepthStencil = {Graph.CreateTransientTexture(Depth), ERHILoadOp::Clear, ERHIStoreOp::DontCare, 0.f};

    // The framework captured this pair under one lock. It conditionally flushes
    // the same revision at slot admission, before this recording can execute.
    const auto& Constants = Snapshot.Constants;
    const auto Globals = Graph.CreateTransientBuffer({sizeof(Constants), ERHIBufferUsage::Uniform,
        ERHIMemoryUsage::CpuToGpu, "PCForward.Globals"}, std::as_bytes(std::span(&Constants, 1)));
    const auto Table = Graph.ImportExternalBuffer("PCForward.Parameters", Snapshot.Buffer, Snapshot.BufferDesc);
    using B = ERHIBufferState;
    const auto Mesh = Graph.ImportExternalBuffer(Descriptors[0].DebugName, Buffers[0], Descriptors[0], B::VertexInput);
    const auto Objects = Graph.ImportExternalBuffer(Descriptors[1].DebugName, Buffers[1], Descriptors[1], B::VertexInput);
    const auto Elements = Graph.ImportExternalBuffer(Descriptors[2].DebugName, Buffers[2], Descriptors[2], B::IndexInput);
    std::vector<FRDGTextureHandle> Reads;
    Reads.reserve(Scene.Textures.size());
    for (const auto& Tex : Scene.Textures)
        Reads.push_back(Graph.ImportExternalTexture(Tex.Desc.DebugName, Tex.Handle, Tex.Desc));

    const auto IndexCount = static_cast<std::uint32_t>(Scene.Indices.size());
    struct FDraw
    {
        FRHIPipelineHandle PSO;
        std::uint32_t First, Count;
    };
    const auto Setup = [&](IRDGPassBuilder& Builder, const FRHIRenderTargetLayout& Layout) -> FRDGExecuteFn
    {
        auto Geometry = Bindings.PrepareGeometry(Graph, Builder, Factory, FMeshGeometryParams{Mesh, Objects, Elements});
        if (!Geometry || !Builder.ReadBuffer(Globals, B::UniformRead)
            || !Builder.ReadBuffer(Table, B::ShaderRead)) return {};
        for (const auto Texture : Reads)
            if (!Builder.ReadTexture(Texture)) return {};

        // Resolve once per material program, independent of the number of
        // instances and textures. The scene selects its compilation policy explicitly.
        FMaterialPipelineTargetDesc Target{.Targets = Layout};
        Target.DepthCompareOp = ERHICompareOp::Greater;
        std::vector<FDraw> Draws;
        Draws.reserve(Batches.size());
        for (const auto& Batch : Batches)
        {
            const auto PSO = Material->GetGraphicsPipeline(Batch.Representative, Factory.GetName(), PassName, Target,
                Scene.PipelinePolicy);
            if (!PSO.IsValid()) return {};
            Draws.push_back({PSO, Batch.First, Batch.Count});
        }

        const auto UniformSlot = Bindings.MaterialGlobalsUboSlot, TableSlot = Bindings.MaterialParamSsboSlot;
        const auto ViewOffset = Bindings.GetParameterBindings().front().Offset;
        return [Geometry = std::move(Geometry), Draws = std::move(Draws), Globals, Table,
                UniformSlot, TableSlot, ViewOffset, View, IndexCount](const FRDGPassContext& Ctx)
        {
            auto& Cmd = Ctx.CommandList;
            for (const auto& Draw : Draws)
            {
                Cmd.BindPipeline(Draw.PSO);
                Geometry->Bind(Ctx);
                Cmd.BindUniformBuffer(UniformSlot, Ctx.GetRHIBuffer(Globals, B::UniformRead));
                Cmd.BindStorageBuffer(TableSlot, Ctx.GetRHIBuffer(Table, B::ShaderRead));
                Cmd.PushConstants(ViewOffset, std::as_bytes(std::span(&View, 1)));
                Cmd.DrawIndexed(IndexCount, Draw.Count, 0, 0, Draw.First);
            }
        };
    };
    if (!Graph.AddPass(PassName, Targets, Setup))
    {
        Context.RequestAbort();
        return;
    }
    Context.Blackboard->SetTexture(ColorName, Color);
}

void FForwardFeature::Reset() noexcept
{
    Buffers = {};
    Instances.clear();
    Masters.clear();
    Batches.clear();
    Material = nullptr;
    bFactory = bModel = bPass = bTarget = false;
}

void FForwardFeature::OnDeviceFault() noexcept
{
    // Service teardown owns the device now. The stateless templates have
    // program lifetime so they also survive this path through Material shutdown.
    Scene.Textures.clear(); // Bindless slots belong to the lost device.
    Reset();
}

void FForwardFeature::OnDetach(const FRenderContext& Context) noexcept
{
    // All template operations for this suite (including compilation checks)
    // are serialized on the driver. Always attempt the remaining cleanup steps.
    bReleased = true;
    const auto Release = [&](auto&& Operation)
    {
        try { if (!Operation()) bReleased = false; }
        catch (...) { bReleased = false; }
    };
    if (Buffers.front().IsValid()) Context.RHI->DestroyResources({}, Buffers);
    for (auto Instance : Instances) Release([&] { return Material->DestroyInstance(Instance); });
    for (auto Master : Masters) if (Master.IsValid()) Release([&] { return Material->UnregisterMaterial(Master); });
    if (bPass) Release([&] { return Material->UnregisterPassTemplate(PassName); });
    if (bModel) Release([&] { return Material->UnregisterShadingModel(Model.GetName()); });
    if (bFactory) Release([&] { return Material->UnregisterVertexFactory(Factory.GetName()); });
    if (bTarget) Release([&] { return Context.RDG->DestroyRenderTarget(ColorName); });
    Reset();
}

} // namespace Maho::PCForward
