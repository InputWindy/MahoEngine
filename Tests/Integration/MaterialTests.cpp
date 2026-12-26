// Comprehensive Material Mechanism Layer Integration Tests (CPU + Multi-Pipeline GPU).
// Covers:
//   1. Pure-CPU mode (no RHI): sandbox rejection (`layout(`, `void main`, `#version`, `#extension`,
//      `gl_FragColor`, bare `discard`, comments allowed), deterministic declaration-order-independent
//      frozen layout (`vec3` tight packing + Mat4 alignment + CustomData + StaticSwitch) & SHA-256 hash.
//   2. Reflect + Archive round-trip serialization (JSON + Binary MARC) for L0 Master & L2 Instance,
//      including forward-compatible `Dependencies` & `Extensions`.
//   3. `#line` diagnostic attribution back to authored `(Section, Line)` on real `shaderc` syntax errors.
//   4. L2 Instance inheritance chain (up to depth 8, cycle rejection), zero-recompile Uniform edits,
//      L3 CustomData updates, dynamic SSBO growth (`SsboResizeCount > 0`), and StaticSwitch recompilation.
//   5. Two-level DDC (memory + VFS disk): clear memory cache -> disk hit without re-running `shaderc`.
//   6. Multi-pipeline GPU rendering through ONE Material mechanism + ONE RDG:
//        (a) 2D / UI Sprite pipeline (custom 2D VF decoupled from IVertexFactory + `Unlit` + `UI.Main`)
//        (b) 3D Forward pipeline (3D VF + custom `SimpleLit` ShadingModel + `Forward3D.Main`, Depth+Color)
//        (c) 3D MRT Deferred G-Buffer pipeline (`Deferred3D.GBuffer` writing 2 MRT targets + readback)
//        (d) Compute Shading pipeline (`Compute.Shade` writing SSBO/output using MaterialParamSSBO)
//        (e) Zero-recompile instance parameter edit verified by GPU pixel readback (0 compile count bump)
//        (f) Seamless Hot-Reload (`UpdateMaterial`) preserving previous PSO during async compile then swapping
//        (g) Vulkan Validation Layer == 0 errors + clean reverse-order module shutdown.

#include <EntryPoint.h>
#include <Material/IMaterial.h>
#include <RHI/IRHI.h>
#if !defined(MAHO_TEST_MATERIAL_UPLOAD_RETRY)
#include <Archive/IArchive.h>
#include <Config/IConfig.h>
#include <Log/ILog.h>
#include <RDG/IRDG.h>
#include "IndexedTriangle.h"
#include <Reflect/IReflect.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <VFS/IVFS.h>
#endif
#include <semaphore>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <Runtime/Async/ThreadedServer.h>
namespace
{
using namespace Maho;
using namespace std::chrono_literals;

#define EXPECT(expr)                                                                               \
	do                                                                                             \
	{                                                                                              \
		if (!(expr))                                                                               \
		{                                                                                          \
			std::fprintf(stderr, "FAILED at %s:%d: %s\n", __FILE__, __LINE__, #expr);              \
			throw std::runtime_error(#expr);                                                       \
		}                                                                                          \
	} while (false)

#if defined(MAHO_TEST_MATERIAL_UPLOAD_RETRY)
// Dedicated fault-injection host. No renderer or shader compilation can consume
// the injected host-write failure before the material parameter buffer does.
class FMaterialTestEngine final : public FEngineBase
{
	int OnRun() override
	{
		auto Rhi = GetRHI();
		auto Mat = GetMaterialService();
		EXPECT(Rhi && Mat && Rhi->Initialize({}));
		FMaterialServiceConfig Config{};
		Config.bEnableAsyncCompile = Config.bEnableAsyncPsoCreate = false;
		EXPECT(Mat->Initialize(Config) && Mat->IsGpuReady());

		FMaterialAsset Master{};
		Master.Name = "M_UploadRetry";
		Master.SetCodeBlock("Surface", "surf.BaseColor = vec3(1.0);");
		FMaterialInstanceAsset Desc{};
		Desc.Name = "MI_UploadRetry";
		Desc.ParentMaterial = Mat->RegisterMaterial(Master);
		EXPECT(Desc.ParentMaterial.IsValid());
		const auto Instance = Mat->CreateInstance(Desc);
		EXPECT(Instance.IsValid());
		const FVec4 Expected{ 1.25f, -2.5f, 4.0f, 8.5f };
		EXPECT(Mat->SetInstanceCustomData(Instance, Expected, {}, {}, {}));

		EXPECT(Rhi->BeginFrameSlot(0));
		EXPECT(Mat->HasDirtyParameters(0));
		EXPECT(Mat->TryFlushDirtyParameters(0) == EMaterialFlushResult::Failed);
		EXPECT(Mat->HasDirtyParameters(0));
		EXPECT(Rhi->GetDeviceFault() == ERHIDeviceFault::None);
		// A clean slot would report Ready here. No parameter edit is allowed
		// between the failed attempt and the retry.
		EXPECT(Rhi->SubmitBatches(0, {}));
		EXPECT(Mat->TryFlushDirtyParameters(0) == EMaterialFlushResult::SlotBusy);
		EXPECT(Rhi->BeginFrameSlot(0));
		EXPECT(Mat->TryFlushDirtyParameters(0) == EMaterialFlushResult::Ready);
		EXPECT(!Mat->HasDirtyParameters(0));
		const auto Index = Mat->GetInstanceIndex(Instance);
		const auto Layout = Mat->GetGlobalConstants();
		EXPECT(Index < Layout.MaxInstances);
		const auto Offset = Layout.CustomDataOffsetWords * sizeof(std::uint32_t)
			+ Index * KMaterialCustomDataVec4Count * sizeof(FVec4);
		FVec4 Actual{};
		EXPECT(Rhi->ReadbackBuffer(Mat->GetMaterialParamSSBO(0),
			std::as_writable_bytes(std::span(&Actual, 1)), Offset));
		EXPECT(Actual == Expected);
		EXPECT(Rhi->SubmitBatches(0, {}));
		EXPECT(Mat->TryFlushDirtyParameters(0) == EMaterialFlushResult::Ready);
		EXPECT(Rhi->WaitIdle());
		Mat->Shutdown();
		EXPECT(Rhi->GetValidationErrorCount() == 0);
		Rhi->ShutdownDevice();
		return 0;
	}
};
#else

// ── Decoupled IVertexFactory (zero GLSL) ───────────────────────────────────────────────

class FRdgFullscreen2DVF final : public IVertexFactory
{
public:
	static constexpr int KTypeTag = 0;

	const void*      GetTypeId() const noexcept override { return &KTypeTag; }
	std::string_view GetName() const noexcept override { return "RdgFullscreen2D"; }
	bool             SupportsGeometry(const FMeshGeometry&, EVertexFactoryPassType) const noexcept override { return true; }
	bool             BuildInputLayout(const FMeshGeometry&, EVertexFactoryPassType, FVertexInputLayout& Out) const override
	{
		Out.Bindings.clear();
		Out.Attributes.clear();
		return true;
	}
	bool BindStreams(IRHIPassCommands&, const FMeshGeometry&, EVertexFactoryPassType) const override { return true; }
};

using Tests::FRdgMesh3DVF;

// ── Material Axis 1: Shader-side Vertex Factories (decoupled from RDG) ──────────────────────

class FMatSprite2DVF final : public IMaterialVertexFactory
{
public:
	std::string_view GetName() const noexcept override { return "Sprite2D"; }
	const void*      GetRdgTypeId() const noexcept override { return &FRdgFullscreen2DVF::KTypeTag; }
	std::string_view GetUsageTag() const noexcept override { return "Sprite2D"; }

	void GetVertexInputLayout(FVertexInputLayout& Out) const override
	{
		Out.Bindings.clear();
		Out.Attributes.clear();
	}

	void EmitGlsl(EShaderStageType Stage, const FMaterialEmitContext&, std::string& Out) const override
	{
		if (Stage == EShaderStageType::Vertex)
		{
			Out = R"(
void MahoFetchVertex(out vec4 outClipPos, out vec3 outWorldPos, out vec3 outNormal, out vec2 outUV0) {
    vec2 pos[3] = vec2[](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
    vec2 uv[3]  = vec2[](vec2(0.0, 0.0),   vec2(2.0, 0.0),  vec2(0.0, 2.0));
    outClipPos  = vec4(pos[gl_VertexIndex], 0.0, 1.0);
    outWorldPos = vec3(pos[gl_VertexIndex], 0.0);
    outNormal   = vec3(0.0, 0.0, 1.0);
    outUV0      = uv[gl_VertexIndex];
}
)";
		}
		else
		{
			Out.clear();
		}
	}

	FMaterialHash128 GetCodeHash() const noexcept override
	{
		FMaterialHasher H;
		H.AppendText("TestVF.Sprite2D.v1");
		return H.Finalize128();
	}
};

class FMatMesh3DVF final : public IMaterialVertexFactory
{
public:
	std::string_view GetName() const noexcept override { return "Mesh3D"; }
	const void*      GetRdgTypeId() const noexcept override { return &FRdgMesh3DVF::KTypeTag; }
	std::string_view GetUsageTag() const noexcept override { return "Mesh3D"; }

	void GetVertexInputLayout(FVertexInputLayout& Out) const override
	{
		FRdgMesh3DVF::Layout(Out);
	}

	void EmitGlsl(EShaderStageType Stage, const FMaterialEmitContext&, std::string& Out) const override
	{
		if (Stage == EShaderStageType::Vertex)
		{
			Out = R"(
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aUV0;
void MahoFetchVertex(out vec4 outClipPos, out vec3 outWorldPos, out vec3 outNormal, out vec2 outUV0) {
    outClipPos  = vec4(aPos, 1.0);
    outWorldPos = aPos;
    outNormal   = normalize(aNormal);
    outUV0      = aUV0;
}
)";
		}
		else
		{
			Out.clear();
		}
	}

	FMaterialHash128 GetCodeHash() const noexcept override
	{
		FMaterialHasher H;
		H.AppendText("TestVF.Mesh3D.v1");
		return H.Finalize128();
	}
};

// ── Material Axis 2: Custom 3D Lit Shading Model (registered externally) ────────────────────

class FSimpleLitShadingModel final : public IMaterialShadingModel
{
public:
	std::string_view GetName() const noexcept override { return "SimpleLit"; }

	void EmitLibraryGlsl(const FMaterialEmitContext&, std::string& Out) const override
	{
		Out = R"(
struct FMaterialPixelParams {
    vec3 WorldPos;
    vec3 WorldNormal;
    vec2 UV0;
    vec4 VertexColor;
    uint InstanceId;
};
struct FMaterialSurfaceOut {
    vec3  BaseColor;
    vec3  Emissive;
    vec3  Normal;
    float Roughness;
    float Metallic;
    float Opacity;
};
FMaterialSurfaceOut MahoDefaultSurface() {
    FMaterialSurfaceOut s;
    s.BaseColor = vec3(1.0);
    s.Emissive  = vec3(0.0);
    s.Normal    = vec3(0.0, 0.0, 1.0);
    s.Roughness = 0.5;
    s.Metallic  = 0.0;
    s.Opacity   = 1.0;
    return s;
}
)";
	}

	void EmitEvaluateGlsl(const FMaterialEmitContext&, std::string& Out) const override
	{
		Out = R"(
vec4 MahoEvaluateShading(in FMaterialSurfaceOut surf, in FMaterialPixelParams mp) {
    vec3 L = normalize(vec3(0.0, 0.0, 1.0));
    float ndl = max(dot(normalize(surf.Normal), L), 0.25);
    vec3 lit = surf.BaseColor * ndl + surf.Emissive;
    return vec4(lit, surf.Opacity);
}
)";
	}

	FMaterialHash128 GetCodeHash() const noexcept override
	{
		FMaterialHasher H;
		H.AppendText("TestShadingModel.SimpleLit.v1");
		return H.Finalize128();
	}
};

// ── Shared PushConstant block for test passes ───────────────────────────────────────────────

struct FTestMaterialPush
{
	std::uint32_t InstanceId = 0;
	std::uint32_t Pad[3]     = {};
};

// ── Material Axis 3: Four Pipeline Pass Templates ───────────────────────────────────────────

// (a) 2D / UI Main Pass (only admits Domain == "UI" or "Sprite2D" with VF "Sprite2D")
class FSprite2DPassTemplate final : public IMaterialPassTemplate
{
public:
	std::string_view GetName() const noexcept override { return "Sprite2D.Main"; }

	bool ShouldCompile(const FMaterialAsset& Master, const FMaterialStaticAnalysisResult&,
		const IMaterialVertexFactory& VF) const noexcept override
	{
		return (Master.Domain == "Sprite2D" || Master.Domain == "UI")
			&& VF.GetName() == "Sprite2D"
			&& Master.HasUsageTag(VF.GetUsageTag());
	}

	std::vector<EShaderStageType> GetRequiredStages(const FMaterialAsset&,
		const FMaterialStaticAnalysisResult&) const override
	{
		return { EShaderStageType::Vertex, EShaderStageType::Fragment };
	}

	FMaterialPassBindingLayout GetBindingLayout(const FMaterialAsset&, bool bBindless) const noexcept override
	{
		FMaterialPassBindingLayout L{};
		L.PushConstantBytes          = sizeof(FTestMaterialPush);
		L.UniformBindingCount        = 1u;
		L.SampledTextureBindingCount = bBindless ? 0u : 4u;
		L.StorageBufferBindingCount  = 1u;
		return L;
	}

	bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
		std::string& OutSource, std::string&) const override
	{
		std::string EvalGlsl;
		Ctx.ShadingModel->EmitEvaluateGlsl(Ctx, EvalGlsl);

		OutSource.clear();
		OutSource += Ctx.VersionHeaderGlsl;
		OutSource += Ctx.StaticSwitchDefinesGlsl;
		OutSource += "layout(push_constant) uniform MahoPush { uint InstanceId; uint Pad0; uint Pad1; uint Pad2; } uPush;\n";
		OutSource += Ctx.ParameterAbiGlsl;
		OutSource += Ctx.ShadingModelLibraryGlsl;
		OutSource += Ctx.VertexFactoryGlsl;

		if (Stage == EShaderStageType::Vertex)
		{
			OutSource += "layout(location = 0) out vec2 vUV0;\n";
			OutSource += "void main() {\n"
						 "    vec4 clipPos; vec3 wp; vec3 n; vec2 uv;\n"
						 "    MahoFetchVertex(clipPos, wp, n, uv);\n"
						 "    gl_Position = clipPos;\n"
						 "    vUV0 = uv;\n"
						 "}\n";
		}
		else
		{
			OutSource += "layout(location = 0) in vec2 vUV0;\n";
			OutSource += "layout(location = 0) out vec4 oColor;\n";
			OutSource += "void MahoSurface(in FMaterialPixelParams mp, inout FMaterialSurfaceOut surf) {\n";
			OutSource += std::string(Ctx.FindWrappedCodeBlock("Surface"));
			OutSource += "}\n";
			OutSource += EvalGlsl;
			OutSource += "void main() {\n"
						 "    FMaterialPixelParams mp;\n"
						 "    mp.WorldPos    = vec3(0.0);\n"
						 "    mp.WorldNormal = vec3(0.0, 0.0, 1.0);\n"
						 "    mp.UV0         = clamp(vUV0, 0.0, 1.0);\n"
						 "    mp.VertexColor = vec4(1.0);\n"
						 "    mp.InstanceId  = uPush.InstanceId;\n"
						 "    FMaterialSurfaceOut surf = MahoDefaultSurface();\n"
						 "    MahoSurface(mp, surf);\n"
						 "    oColor = MahoEvaluateShading(surf, mp);\n"
						 "}\n";
		}
		return true;
	}

	FMaterialHash128 GetCodeHash() const noexcept override
	{
		FMaterialHasher H;
		H.AppendText("TestPass.Sprite2D.Main.v1");
		return H.Finalize128();
	}
};

// (b) 3D Forward Main Pass (admits Domain == "Surface" with VF "Mesh3D")
class FForward3DPassTemplate : public IMaterialPassTemplate
{
public:
	std::string_view GetName() const noexcept override { return "Forward3D.Main"; }

	bool ShouldCompile(const FMaterialAsset& Master, const FMaterialStaticAnalysisResult&,
		const IMaterialVertexFactory& VF) const noexcept override
	{
		return Master.Domain == "Surface" && VF.GetName() == "Mesh3D"
			&& Master.HasUsageTag(VF.GetUsageTag());
	}

	std::vector<EShaderStageType> GetRequiredStages(const FMaterialAsset&,
		const FMaterialStaticAnalysisResult&) const override
	{
		return { EShaderStageType::Vertex, EShaderStageType::Fragment };
	}

	FMaterialPassBindingLayout GetBindingLayout(const FMaterialAsset&, bool bBindless) const noexcept override
	{
		FMaterialPassBindingLayout L{};
		L.PushConstantBytes          = sizeof(FTestMaterialPush);
		L.UniformBindingCount        = 1u;
		L.SampledTextureBindingCount = bBindless ? 0u : 4u;
		L.StorageBufferBindingCount  = 1u;
		return L;
	}

	bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
		std::string& OutSource, std::string&) const override
	{
		std::string EvalGlsl;
		Ctx.ShadingModel->EmitEvaluateGlsl(Ctx, EvalGlsl);

		OutSource.clear();
		OutSource += Ctx.VersionHeaderGlsl;
		OutSource += Ctx.StaticSwitchDefinesGlsl;
		OutSource += "layout(push_constant) uniform MahoPush { uint InstanceId; uint Pad0; uint Pad1; uint Pad2; } uPush;\n";
		OutSource += Ctx.ParameterAbiGlsl;
		OutSource += Ctx.ShadingModelLibraryGlsl;
		OutSource += Ctx.VertexFactoryGlsl;

		if (Stage == EShaderStageType::Vertex)
		{
			OutSource += "#undef MAHO_INSTANCE_ID\n"
						 "#define MAHO_INSTANCE_ID (mv.InstanceId)\n"
						 "struct FMaterialVertexParams { vec3 WorldPos; vec3 WorldNormal; vec2 UV0; uint InstanceId; };\n"
						 "vec3 MahoVertexOffset(in FMaterialVertexParams mv) {\n"
						 "    vec3 offset = vec3(0.0);\n";
			OutSource += std::string(Ctx.FindWrappedCodeBlock("VertexOffset"));
			OutSource += "    return offset;\n"
						 "}\n";
			OutSource += "layout(location = 0) out vec3 vWorldPos;\n";
			OutSource += "layout(location = 1) out vec3 vWorldNormal;\n";
			OutSource += "layout(location = 2) out vec2 vUV0;\n";
			OutSource += "void main() {\n"
						 "    vec4 clipPos; vec3 wp; vec3 n; vec2 uv;\n"
						 "    MahoFetchVertex(clipPos, wp, n, uv);\n"
						 "    FMaterialVertexParams mv;\n"
						 "    mv.WorldPos = wp; mv.WorldNormal = n; mv.UV0 = uv; mv.InstanceId = uPush.InstanceId;\n"
						 "    vec3 wpo = MahoVertexOffset(mv);\n"
						 "    gl_Position  = clipPos + vec4(wpo, 0.0);\n"
						 "    vWorldPos    = wp + wpo;\n"
						 "    vWorldNormal = n;\n"
						 "    vUV0         = uv;\n"
						 "}\n";
		}
		else
		{
			OutSource += "layout(location = 0) in vec3 vWorldPos;\n";
			OutSource += "layout(location = 1) in vec3 vWorldNormal;\n";
			OutSource += "layout(location = 2) in vec2 vUV0;\n";
			OutSource += "layout(location = 0) out vec4 oColor;\n";
			OutSource += "void MahoSurface(in FMaterialPixelParams mp, inout FMaterialSurfaceOut surf) {\n";
			OutSource += std::string(Ctx.FindWrappedCodeBlock("Surface"));
			OutSource += "}\n";
			OutSource += EvalGlsl;
			OutSource += "void main() {\n"
						 "    FMaterialPixelParams mp;\n"
						 "    mp.WorldPos    = vWorldPos;\n"
						 "    mp.WorldNormal = normalize(vWorldNormal);\n"
						 "    mp.UV0         = vUV0;\n"
						 "    mp.VertexColor = vec4(1.0);\n"
						 "    mp.InstanceId  = uPush.InstanceId;\n"
						 "    FMaterialSurfaceOut surf = MahoDefaultSurface();\n"
						 "    surf.Normal = mp.WorldNormal;\n"
						 "    MahoSurface(mp, surf);\n";
			if (Ctx.Master->BlendMode == EMaterialBlendModeType::Masked)
			{
				OutSource += "    if (surf.Opacity < MahoAlphaClipValue(mp.InstanceId)) discard;\n";
			}
			OutSource += "    oColor = MahoEvaluateShading(surf, mp);\n"
						 "}\n";
		}
		return true;
	}

	FMaterialHash128 GetCodeHash() const noexcept override
	{
		FMaterialHasher H;
		H.AppendText("TestPass.Forward3D.Main.v1");
		return H.Finalize128();
	}
};

// Matches Forward3D.Main's input and target layout, but draws a different fallback.
class FAlternateForwardPass final : public FForward3DPassTemplate
{
public:
	std::string_view GetName() const noexcept override { return "Forward3D.Alternate"; }

	bool EmitFallbackStageGlsl(EShaderStageType Stage, const FMaterialEmitContext&, std::string& Out) const override
	{
		if (Stage != EShaderStageType::Fragment) return false;
		Out = "#version 460\nlayout(location=0) out vec4 Color;\nvoid main(){Color=vec4(1,0,0,1);}\n";
		return true;
	}

	FMaterialHash128 GetCodeHash() const noexcept override
	{
		FMaterialHasher H;
		H.AppendText("TestPass.Forward3D.Alternate.v1");
		return H.Finalize128();
	}
};

// (c) 3D MRT Deferred G-Buffer Pass (2 Color RTs: RT0=Albedo/Roughness, RT1=Normal/Metallic; skips Translucent!)
class FDeferredGBufferPassTemplate final : public IMaterialPassTemplate
{
public:
	std::string_view GetName() const noexcept override { return "Deferred3D.GBuffer"; }

	bool ShouldCompile(const FMaterialAsset& Master, const FMaterialStaticAnalysisResult& Analysis,
		const IMaterialVertexFactory& VF) const noexcept override
	{
		return Master.Domain == "Surface" && !Analysis.bIsTranslucent && VF.GetName() == "Mesh3D"
			&& Master.HasUsageTag(VF.GetUsageTag());
	}

	std::vector<EShaderStageType> GetRequiredStages(const FMaterialAsset&,
		const FMaterialStaticAnalysisResult&) const override
	{
		return { EShaderStageType::Vertex, EShaderStageType::Fragment };
	}

	FMaterialPassBindingLayout GetBindingLayout(const FMaterialAsset&, bool bBindless) const noexcept override
	{
		FMaterialPassBindingLayout L{};
		L.PushConstantBytes          = sizeof(FTestMaterialPush);
		L.UniformBindingCount        = 1u;
		L.SampledTextureBindingCount = bBindless ? 0u : 4u;
		L.StorageBufferBindingCount  = 1u;
		return L;
	}

	bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
		std::string& OutSource, std::string&) const override
	{
		OutSource.clear();
		OutSource += Ctx.VersionHeaderGlsl;
		OutSource += Ctx.StaticSwitchDefinesGlsl;
		OutSource += "layout(push_constant) uniform MahoPush { uint InstanceId; uint Pad0; uint Pad1; uint Pad2; } uPush;\n";
		OutSource += Ctx.ParameterAbiGlsl;
		OutSource += Ctx.ShadingModelLibraryGlsl;
		OutSource += Ctx.VertexFactoryGlsl;

		if (Stage == EShaderStageType::Vertex)
		{
			OutSource += "layout(location = 0) out vec3 vWorldPos;\n";
			OutSource += "layout(location = 1) out vec3 vWorldNormal;\n";
			OutSource += "layout(location = 2) out vec2 vUV0;\n";
			OutSource += "void main() {\n"
						 "    vec4 clipPos; vec3 wp; vec3 n; vec2 uv;\n"
						 "    MahoFetchVertex(clipPos, wp, n, uv);\n"
						 "    gl_Position = clipPos; vWorldPos = wp; vWorldNormal = n; vUV0 = uv;\n"
						 "}\n";
		}
		else
		{
			OutSource += "layout(location = 0) in vec3 vWorldPos;\n";
			OutSource += "layout(location = 1) in vec3 vWorldNormal;\n";
			OutSource += "layout(location = 2) in vec2 vUV0;\n";
			OutSource += "layout(location = 0) out vec4 oGBuffer0;\n";
			OutSource += "layout(location = 1) out vec4 oGBuffer1;\n";
			OutSource += "void MahoSurface(in FMaterialPixelParams mp, inout FMaterialSurfaceOut surf) {\n";
			OutSource += std::string(Ctx.FindWrappedCodeBlock("Surface"));
			OutSource += "}\n";
			OutSource += "void main() {\n"
						 "    FMaterialPixelParams mp;\n"
						 "    mp.WorldPos = vWorldPos; mp.WorldNormal = normalize(vWorldNormal);\n"
						 "    mp.UV0 = vUV0; mp.VertexColor = vec4(1.0); mp.InstanceId = uPush.InstanceId;\n"
						 "    FMaterialSurfaceOut surf = MahoDefaultSurface();\n"
						 "    surf.Normal = mp.WorldNormal;\n"
						 "    MahoSurface(mp, surf);\n"
						 "    oGBuffer0 = vec4(surf.BaseColor, surf.Roughness);\n"
						 "    oGBuffer1 = vec4(surf.Normal * 0.5 + 0.5, surf.Metallic);\n"
						 "}\n";
		}
		return true;
	}

	FMaterialHash128 GetCodeHash() const noexcept override
	{
		FMaterialHasher H;
		H.AppendText("TestPass.Deferred3D.GBuffer.v1");
		return H.Finalize128();
	}
};

// (d) Compute Shading Pass (pure Compute stage reading MaterialParamSSBO & writing output SSBO)
class FComputeShadePassTemplate final : public IMaterialPassTemplate
{
public:
	std::string_view GetName() const noexcept override { return "Compute.Shade"; }

	bool ShouldCompile(const FMaterialAsset& Master, const FMaterialStaticAnalysisResult& Analysis,
		const IMaterialVertexFactory& VF) const noexcept override
	{
		return Master.Domain == "Surface" && !Analysis.bIsTranslucent && VF.GetName() == "Mesh3D";
	}

	std::vector<EShaderStageType> GetRequiredStages(const FMaterialAsset&,
		const FMaterialStaticAnalysisResult&) const override
	{
		return { EShaderStageType::Compute };
	}

	FMaterialPassBindingLayout GetBindingLayout(const FMaterialAsset&, bool bBindless) const noexcept override
	{
		// Deliberately place MaterialParamSSBO at logical slot 1 (Vulkan binding 13) and
		// output buffer at logical slot 0 (Vulkan binding 12) to prove ABI slots are configurable!
		FMaterialPassBindingLayout L{};
		L.PushConstantBytes          = sizeof(FTestMaterialPush);
		L.UniformBindingCount        = 1u;
		L.SampledTextureBindingCount = bBindless ? 0u : 6u;
		L.StorageBufferBindingCount  = 2u;
		L.MaterialParamSsboSlot      = 1u; // binding 13
		L.MaterialTextureBaseSlot    = 0u;
		L.MaterialTextureSlotCount   = 4u;
		L.MaterialCubeTextureSlot    = 4u; // binding 8
		L.MaterialArray2DTextureSlot = 5u; // binding 9
		return L;
	}

	bool EmitStageGlsl(EShaderStageType, const FMaterialEmitContext& Ctx,
		std::string& OutSource, std::string&) const override
	{
		std::string EvalGlsl;
		Ctx.ShadingModel->EmitEvaluateGlsl(Ctx, EvalGlsl);

		OutSource.clear();
		OutSource += Ctx.VersionHeaderGlsl;
		OutSource += Ctx.StaticSwitchDefinesGlsl;
		OutSource += "layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;\n";
		OutSource += "layout(push_constant) uniform MahoPush { uint InstanceId; uint Pad0; uint Pad1; uint Pad2; } uPush;\n";
		OutSource += Ctx.ParameterAbiGlsl;
		OutSource += "layout(std430, set = 0, binding = 12) writeonly buffer OutShadeBuf { vec4 ShadedOut[]; } uOut;\n";
		OutSource += Ctx.ShadingModelLibraryGlsl;
		OutSource += "void MahoSurface(in FMaterialPixelParams mp, inout FMaterialSurfaceOut surf) {\n";
		OutSource += std::string(Ctx.FindWrappedCodeBlock("Surface"));
		OutSource += "}\n";
		OutSource += EvalGlsl;
		OutSource += "void main() {\n"
					 "    FMaterialPixelParams mp;\n"
					 "    mp.WorldPos = vec3(0.0); mp.WorldNormal = vec3(0.0, 0.0, 1.0);\n"
					 "    mp.UV0 = vec2(0.5); mp.VertexColor = vec4(1.0); mp.InstanceId = uPush.InstanceId;\n"
					 "    FMaterialSurfaceOut surf = MahoDefaultSurface();\n"
					 "    MahoSurface(mp, surf);\n"
					 "    uOut.ShadedOut[gl_GlobalInvocationID.x] = MahoEvaluateShading(surf, mp);\n"
					 "}\n";
		return true;
	}

	FMaterialHash128 GetCodeHash() const noexcept override
	{
		FMaterialHasher H;
		H.AppendText("TestPass.Compute.Shade.v1");
		return H.Finalize128();
	}
};

// ── Test Engine Host ────────────────────────────────────────────────────────────────────────

void WaitUntilPermutationReady(IMaterialService& Mat, FMaterialInstanceHandle Inst,
	std::string_view Vf, std::string_view Pass)
{
	const auto Deadline = std::chrono::steady_clock::now() + 10s;
	while (!Mat.IsPermutationReady(Inst, Vf, Pass))
	{
		Mat.PumpAsyncCompilations();
		if (std::chrono::steady_clock::now() > Deadline)
		{
			throw std::runtime_error("Timed out waiting for material permutation compilation");
		}
		std::this_thread::sleep_for(2ms);
	}
}

class FMaterialTestEngine final : public FEngineBase
{
protected:
	int OnRun() override
	{
		auto Log = GetLog();
		if (Log)
		{
			Log->SetConsoleStream(ELogConsoleStreamType::None);
		}

		auto Mat = GetMaterialService();
		auto Vfs = GetVFS();
		auto Rhi = GetRHI();
		auto Rdg = GetRDGService();
		EXPECT(Mat && Vfs && Rhi && Rdg);

		// Mount an in-memory VFS at /Saved for disk-layer DDC testing.
		const FVFSMountHandle MemMount = Vfs->MountMemory("/Saved", 10);
		EXPECT(MemMount.IsValid());

		FMatSprite2DVF             SpriteVF;
		FMatMesh3DVF               Mesh3DVF;
		FSimpleLitShadingModel     SimpleLitModel;
		FSprite2DPassTemplate      SpritePass;
		FForward3DPassTemplate     ForwardPass;
		FAlternateForwardPass      AlternatePass;
		FDeferredGBufferPassTemplate GBufferPass;
		FComputeShadePassTemplate  ComputePass;

		// ═══════════════════════════════════════════════════════════════════════════════════
		// PHASE A: Pure-CPU tests BEFORE RHI device is initialized (`IsGpuReady() == false`)
		// ═══════════════════════════════════════════════════════════════════════════════════
		{
			FMaterialServiceConfig CpuCfg{};
			CpuCfg.InitialMaxInstances   = 4; // small on purpose to test dynamic growth!
			CpuCfg.InitialMaxParamVec4   = 16;
			CpuCfg.InitialMaxTextureRefs = 8;
			CpuCfg.bEnableAsyncCompile   = false;
			EXPECT(Mat->Initialize(CpuCfg));
			EXPECT(Mat->IsInitialized());
			EXPECT(!Mat->IsGpuReady() && !Mat->HasDirtyParameters(0));

			// Built-in Unlit shading model must be registered by default.
			EXPECT(Mat->FindShadingModel("Unlit") != nullptr);
			EXPECT(Mat->RegisterVertexFactory(&SpriteVF));
			EXPECT(Mat->RegisterVertexFactory(&Mesh3DVF));
			EXPECT(Mat->FindVertexFactoryByRdgType(&FRdgFullscreen2DVF::KTypeTag) == &SpriteVF);
			EXPECT(Mat->FindVertexFactoryByRdgType(&FRdgMesh3DVF::KTypeTag) == &Mesh3DVF);
			EXPECT(Mat->RegisterShadingModel(&SimpleLitModel));
			EXPECT(Mat->RegisterPassTemplate(&SpritePass));
			EXPECT(Mat->RegisterPassTemplate(&ForwardPass));
			EXPECT(Mat->RegisterPassTemplate(&GBufferPass));
			EXPECT(Mat->RegisterPassTemplate(&ComputePass));

			// 1. Sandbox rejection tests (all 6 forbidden constructs + comments allowed).
			const std::array<std::string_view, 6> ForbiddenSnippets = {
				"layout(binding = 0) uniform int x;",
				"void main() { surf.BaseColor = vec3(1.0); }",
				"#version 460\nsurf.BaseColor = vec3(1.0);",
				"#extension GL_ARB_gpu_shader5 : enable",
				"gl_FragColor = vec4(1.0);",
				"if (mp.UV0.x < 0.5) discard;",
			};
			for (std::string_view BadCode : ForbiddenSnippets)
			{
				FMaterialAsset BadMat{};
				BadMat.Name = "M_Bad";
				BadMat.SetCodeBlock("Surface", std::string("// ok line\n") + std::string(BadCode));
				FMaterialStaticAnalysisResult An{};
				FMaterialParamLayout          Ly{};
				FMaterialCompileDiagnostic    Dg{};
				EXPECT(!Mat->AnalyzeMaterial(BadMat, An, Ly, Dg));
				EXPECT(!Dg.bSuccess);
				EXPECT(Dg.Section == "Surface");
				EXPECT(Dg.Line == 2u);
			}

			// Comment mentioning `discard` and `layout(` must pass sandbox.
			{
				FMaterialAsset CommentMat{};
				CommentMat.Name = "M_CommentOk";
				CommentMat.SetCodeBlock("Surface",
					"// never use discard or layout( here\n"
					"/* void main() #version 460 */\n"
					"surf.BaseColor = vec3(0.2, 0.4, 0.6);\n");
				FMaterialStaticAnalysisResult An{};
				FMaterialParamLayout          Ly{};
				FMaterialCompileDiagnostic    Dg{};
				EXPECT(Mat->AnalyzeMaterial(CommentMat, An, Ly, Dg));
				EXPECT(Dg.bSuccess);
			}

			// 2. Declaration-order-independent frozen layout + SHA-256 hash.
			FMaterialAsset MatA{};
			MatA.Name         = "M_OrderTest";
			MatA.Domain       = "Surface";
			MatA.ShadingModel = "SimpleLit";
			MatA.UsageTags    = { "Mesh3D", "Sprite2D" };
			MatA.Params       = {
				{ "Tint",     EMaterialParamType::Float3, EMaterialParamSpaceType::Uniform, { 1, 0, 0, 1 } },
				{ "Scale",    EMaterialParamType::Float,  EMaterialParamSpaceType::Uniform, { 2, 0, 0, 1 } },
				{ "UseBoost", EMaterialParamType::Bool,   EMaterialParamSpaceType::StaticSwitch, {}, {}, {}, {}, {}, 0, false },
				{ "PerPlant", EMaterialParamType::Float4, EMaterialParamSpaceType::CustomData },
			};
			MatA.Extensions = { { "OutlineWidth", "0.02" }, { "LayerTag", "Stone" } };
			MatA.SetCodeBlock("Surface", "surf.BaseColor = PARAM_Tint * PARAM_Scale;");

			FMaterialAsset MatB = MatA;
			std::reverse(MatB.Params.begin(), MatB.Params.end());
			std::reverse(MatB.UsageTags.begin(), MatB.UsageTags.end());
			std::reverse(MatB.Extensions.begin(), MatB.Extensions.end());
			// Changing a Uniform default value must NOT change the canonical IR hash!
			MatB.Params.back().DefaultFloat4 = FVec4{ 0.1f, 0.2f, 0.3f, 1.0f };

			FMaterialStaticAnalysisResult AnA{}, AnB{};
			FMaterialParamLayout          LyA{}, LyB{};
			FMaterialCompileDiagnostic    DgA{}, DgB{};
			EXPECT(Mat->AnalyzeMaterial(MatA, AnA, LyA, DgA));
			EXPECT(Mat->AnalyzeMaterial(MatB, AnB, LyB, DgB));
			EXPECT(LyA.LayoutHash == LyB.LayoutHash);
			EXPECT(LyA.ParamVec4Count == 1u); // Float(1) + Float3(3) packed tightly into 1 vec4!
			EXPECT(Mat->ComputeMaterialContentHash(MatA) == Mat->ComputeMaterialContentHash(MatB));
			{
				FMaterialAsset Bad = MatA;
				Bad.Params.push_back({ "Tint", EMaterialParamType::Bool, EMaterialParamSpaceType::StaticSwitch });
				EXPECT(!Mat->AnalyzeMaterial(Bad, AnB, LyB, DgB));
				Bad.Params.pop_back();
				Bad.Params.push_back({ "A-B" });
				Bad.Params.push_back({ "A_B" });
				EXPECT(!Mat->RegisterMaterial(Bad, &DgB).IsValid());
				EXPECT(DgB.Message.find("PARAM_A_B") != std::string::npos);
			}

			// 3. Reflect + Archive JSON & Binary MARC round-trip for L0 Master & L2 Instance.
			{
				for (EMaterialCodecFormat Fmt : { EMaterialCodecFormat::Json, EMaterialCodecFormat::Binary })
				{
					std::vector<std::byte> Bytes;
					EXPECT(Mat->SerializeMaterialAsset(MatA, Fmt, Bytes));
					EXPECT(!Bytes.empty());
					FMaterialAsset Loaded{};
					EXPECT(Mat->DeserializeMaterialAsset(Loaded, Fmt, Bytes));
					EXPECT(Loaded.Name == MatA.Name);
					EXPECT(Loaded.Domain == MatA.Domain);
					EXPECT(Loaded.ShadingModel == MatA.ShadingModel);
					EXPECT(Loaded.Params.size() == MatA.Params.size());
					EXPECT(Loaded.Extensions.size() == MatA.Extensions.size());
					EXPECT(Mat->ComputeMaterialContentHash(Loaded) == Mat->ComputeMaterialContentHash(MatA));
				}

				FMaterialInstanceAsset InstAsset{};
				InstAsset.Name               = "MI_Rock";
				InstAsset.Guid               = { 0x11223344ull, 0x55667788ull };
				InstAsset.ParentMaterialGuid = { 0xAABBCCDDull, 0xEEFF0011ull };
				InstAsset.Scalars            = { { "Scale", 3.5f } };
				InstAsset.Vectors            = { { "Tint", FVec4{ 0.1f, 0.9f, 0.2f, 1.0f } } };
				FMat4 TestMat = FMat4::Identity();
				TestMat.At(3, 1) = 7.25f;
				InstAsset.Matrices           = { FMaterialMatrixOverride::FromMat4("ColorXform", TestMat) };
				InstAsset.CustomData0        = FVec4{ 1.0f, 2.0f, 3.0f, 4.0f };
				for (EMaterialCodecFormat Fmt : { EMaterialCodecFormat::Json, EMaterialCodecFormat::Binary })
				{
					std::vector<std::byte> Bytes;
					EXPECT(Mat->SerializeInstanceAsset(InstAsset, Fmt, Bytes));
					FMaterialInstanceAsset Loaded{};
					EXPECT(Mat->DeserializeInstanceAsset(Loaded, Fmt, Bytes));
					EXPECT(Loaded.Name == InstAsset.Name);
					EXPECT(Loaded.Guid == InstAsset.Guid);
					EXPECT(Loaded.Scalars.size() == 1u && std::fabs(Loaded.Scalars[0].Value - 3.5f) < 1e-5f);
					EXPECT(Loaded.Matrices.size() == 1u && std::fabs(Loaded.Matrices[0].ToMat4().At(3, 1) - 7.25f) < 1e-5f);
					EXPECT(std::fabs(Loaded.CustomData0.W - 4.0f) < 1e-5f);
				}

				// Verify Compute.Shade emits configurable SSBO binding 13 + Cube/Array2D helpers!
				std::string CompGlsl;
				FMaterialCompileDiagnostic CompDiag{};
				EXPECT(Mat->CompileCheck(MatA, "Mesh3D", "Compute.Shade", CompDiag,
					nullptr, nullptr, &CompGlsl, true));
				EXPECT(CompDiag.bSuccess);
				EXPECT(CompGlsl.find("binding = 13) readonly buffer MahoMaterialParamSSBO") != std::string::npos);
				EXPECT(CompGlsl.find("MahoSampleTextureCubeLod") != std::string::npos);
				EXPECT(CompGlsl.find("MahoSampleTexture2DArrayLod") != std::string::npos);
			}

			// 4. Real `shaderc` CompileCheck + `#line` error attribution back to `(Section="Surface", Line=3)`.
			{
				FMaterialAsset SyntaxErrMat{};
				SyntaxErrMat.Name         = "M_SyntaxErr";
				SyntaxErrMat.Domain       = "Surface";
				SyntaxErrMat.ShadingModel = "SimpleLit";
				SyntaxErrMat.SetCodeBlock("Surface",
					"vec3 a = vec3(1.0);\n"
					"vec3 b = a * 0.5;\n"
					"surf.BaseColor = undeclared_symbol_xyz;\n");
				FMaterialCompileDiagnostic Diag{};
				EXPECT(!Mat->CompileCheck(SyntaxErrMat, "Mesh3D", "Forward3D.Main", Diag));
				EXPECT(!Diag.bSuccess);
				EXPECT(Diag.Section == "Surface");
				EXPECT(Diag.Line == 3u);
				EXPECT(Diag.Message.find("undeclared_symbol_xyz") != std::string::npos
					|| Diag.RawCompilerLog.find("undeclared_symbol_xyz") != std::string::npos);
			}

			// 5. Dynamic SSBO capacity growth + Instance inheritance chain & cycle protection (pure CPU).
			{
				FMaterialHandle MasterH = Mat->RegisterMaterial(MatA);
				EXPECT(MasterH.IsValid());

				std::vector<FMaterialInstanceHandle> Created;
				for (int I = 0; I < 20; ++I)
				{
					FMaterialInstanceAsset D{};
					D.Name           = "MI_Grow_" + std::to_string(I);
					D.ParentMaterial = MasterH;
					FMaterialInstanceHandle H = Mat->CreateInstance(D);
					EXPECT(H.IsValid());
					Created.push_back(H);
				}
				EXPECT(Mat->GetStats().SsboResizeCount > 0u);
				EXPECT(Mat->GetStats().InstanceCapacity >= 20u);

				// Inheritance chain & cycle rejection
				FMaterialInstanceAsset ChildDesc{};
				ChildDesc.Name           = "MI_Child";
				ChildDesc.ParentInstance = Created[0];
				FMaterialInstanceHandle ChildH = Mat->CreateInstance(ChildDesc);
				EXPECT(ChildH.IsValid());

				// Reject self-cycle update
				FMaterialInstanceAsset CycleDesc{};
				CycleDesc.ParentInstance = ChildH;
				EXPECT(!Mat->UpdateInstance(Created[0], CycleDesc));

				EXPECT(Mat->DestroyInstance(ChildH));
				for (FMaterialInstanceHandle H : Created)
				{
					EXPECT(Mat->DestroyInstance(H));
				}

				// Pure-CPU Offline Cook PSO enumeration + JSON & Binary MARC round-trip
				// (`SpriteVF` and `SpritePass` are already registered in Phase A above)
				FMaterialAsset CookSprite{};
				CookSprite.Name         = "M_CookSprite";
				CookSprite.Guid         = { 0xCAFEBABE11223344ull, 0x5566778899AABBCCull };
				CookSprite.Domain       = "Sprite2D";
				CookSprite.ShadingModel = "Unlit";
				CookSprite.UsageTags    = { "Sprite2D" };
				CookSprite.Params       = {
					{ "HighQuality", EMaterialParamType::Bool, EMaterialParamSpaceType::StaticSwitch,
					  {}, {}, {}, {}, {}, 0, false },
				};
				CookSprite.SetCodeBlock("Surface", "surf.BaseColor = vec3(1.0);\n");
				FMaterialHandle CookSpriteH = Mat->RegisterMaterial(CookSprite);
				EXPECT(CookSpriteH.IsValid());

				FMaterialInstanceAsset CookHqDesc{};
				CookHqDesc.Name           = "MI_CookSpriteHQ";
				CookHqDesc.ParentMaterial = CookSpriteH;
				CookHqDesc.Bools          = { { "HighQuality", true } };
				FMaterialInstanceHandle CookHqInst = Mat->CreateInstance(CookHqDesc);
				EXPECT(CookHqInst.IsValid());

				FMaterialCookPassTarget CookTarget{};
				CookTarget.PassName               = "Sprite2D.Main";
				CookTarget.bCompute               = false;
				CookTarget.TargetDesc.ColorFormat = ERHIFormat::R8G8B8A8_UNorm;
				CookTarget.TargetDesc.bUsePerAttachmentBlend = true;
				CookTarget.TargetDesc.ColorBlendModes[0] = ERHIBlendModeType::Additive;
				CookTarget.TargetDesc.bStencilTest = true;
				CookTarget.TargetDesc.StencilFront.CompareOp = ERHICompareOp::Equal;
				CookTarget.TargetDesc.StencilFront.Reference = 7u;

				FMaterialPsoCollection Cooked{};
				Cooked.Name = "CpuOfflineCook";
				const std::size_t AddedRecipes = Mat->CollectCookPsoRecipes(
					std::span<const FMaterialCookPassTarget>(&CookTarget, 1u), Cooked);
				EXPECT(AddedRecipes == 2u); // Default + HighQuality=1 variant
				EXPECT(Cooked.Recipes.size() == 2u);
				// Deduplication on repeated collection
				EXPECT(Mat->CollectCookPsoRecipes(
					std::span<const FMaterialCookPassTarget>(&CookTarget, 1u), Cooked) == 0u);

				// JSON & Binary MARC serialization round-trip for FMaterialPsoCollection
				std::vector<std::byte> PsoJsonBytes;
				std::vector<std::byte> PsoBinBytes;
				EXPECT(Mat->SerializePsoCollection(Cooked, EMaterialCodecFormat::Json, PsoJsonBytes));
				EXPECT(Mat->SerializePsoCollection(Cooked, EMaterialCodecFormat::Binary, PsoBinBytes));
				EXPECT(!PsoJsonBytes.empty() && !PsoBinBytes.empty());

				FMaterialPsoCollection FromJson{};
				FMaterialPsoCollection FromBin{};
				EXPECT(Mat->DeserializePsoCollection(FromJson, EMaterialCodecFormat::Json, PsoJsonBytes));
				EXPECT(Mat->DeserializePsoCollection(FromBin, EMaterialCodecFormat::Binary, PsoBinBytes));
				EXPECT(FromJson.Name == "CpuOfflineCook" && FromJson.Recipes.size() == 2u);
				EXPECT(FromBin.Name == "CpuOfflineCook" && FromBin.Recipes.size() == 2u);
				EXPECT(FromJson.Recipes[0].ComputeRecipeId() == Cooked.Recipes[0].ComputeRecipeId());
				EXPECT(FromBin.Recipes[1].ComputeRecipeId() == Cooked.Recipes[1].ComputeRecipeId());
				for (auto* Collection : { &FromJson, &FromBin })
				{
					const auto Target = Collection->Recipes[0].TargetDesc.ToTargetDesc();
					EXPECT(Target.EffectiveColorCount() == 1u);
					EXPECT(Target.EffectiveColorFormat(0) == ERHIFormat::R8G8B8A8_UNorm);
					EXPECT(Target.bUsePerAttachmentBlend && Target.ColorBlendModes[0] == ERHIBlendModeType::Additive);
					auto Opaque = Collection->Recipes[0];
					Opaque.TargetDesc.ColorBlendModes[0] = static_cast<std::uint32_t>(ERHIBlendModeType::Opaque);
					EXPECT(Opaque.ComputeRecipeId() != Collection->Recipes[0].ComputeRecipeId());
				}
				EXPECT(FromBin.Recipes[0].TargetDesc.bStencilTest);
				EXPECT(FromBin.Recipes[0].TargetDesc.StencilFront.Reference == 7u);

				EXPECT(Mat->DestroyInstance(CookHqInst));
				EXPECT(Mat->UnregisterMaterial(CookSpriteH));
				EXPECT(Mat->UnregisterMaterial(MasterH));
			}

			// Cancellation must erase all jobs, including pending variants, and not poison re-registration.
			for (int Revision = 0; Revision < 10000; ++Revision)
			{
				MatA.Extensions[0].Value = std::to_string(Revision);
				auto H = Mat->RegisterMaterial(MatA);
				EXPECT(H.IsValid() && Mat->UnregisterMaterial(H));
			}
			Mat->PumpAsyncCompilations();
			FMaterialServiceInspectSnapshot Snapshot;
			Mat->GetInspectSnapshot(Snapshot);
			EXPECT(Snapshot.Jobs.empty() && !Snapshot.FailedJobCount && !Snapshot.PendingJobCount);
			EXPECT(Mat->UnregisterPassTemplate(GBufferPass.GetName()));
			EXPECT(Mat->UnregisterPassTemplate(ComputePass.GetName()));

			// Unregister may not acknowledge release between two stages of CompileCheck.
			struct FBlockedPass final : FForward3DPassTemplate
			{
				mutable std::binary_semaphore Entered{ 0 }, Resume{ 0 };
				mutable unsigned Calls = 0;
				bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
					std::string& Out, std::string& Error) const override
				{
					if (++Calls == 1)
					{
						Entered.release();
						if (!Resume.try_acquire_for(5s)) return false;
					}
					return FForward3DPassTemplate::EmitStageGlsl(Stage, Ctx, Out, Error);
				}
			} Blocked;
			EXPECT(Mat->UnregisterPassTemplate(ForwardPass.GetName()));
			EXPECT(Mat->RegisterPassTemplate(&Blocked));
			FThreadedServer Checker("MaterialTest");
			EXPECT(Checker.Initialize());
			bool Checked = false;
			EXPECT(Checker.TryPost([&Checked, MatA, Lease = GetMaterialService()]() mutable
			{
				FMaterialCompileDiagnostic Diagnostic;
				Checked = Lease && Lease->CompileCheck(MatA, "Mesh3D", "Forward3D.Main", Diagnostic,
					nullptr, nullptr, nullptr, false);
			}));
			EXPECT(Blocked.Entered.try_acquire_for(5s));
			const bool EarlyRelease = Mat->UnregisterPassTemplate(Blocked.GetName());
			Blocked.Resume.release();
			Checker.Shutdown();
			EXPECT(!EarlyRelease && Checked && Blocked.Calls == 2);
			EXPECT(Mat->UnregisterPassTemplate(Blocked.GetName()));

			// A changed implementation under the same name must not emit or cache for the old key.
			struct FRevisedPass final : FForward3DPassTemplate
			{
				mutable unsigned Calls = 0;
				FMaterialHash128 GetCodeHash() const noexcept override { return { 777, 9876 }; }
				bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
					std::string& Out, std::string& Error) const override
				{
					++Calls;
					if (!FForward3DPassTemplate::EmitStageGlsl(Stage, Ctx, Out, Error)) return false;
					if (Stage == EShaderStageType::Fragment)
						Out.insert(Out.rfind('}'), "oColor = vec4(0,0,1,1);");
					return true;
				}
			} Revised;
			EXPECT(Mat->RegisterPassTemplate(&ForwardPass));
			auto First = Mat->RegisterMaterial(MatA);
			FMaterialInstanceAsset Desc{};
			Desc.ParentMaterial = First;
			const auto Instance = Mat->CreateInstance(Desc);
			EXPECT(First.IsValid() && Instance.IsValid());
			EXPECT(Mat->UnregisterPassTemplate(ForwardPass.GetName()));
			EXPECT(Mat->RegisterPassTemplate(&Revised));
			Mat->PumpAsyncCompilations();
			EXPECT(Revised.Calls == 2 && Mat->GetStats().ShaderCompileCount == 1);
			EXPECT(Mat->IsPermutationReady(Instance, "Mesh3D", ForwardPass.GetName()));
			EXPECT(Mat->UnregisterPassTemplate(Revised.GetName()));
			EXPECT(!Mat->IsPermutationReady(Instance, "Mesh3D", ForwardPass.GetName()));
			EXPECT(Mat->RegisterPassTemplate(&ForwardPass));
			Mat->PumpAsyncCompilations();
			EXPECT(Mat->IsPermutationReady(Instance, "Mesh3D", ForwardPass.GetName()));
			EXPECT(Mat->GetStats().ShaderCompileCount == 2 && Mat->GetDdcHitCount() == 0);

			// Failures must settle and release their diagnostic on unregister.
			struct FFailedPass final : FForward3DPassTemplate
			{
				FMaterialHash128 GetCodeHash() const noexcept override { return { 999, 1234 }; }
				mutable bool bFailOnce = true;
				bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
					std::string& Out, std::string& Error) const override
				{
					if (!bFailOnce) return FForward3DPassTemplate::EmitStageGlsl(Stage, Ctx, Out, Error);
					bFailOnce = false;
					Error = "injected emission failure";
					return false;
				}
			} Failed;
			EXPECT(Mat->UnregisterPassTemplate(ForwardPass.GetName()));
			EXPECT(Mat->RegisterPassTemplate(&Failed));
			Mat->PumpAsyncCompilations();
			Mat->GetInspectSnapshot(Snapshot);
			EXPECT(Snapshot.Jobs.size() == 1 && Snapshot.FailedJobCount == 1 && !Snapshot.PendingJobCount);
			EXPECT(Mat->UpdateMaterial(First, MatA));
			Mat->PumpAsyncCompilations();
			EXPECT(Mat->IsPermutationReady(Instance, "Mesh3D", Failed.GetName()));
			EXPECT(Mat->UnregisterPassTemplate(Failed.GetName()));
			Mat->GetInspectSnapshot(Snapshot);
			EXPECT(Snapshot.Jobs.empty());

			// Reinitializing while a deep subtree exists must invalidate all old handles.
			auto Parent = Instance;
			for (unsigned Depth = 2; Depth <= KMaterialMaxInstanceDepth; ++Depth)
			{
				Desc.ParentInstance = Parent;
				Parent = Mat->CreateInstance(Desc);
				EXPECT(Parent.IsValid());
			}
			Desc.ParentInstance = Parent;
			EXPECT(!Mat->CreateInstance(Desc).IsValid());
			Desc.ParentInstance = {};
			const auto Other = Mat->CreateInstance(Desc);
			Desc.ParentInstance = Other;
			EXPECT(!Mat->UpdateInstance(Instance, Desc));
			Mat->Shutdown();
			EXPECT(!Mat->IsInitialized());
			EXPECT(Mat->Initialize(CpuCfg));
			Desc.ParentInstance = {};
			Desc.ParentMaterial = Mat->RegisterMaterial(MatA);
			const auto NewInstance = Mat->CreateInstance(Desc);
			EXPECT(NewInstance.IsValid() && NewInstance != Instance && Desc.ParentMaterial != First);
			EXPECT(!Mat->SetInstanceScalar(Instance, "Scale", 9.0f));
			EXPECT(!Mat->UnregisterMaterial(First));
			Mat->Shutdown();
		}

		// ═══════════════════════════════════════════════════════════════════════════════════
		// PHASE B: Full Multi-Pipeline GPU Verification (UI/2D + 3D Forward + 3D MRT + Compute)
		// ═══════════════════════════════════════════════════════════════════════════════════
		// All pipelines and device restarts below share one application tick.
		auto& Tasks = TaskSystem();
		EXPECT(Tasks.Advance(1).Frame == 1);
		const auto PrepareParameters = [&Mat](FRDGBuilder& Graph)
		{
			const auto Slot = Graph.GetSlot();
			if (Mat->HasDirtyParameters(Slot))
			{
				const auto Revision = Mat->GetParameterSnapshot(Slot).Revision;
				EXPECT(Graph.OnSlotReady([Service = &*Mat, Slot, Revision]
				{
					return Service->TryFlushDirtyParameters(Slot, Revision) == EMaterialFlushResult::Ready;
				}));
			}
		};
		{
			FRHIInitDesc RhiInit{};
			RhiInit.FramesInFlight      = 2;
			RhiInit.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
			EXPECT(Rhi->Initialize(std::move(RhiInit)));
			EXPECT(Rhi->IsInitialized());
			EXPECT(Rdg->Initialize(WorkerPool()));

			FMaterialServiceConfig GpuCfg{};
			GpuCfg.InitialMaxInstances   = 32;
			GpuCfg.InitialMaxParamVec4   = 256;
			GpuCfg.InitialMaxTextureRefs = 128;
			GpuCfg.DdcVirtualDirectory   = "/Saved/MaterialDDC";
			GpuCfg.bEnableAsyncCompile   = true;
			GpuCfg.bRecordPsoRecipes     = true;
			EXPECT(Mat->Initialize(GpuCfg));
			EXPECT(Mat->IsGpuReady());
			// Aborting before execution must leave the dirty upload pending.
			FRDGBuilder Cancelled(*Rdg);
			EXPECT(Cancelled);
			const auto CancelledSlot = Cancelled.GetSlot();
			EXPECT(Mat->HasDirtyParameters(CancelledSlot));
			PrepareParameters(Cancelled);
			Cancelled.Abort();
			EXPECT(Mat->HasDirtyParameters(CancelledSlot));

			// A rejected upload cancels the entire graph without advancing the GPU epoch.
			bool Attempted = false;
			FRDGBuilder Rejected(*Rdg);
			const auto RejectedSlot = Rejected.GetSlot();
			const auto Epoch = Rhi->GetCurrentFrameEpoch();
			EXPECT(Rejected && Mat->HasDirtyParameters(RejectedSlot));
			EXPECT(Rejected.OnSlotReady([Service = &*Mat, Invalid = Rhi->GetFramesInFlight(), &Attempted]
			{
				Attempted = true;
				return Service->TryFlushDirtyParameters(Invalid) == EMaterialFlushResult::Ready;
			}));
			EXPECT(!Attempted);
			const auto Execution = Rejected.Execute(Tasks);
			EXPECT(!Execution && !Execution.Task.IsValid() && Attempted);
			EXPECT(Rhi->GetCurrentFrameEpoch() == Epoch && Mat->HasDirtyParameters(RejectedSlot));
			EXPECT(!Mat->HasDirtyParameters(Rhi->GetFramesInFlight()));
			EXPECT(Mat->TryFlushDirtyParameters(Rhi->GetFramesInFlight()) == EMaterialFlushResult::Failed);
			EXPECT(!Mat->GetMaterialParamSSBO(Rhi->GetFramesInFlight()).IsValid());
			EXPECT(Rhi->BeginFrameSlot(1) && Rhi->SubmitBatches(1, {}));
			EXPECT(Mat->HasDirtyParameters(1));
			EXPECT(Mat->TryFlushDirtyParameters(1) == EMaterialFlushResult::SlotBusy);
			EXPECT(Mat->HasDirtyParameters(1));
			EXPECT(Rhi->BeginFrameSlot(1));
			EXPECT(Mat->TryFlushDirtyParameters(1) == EMaterialFlushResult::Ready);
			EXPECT(Rhi->SubmitBatches(1, {}));
			EXPECT(!Mat->HasDirtyParameters(1) && Mat->HasDirtyParameters(0));
			EXPECT(Mat->TryFlushDirtyParameters(1) == EMaterialFlushResult::Ready); // clean, no wait
			EXPECT(Rhi->WaitIdle());
			EXPECT(Mat->IsPsoRecordingEnabled());
			EXPECT(Mat->GetDefaultWhiteTexture().IsValid());
			EXPECT(Mat->GetDefaultBlackTexture().IsValid());
			EXPECT(Mat->GetDefaultNormalTexture().IsValid());
			EXPECT(Mat->GetDefaultOrmTexture().IsValid());

			// An upload scheduled against an old allocation must fail before clearing dirty ranges.
			// Verify both the replacement data and inherited values through the actual GPU buffer.
			{
				FMaterialAsset Asset{};
				Asset.Name = "Resize";
				Asset.Params = { { "S", EMaterialParamType::Float, EMaterialParamSpaceType::Uniform,
					{ 0.1f, 0, 0, 1 } } };
				Asset.SetCodeBlock("Surface", "surf.BaseColor = vec3(PARAM_S);");
				FMaterialInstanceAsset Desc{};
				Desc.ParentMaterial = Mat->RegisterMaterial(Asset);
				const auto Parent = Mat->CreateInstance(Desc);
				EXPECT(Parent.IsValid());
				auto ReadScalar = [&](FMaterialInstanceHandle Handle)
				{
					const auto Snapshot = Mat->GetParameterSnapshot(0);
					EXPECT(Snapshot.Buffer.IsValid() && Snapshot.Revision != 0);
					EXPECT(Rhi->BeginFrameSlot(0));
					EXPECT(Mat->TryFlushDirtyParameters(0, Snapshot.Revision) == EMaterialFlushResult::Ready);
					FMaterialGpuHeader Header{};
					EXPECT(Rhi->ReadbackBuffer(Snapshot.Buffer, std::as_writable_bytes(std::span(&Header, 1)),
						4u * Snapshot.Constants.HeaderOffsetWords + Mat->GetInstanceIndex(Handle) * sizeof(Header)));
					float Value = 0;
					EXPECT(Rhi->ReadbackBuffer(Snapshot.Buffer, std::as_writable_bytes(std::span(&Value, 1)),
						4u * Snapshot.Constants.ParamDataOffsetWords + Header.ParamVec4Offset * sizeof(FVec4)));
					EXPECT(Rhi->SubmitBatches(0, {}));
					return Value;
				};
				EXPECT(ReadScalar(Parent) == 0.1f);
				EXPECT(Mat->SetInstanceScalar(Parent, "S", 0.75f));
				const auto Captured = Mat->GetParameterSnapshot(0);
				std::vector<FMaterialInstanceHandle> Extra;
				for (unsigned I = 0; I < Captured.Constants.MaxInstances; ++I)
				{
					Extra.push_back(Mat->CreateInstance(Desc));
					EXPECT(Extra.back().IsValid());
				}
				const auto Resized = Mat->GetParameterSnapshot(0);
				EXPECT(Resized.Revision != Captured.Revision && Resized.Buffer != Captured.Buffer);
				EXPECT(Mat->TryFlushDirtyParameters(0, Captured.Revision) == EMaterialFlushResult::StaleSnapshot);
				EXPECT(Mat->HasDirtyParameters(0));
				EXPECT(ReadScalar(Parent) == 0.75f);
				Desc.ParentInstance = Parent;
				const auto Child = Mat->CreateInstance(Desc);
				EXPECT(ReadScalar(Child) == 0.75f);
				Desc.ParentInstance = {};
				EXPECT(Mat->UpdateInstance(Child, Desc));
				EXPECT(ReadScalar(Child) == 0.1f);
				Desc.ParentInstance = Parent;
				EXPECT(Mat->UpdateInstance(Child, Desc));
				EXPECT(Mat->SetInstanceScalar(Parent, "S", 0.8f));
				EXPECT(ReadScalar(Child) == 0.8f);
				EXPECT(Mat->DestroyInstance(Parent));
				EXPECT(ReadScalar(Child) == 0.1f);
				EXPECT(Mat->DestroyInstance(Child));
				for (auto Instance : Extra) EXPECT(Mat->DestroyInstance(Instance));
				EXPECT(Mat->UnregisterMaterial(Desc.ParentMaterial));
				EXPECT(Rhi->WaitIdle());
			}

			EXPECT(Mat->RegisterVertexFactory(&SpriteVF));
			EXPECT(Mat->RegisterVertexFactory(&Mesh3DVF));
			EXPECT(Mat->RegisterShadingModel(&SimpleLitModel));
			EXPECT(Mat->RegisterPassTemplate(&SpritePass));
			EXPECT(Mat->RegisterPassTemplate(&ForwardPass));
			EXPECT(Mat->RegisterPassTemplate(&GBufferPass));
			EXPECT(Mat->RegisterPassTemplate(&ComputePass));

			// Create a UBO holding `FMaterialGlobalConstants` (32 bytes, binding 0).
			FRHIBufferDesc UboDesc{};
			UboDesc.SizeBytes = sizeof(FMaterialGlobalConstants);
			UboDesc.Usage     = ERHIBufferUsage::Uniform | ERHIBufferUsage::TransferDst;
			UboDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
			UboDesc.DebugName = "MaterialGlobalsUBO";
			FRHIBufferHandle GlobalsUbo = Rhi->CreateBuffer(UboDesc);
			EXPECT(GlobalsUbo.IsValid());

			auto SyncGlobalsUbo = [&]()
			{
				const FMaterialGlobalConstants G = Mat->GetGlobalConstants();
				EXPECT(G.LayoutMagic == KMaterialLayoutMagic);
				EXPECT(Rhi->WriteHostBuffer(GlobalsUbo, std::as_bytes(std::span(&G, 1u)), 0u));
			};

			const FRdgMesh3DVF RdgMeshVF;

			// ── (a) 2D / UI Material (`Domain="Sprite2D"`, `ShadingModel="Unlit"`) ─────────
			FMaterialAsset SpriteMat{};
			SpriteMat.Name         = "M_UiCard";
			SpriteMat.Guid         = { 0x1000000000000001ull, 0x2000000000000001ull };
			SpriteMat.Domain       = "Sprite2D";
			SpriteMat.ShadingModel = "Unlit";
			SpriteMat.bTwoSided    = true;
			SpriteMat.bDepthTest   = false;
			SpriteMat.bDepthWrite  = false;
			SpriteMat.UsageTags    = { "Sprite2D" };
			SpriteMat.Params       = {
				{ "Tint", EMaterialParamType::Float4, EMaterialParamSpaceType::Uniform, { 0.8f, 0.2f, 0.1f, 1.0f } },
			};
			SpriteMat.SetCodeBlock("Surface",
				"vec4 t = PARAM_Tint;\n"
				"surf.BaseColor = t.rgb;\n"
				"surf.Opacity   = t.a;\n");
			FMaterialHandle SpriteMaster = Mat->RegisterMaterial(SpriteMat);
			EXPECT(SpriteMaster.IsValid());

			FMaterialInstanceAsset SpriteInstDesc{};
			SpriteInstDesc.Name           = "MI_UiCard";
			SpriteInstDesc.ParentMaterial = SpriteMaster;
			FMaterialInstanceHandle SpriteInst = Mat->CreateInstance(SpriteInstDesc);
			EXPECT(SpriteInst.IsValid());

			// ── (b) 3D Surface Material (`Domain="Surface"`, `ShadingModel="SimpleLit"`) ──
			// Runs across THREE passes simultaneously: Forward3D, Deferred3D MRT GBuffer, Compute Shade!
			FMaterialAsset SurfaceMat{};
			SurfaceMat.Name         = "M_Surface3D";
			SurfaceMat.Guid         = { 0x1000000000000002ull, 0x2000000000000002ull };
			SurfaceMat.Domain       = "Surface";
			SurfaceMat.ShadingModel = "SimpleLit";
			SurfaceMat.bTwoSided    = true;
			SurfaceMat.UsageTags    = { "Mesh3D" };
			FMaterialParamDesc ColorXformParam{};
			ColorXformParam.Name      = "ColorXform";
			ColorXformParam.Type      = EMaterialParamType::Mat4;
			ColorXformParam.SpaceType = EMaterialParamSpaceType::Uniform;
			ColorXformParam.SetDefaultMatrix(FMat4::Identity());

			SurfaceMat.Params = {
				{ "Albedo",      EMaterialParamType::Float3, EMaterialParamSpaceType::Uniform, { 0.2f, 0.8f, 0.4f, 1.0f } },
				{ "Roughness",   EMaterialParamType::Float,  EMaterialParamSpaceType::Uniform, { 0.6f, 0.0f, 0.0f, 1.0f } },
				{ "Metallic",    EMaterialParamType::Float,  EMaterialParamSpaceType::Uniform, { 0.25f, 0.0f, 0.0f, 1.0f } },
				{ "WpoShift",    EMaterialParamType::Float3, EMaterialParamSpaceType::Uniform, { 0.0f, 0.0f, 0.0f, 0.0f } },
				ColorXformParam,
				{ "BoostMode",   EMaterialParamType::Bool,   EMaterialParamSpaceType::StaticSwitch, {}, {}, {}, {}, {}, 0, false },
				{ "QualityTier", EMaterialParamType::Int,    EMaterialParamSpaceType::StaticSwitch, {}, {}, {}, {}, {}, 0, false },
			};
			// VertexOffset block directly uses `PARAM_WpoShift` with `mv` (proves stage-agnostic MAHO_INSTANCE_ID!)
			SurfaceMat.SetCodeBlock("VertexOffset",
				"offset = PARAM_WpoShift;\n");
			SurfaceMat.SetCodeBlock("Surface",
				"vec3 col = (PARAM_ColorXform * vec4(PARAM_Albedo, 1.0)).rgb;\n"
				"#if STATIC_BoostMode\n"
				"col = vec3(1.0, 1.0, 0.0);\n"
				"#elif STATIC_QualityTier == 2\n"
				"col = vec3(0.0, 1.0, 1.0);\n"
				"#endif\n"
				"surf.BaseColor = col;\n"
				"surf.Roughness = PARAM_Roughness;\n"
				"surf.Metallic  = PARAM_Metallic;\n");
			FMaterialHandle SurfaceMaster = Mat->RegisterMaterial(SurfaceMat);
			EXPECT(SurfaceMaster.IsValid());

			FMaterialInstanceAsset SurfInstDesc{};
			SurfInstDesc.Name           = "MI_Surface3D";
			SurfInstDesc.ParentMaterial = SurfaceMaster;
			FMaterialInstanceHandle SurfInst = Mat->CreateInstance(SurfInstDesc);
			EXPECT(SurfInst.IsValid());

			// Wait for async compilation of all 4 permutations (1 Sprite2D + 3 Surface3D passes).
			WaitUntilPermutationReady(*Mat, SpriteInst, "Sprite2D", "Sprite2D.Main");
			WaitUntilPermutationReady(*Mat, SurfInst, "Mesh3D", "Forward3D.Main");
			WaitUntilPermutationReady(*Mat, SurfInst, "Mesh3D", "Deferred3D.GBuffer");
			WaitUntilPermutationReady(*Mat, SurfInst, "Mesh3D", "Compute.Shade");

			// Verify pruning: SpriteMat must NOT produce a Forward3D PSO; Translucent must NOT produce GBuffer.
			{
				FMaterialPipelineTargetDesc T{};
				T.ColorFormat = ERHIFormat::R8G8B8A8_UNorm;
				EXPECT(!Mat->GetOrFallbackGraphicsPipeline(SpriteInst, "Mesh3D", "Forward3D.Main", T).IsValid());
			}

			// Create offscreen output RTs + Depth + Compute SSBO.
			auto MakeColorRt = [&](const char* Name)
			{
				FRHITextureDesc D{};
				D.Width     = 32;
				D.Height    = 32;
				D.Format    = ERHIFormat::R8G8B8A8_UNorm;
				D.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc | ERHITextureUsage::Sampled;
				D.DebugName = Name;
				return Rhi->CreateTexture(D);
			};
			FRHITextureHandle RtSprite   = MakeColorRt("MatTest.RtSprite");
			FRHITextureHandle RtForward  = MakeColorRt("MatTest.RtForward");
			FRHITextureHandle RtGBuf0    = MakeColorRt("MatTest.RtGBuf0");
			FRHITextureHandle RtGBuf1    = MakeColorRt("MatTest.RtGBuf1");
			FRHITextureDesc   DepthDesc{};
			DepthDesc.Width     = 32;
			DepthDesc.Height    = 32;
			DepthDesc.Format    = ERHIFormat::D32_SFloat;
			DepthDesc.Usage     = ERHITextureUsage::DepthStencilAttachment;
			DepthDesc.DebugName = "MatTest.Depth";
			FRHITextureHandle DepthTex = Rhi->CreateTexture(DepthDesc);

			FRHIBufferDesc CompOutDesc{};
			CompOutDesc.SizeBytes = sizeof(FVec4) * 4u;
			CompOutDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc;
			CompOutDesc.Memory    = ERHIMemoryUsage::GpuOnly;
			CompOutDesc.DebugName = "MatTest.ComputeOut";
			FRHIBufferHandle CompOutBuf = Rhi->CreateBuffer(CompOutDesc);
			EXPECT(RtSprite.IsValid() && RtForward.IsValid() && RtGBuf0.IsValid() && RtGBuf1.IsValid()
				&& DepthTex.IsValid() && CompOutBuf.IsValid());

			auto RenderAllFourPipelines = [&](FMaterialInstanceHandle ActiveSurfInst)
			{
				Mat->PumpAsyncCompilations();
				SyncGlobalsUbo();

				FMaterialPipelineTargetDesc SpriteTarget{};
				SpriteTarget.ColorFormat    = ERHIFormat::R8G8B8A8_UNorm;
				SpriteTarget.DepthFormat    = ERHIFormat::Unknown;
				SpriteTarget.bOverrideDepth = true;
				SpriteTarget.bDepthTest     = false;
				SpriteTarget.bDepthWrite    = false;
				const FRHIPipelineHandle PsoSprite = Mat->GetOrFallbackGraphicsPipeline(
					SpriteInst, "Sprite2D", "Sprite2D.Main", SpriteTarget);

				FMaterialPipelineTargetDesc ForwardTarget{};
				ForwardTarget.ColorFormat    = ERHIFormat::R8G8B8A8_UNorm;
				ForwardTarget.DepthFormat    = ERHIFormat::D32_SFloat;
				ForwardTarget.DepthCompareOp = ERHICompareOp::GreaterOrEqual;
				const FRHIPipelineHandle PsoForward = Mat->GetOrFallbackGraphicsPipeline(
					ActiveSurfInst, "Mesh3D", "Forward3D.Main", ForwardTarget);

				FMaterialPipelineTargetDesc GBufferTarget{};
				GBufferTarget.ColorAttachmentCount = 2u;
				GBufferTarget.ColorFormats[0]      = ERHIFormat::R8G8B8A8_UNorm;
				GBufferTarget.ColorFormats[1]      = ERHIFormat::R8G8B8A8_UNorm;
				GBufferTarget.DepthFormat          = ERHIFormat::D32_SFloat;
				GBufferTarget.DepthCompareOp       = ERHICompareOp::GreaterOrEqual;
				const FRHIPipelineHandle PsoGBuffer = Mat->GetOrFallbackGraphicsPipeline(
					ActiveSurfInst, "Mesh3D", "Deferred3D.GBuffer", GBufferTarget);

				const FRHIComputePipelineHandle PsoCompute = Mat->GetOrFallbackComputePipeline(
					ActiveSurfInst, "Mesh3D", "Compute.Shade");

				EXPECT(PsoSprite.IsValid() && PsoForward.IsValid() && PsoGBuffer.IsValid() && PsoCompute.IsValid());

				const FTestMaterialPush PushSprite{ Mat->GetInstanceIndex(SpriteInst), {} };
				const FTestMaterialPush PushSurf{ Mat->GetInstanceIndex(ActiveSurfInst), {} };
				const FRHITextureHandle DefWhite = Mat->GetDefaultWhiteTexture();
				const bool              bBindlessDev = Rhi->GetCapabilities().bBindless;

				{
					FRDGBuilder Graph(*Rdg);
					EXPECT(Graph);
					const auto Slot = Graph.GetSlot();
					const FRHIBufferHandle MatSsbo = Mat->GetMaterialParamSSBO(Slot);
					EXPECT(MatSsbo.IsValid());
					PrepareParameters(Graph);

					FRHITextureDesc ColorRtDesc{};
					ColorRtDesc.Width  = 32;
					ColorRtDesc.Height = 32;
					ColorRtDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
					ColorRtDesc.Usage  = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc | ERHITextureUsage::Sampled;

					const auto hSprite = Graph.ImportExternalTexture("RtSprite", RtSprite, ColorRtDesc, ERHITextureState::Undefined);
					const auto hFwd    = Graph.ImportExternalTexture("RtForward", RtForward, ColorRtDesc, ERHITextureState::Undefined);
					const auto hGB0    = Graph.ImportExternalTexture("RtGBuf0", RtGBuf0, ColorRtDesc, ERHITextureState::Undefined);
					const auto hGB1    = Graph.ImportExternalTexture("RtGBuf1", RtGBuf1, ColorRtDesc, ERHITextureState::Undefined);
					const auto hDepth  = Graph.ImportExternalTexture("Depth", DepthTex, DepthDesc, ERHITextureState::Undefined);
					const auto hComp   = Graph.ImportExternalBuffer("CompOut", CompOutBuf, CompOutDesc, ERHIBufferState::Undefined);

					// 2D / UI Sprite
					EXPECT(Graph.AddPass("Mat.Sprite2D",
						[=](IRDGPassBuilder& B) -> FRDGExecuteFn
						{
							EXPECT(B.WriteTexture(hSprite, ERHITextureState::ColorAttachment));
							return [=](const FRDGPassContext& Ctx)
							{
								IRHIPassCommands& Cmd = Ctx.CommandList;
								FRHIRenderingColorAttachment CA{};
								CA.Texture = RtSprite; CA.LoadOp = ERHILoadOp::Clear; CA.StoreOp = ERHIStoreOp::Store;
								FRHIRenderingInfo Info{};
								Info.RenderArea = { 32, 32 }; Info.ColorAttachments = std::span(&CA, 1u);
								Cmd.BeginRendering(Info);
								Cmd.SetViewport(0, 0, 32, 32); Cmd.SetScissor(0, 0, 32, 32);
								Cmd.BindPipeline(PsoSprite);
								Cmd.BindUniformBuffer(0, GlobalsUbo);
								Cmd.BindStorageBuffer(0, MatSsbo);
								if (!bBindlessDev)
								{
									for (std::uint32_t T = 0; T < 4u; ++T) Cmd.BindSampledTexture(T, DefWhite);
								}
								Cmd.PushConstants(PsoSprite, 0, sizeof(PushSprite), &PushSprite);
								Cmd.Draw(3u);
								Cmd.EndRendering();
							};
						}));

					Tests::FTriangleBuffers Inputs{};
					EXPECT(Tests::AddTriangleUpload(Graph.View(), Inputs));

					// 3D Forward (Color + Depth)
					EXPECT(Graph.AddPass("Mat.Forward3D",
						[=](IRDGPassBuilder& B) -> FRDGExecuteFn
						{
							EXPECT(B.WriteTexture(hFwd, ERHITextureState::ColorAttachment));
							EXPECT(Inputs.Read(B));
							EXPECT(B.WriteTexture(hDepth, ERHITextureState::DepthStencilAttachment));
							return [=](const FRDGPassContext& Ctx)
							{
								IRHIPassCommands& Cmd = Ctx.CommandList;
								FRHIRenderingColorAttachment CA{};
								CA.Texture = RtForward; CA.LoadOp = ERHILoadOp::Clear; CA.StoreOp = ERHIStoreOp::Store;
								FRHIRenderingDepthAttachment DA{};
								DA.Texture = DepthTex; DA.LoadOp = ERHILoadOp::Clear; DA.StoreOp = ERHIStoreOp::Store;
								DA.ClearDepth = 0.0f;
								FRHIRenderingInfo Info{};
								Info.RenderArea = { 32, 32 }; Info.ColorAttachments = std::span(&CA, 1u);
								Info.DepthAttachment = &DA;
								Cmd.BeginRendering(Info);
								Cmd.SetViewport(0, 0, 32, 32); Cmd.SetScissor(0, 0, 32, 32);
								Cmd.BindPipeline(PsoForward);
								Cmd.BindUniformBuffer(0, GlobalsUbo);
								Cmd.BindStorageBuffer(0, MatSsbo);
								if (!bBindlessDev)
								{
									for (std::uint32_t T = 0; T < 4u; ++T) Cmd.BindSampledTexture(T, DefWhite);
								}
								Cmd.PushConstants(PsoForward, 0, sizeof(PushSurf), &PushSurf);
								const auto Mesh = Inputs.Resolve(Ctx);
								EXPECT(RdgMeshVF.BindStreams(Cmd, Mesh));
								Cmd.DrawIndexed(Mesh.IndexCount);
								Cmd.EndRendering();
							};
						}));

					// 3D MRT Deferred G-Buffer (2 Color RTs + Depth)
					EXPECT(Graph.AddPass("Mat.DeferredGBuffer",
						[=](IRDGPassBuilder& B) -> FRDGExecuteFn
						{
							EXPECT(B.WriteTexture(hGB0, ERHITextureState::ColorAttachment));
							EXPECT(B.WriteTexture(hGB1, ERHITextureState::ColorAttachment));
							EXPECT(Inputs.Read(B));
							EXPECT(B.WriteTexture(hDepth, ERHITextureState::DepthStencilAttachment));
							return [=](const FRDGPassContext& Ctx)
							{
								IRHIPassCommands& Cmd = Ctx.CommandList;
								FRHIRenderingColorAttachment CAs[2]{};
								CAs[0].Texture = RtGBuf0; CAs[0].LoadOp = ERHILoadOp::Clear; CAs[0].StoreOp = ERHIStoreOp::Store;
								CAs[1].Texture = RtGBuf1; CAs[1].LoadOp = ERHILoadOp::Clear; CAs[1].StoreOp = ERHIStoreOp::Store;
								FRHIRenderingDepthAttachment DA{};
								DA.Texture = DepthTex; DA.LoadOp = ERHILoadOp::Clear; DA.StoreOp = ERHIStoreOp::Store;
								DA.ClearDepth = 0.0f;
								FRHIRenderingInfo Info{};
								Info.RenderArea = { 32, 32 }; Info.ColorAttachments = std::span(CAs, 2u);
								Info.DepthAttachment = &DA;
								Cmd.BeginRendering(Info);
								Cmd.SetViewport(0, 0, 32, 32); Cmd.SetScissor(0, 0, 32, 32);
								Cmd.BindPipeline(PsoGBuffer);
								Cmd.BindUniformBuffer(0, GlobalsUbo);
								Cmd.BindStorageBuffer(0, MatSsbo);
								if (!bBindlessDev)
								{
									for (std::uint32_t T = 0; T < 4u; ++T) Cmd.BindSampledTexture(T, DefWhite);
								}
								Cmd.PushConstants(PsoGBuffer, 0, sizeof(PushSurf), &PushSurf);
								const auto Mesh = Inputs.Resolve(Ctx);
								EXPECT(RdgMeshVF.BindStreams(Cmd, Mesh));
								Cmd.DrawIndexed(Mesh.IndexCount);
								Cmd.EndRendering();
							};
						}));

					// Compute Shading with MaterialParamSSBO at slot 1 (binding 13) & output at slot 0 (binding 12)
					EXPECT(Graph.AddPass("Mat.ComputeShade",
						[=](IRDGPassBuilder& B) -> FRDGExecuteFn
						{
							EXPECT(B.WriteBuffer(hComp, ERHIBufferState::StorageReadWrite));
							return [=](const FRDGPassContext& Ctx)
							{
								IRHIPassCommands& Cmd = Ctx.CommandList;
								Cmd.BindComputePipeline(PsoCompute);
								Cmd.BindUniformBuffer(0, GlobalsUbo);
								Cmd.BindStorageBuffer(0, CompOutBuf);
								Cmd.BindStorageBuffer(1, MatSsbo);
								if (!bBindlessDev)
								{
									for (std::uint32_t T = 0; T < 4u; ++T) Cmd.BindSampledTexture(T, DefWhite);
								}
								Cmd.PushComputeConstants(PsoCompute, 0, sizeof(PushSurf), &PushSurf);
								Cmd.Dispatch(1u, 1u, 1u);
							};
						}));

					// Transition RTs to TransferSrc for readback
					EXPECT(Graph.AddPass("Mat.ReadbackPrep",
						[=](IRDGPassBuilder& B) -> FRDGExecuteFn
						{
							EXPECT(B.ReadTexture(hSprite, ERHITextureState::TransferSrc));
							EXPECT(B.ReadTexture(hFwd, ERHITextureState::TransferSrc));
							EXPECT(B.ReadTexture(hGB0, ERHITextureState::TransferSrc));
							EXPECT(B.ReadTexture(hGB1, ERHITextureState::TransferSrc));
							EXPECT(B.ReadBuffer(hComp, ERHIBufferState::TransferSrc));
							return [](const FRDGPassContext&) {};
						},
						ERDGPassFlags::NeverCull));

					EXPECT(Graph.Execute(Tasks) && !Mat->HasDirtyParameters(Slot));
				}
				EXPECT(Rdg->WaitForSubmissions() && Rhi->WaitIdle());
			};

			auto ReadCenterPixel = [&](FRHITextureHandle Tex) -> std::array<std::uint8_t, 4>
			{
				std::uint32_t          W = 0, H = 0;
				std::vector<std::byte> Bytes;
				EXPECT(Rhi->ReadbackTexture(Tex, W, H, Bytes, ERHITextureState::TransferSrc));
				EXPECT(W == 32u && H == 32u && Bytes.size() >= 32u * 32u * 4u);
				const std::size_t Off = (16u * W + 16u) * 4u;
				return {
					static_cast<std::uint8_t>(Bytes[Off + 0]),
					static_cast<std::uint8_t>(Bytes[Off + 1]),
					static_cast<std::uint8_t>(Bytes[Off + 2]),
					static_cast<std::uint8_t>(Bytes[Off + 3]),
				};
			};

			// First GPU render: verify all 4 pipelines produce exact expected pixel/buffer values!
			RenderAllFourPipelines(SurfInst);

			const auto PxSprite = ReadCenterPixel(RtSprite);
			EXPECT(std::abs(static_cast<int>(PxSprite[0]) - 204) <= 3); // 0.8 * 255
			EXPECT(std::abs(static_cast<int>(PxSprite[1]) - 51) <= 3);  // 0.2 * 255
			EXPECT(std::abs(static_cast<int>(PxSprite[2]) - 26) <= 3);  // 0.1 * 255

			const auto PxFwd = ReadCenterPixel(RtForward);
			EXPECT(std::abs(static_cast<int>(PxFwd[0]) - 51) <= 3);  // 0.2 * 255
			EXPECT(std::abs(static_cast<int>(PxFwd[1]) - 204) <= 3); // 0.8 * 255
			EXPECT(std::abs(static_cast<int>(PxFwd[2]) - 102) <= 3); // 0.4 * 255

			const auto PxGB0 = ReadCenterPixel(RtGBuf0);
			EXPECT(std::abs(static_cast<int>(PxGB0[1]) - 204) <= 3); // Albedo.g = 0.8
			EXPECT(std::abs(static_cast<int>(PxGB0[3]) - 153) <= 3); // Roughness = 0.6

			const auto PxGB1 = ReadCenterPixel(RtGBuf1);
			EXPECT(std::abs(static_cast<int>(PxGB1[2]) - 255) <= 3); // Normal +Z -> 1.0
			EXPECT(std::abs(static_cast<int>(PxGB1[3]) - 64) <= 3);  // Metallic = 0.25

			FVec4 CompResult{};
			EXPECT(Rhi->ReadbackBuffer(CompOutBuf, std::as_writable_bytes(std::span(&CompResult, 1u)), 0u));
			EXPECT(std::fabs(CompResult.X - 0.2f) < 0.02f);
			EXPECT(std::fabs(CompResult.Y - 0.8f) < 0.02f);
			EXPECT(std::fabs(CompResult.Z - 0.4f) < 0.02f);

			// ── (e) Zero-recompile Uniform instance edit (Vector + Scalar + Mat4) verified on GPU!
			const std::uint32_t CompilesBeforeEdit = Mat->GetStats().ShaderCompileCount;
			EXPECT(Mat->SetInstanceVector(SurfInst, "Albedo", FVec4{ 0.9f, 0.2f, 0.7f, 1.0f }));
			EXPECT(Mat->SetInstanceScalar(SurfInst, "Roughness", 0.2f));
			// Diagonal Mat4 scaling R*0.5, G*1.0, B*0.5 -> (0.45, 0.2, 0.35)
			FMat4 ColorScale = FMat4::Identity();
			ColorScale.At(0, 0) = 0.5f;
			ColorScale.At(1, 1) = 1.0f;
			ColorScale.At(2, 2) = 0.5f;
			EXPECT(Mat->SetInstanceMatrix(SurfInst, "ColorXform", ColorScale));
			RenderAllFourPipelines(SurfInst);
			EXPECT(Mat->GetStats().ShaderCompileCount == CompilesBeforeEdit); // ZERO recompiles!

			const auto PxFwdAfterEdit = ReadCenterPixel(RtForward);
			EXPECT(std::abs(static_cast<int>(PxFwdAfterEdit[0]) - 115) <= 3); // 0.45 * 255
			EXPECT(std::abs(static_cast<int>(PxFwdAfterEdit[1]) - 51) <= 3);  // 0.20 * 255
			EXPECT(std::abs(static_cast<int>(PxFwdAfterEdit[2]) - 89) <= 3);  // 0.35 * 255

			// ── (e2) Bool & Int StaticSwitch instance overrides trigger distinct variants ──
			FMaterialInstanceAsset BoostDesc{};
			BoostDesc.Name           = "MI_SurfaceBoost";
			BoostDesc.ParentInstance = SurfInst;
			BoostDesc.Bools          = { { "BoostMode", true } };
			FMaterialInstanceHandle BoostInst = Mat->CreateInstance(BoostDesc);
			EXPECT(BoostInst.IsValid());
			WaitUntilPermutationReady(*Mat, BoostInst, "Mesh3D", "Forward3D.Main");
			WaitUntilPermutationReady(*Mat, BoostInst, "Mesh3D", "Deferred3D.GBuffer");
			WaitUntilPermutationReady(*Mat, BoostInst, "Mesh3D", "Compute.Shade");
			EXPECT(Mat->GetStats().ShaderCompileCount > CompilesBeforeEdit);

			RenderAllFourPipelines(BoostInst);
			const auto PxBoost = ReadCenterPixel(RtForward);
			EXPECT(PxBoost[0] >= 250 && PxBoost[1] >= 250 && PxBoost[2] <= 5); // yellow (1, 1, 0)

			// Int StaticSwitch (`QualityTier = 2`) -> cyan (0, 1, 1)
			const std::uint32_t CompilesBeforeTier = Mat->GetStats().ShaderCompileCount;
			FMaterialInstanceAsset TierDesc{};
			TierDesc.Name           = "MI_SurfaceTier2";
			TierDesc.ParentInstance = SurfInst;
			TierDesc.Ints           = { { "QualityTier", 2 } };
			FMaterialInstanceHandle TierInst = Mat->CreateInstance(TierDesc);
			EXPECT(TierInst.IsValid());
			WaitUntilPermutationReady(*Mat, TierInst, "Mesh3D", "Forward3D.Main");
			WaitUntilPermutationReady(*Mat, TierInst, "Mesh3D", "Deferred3D.GBuffer");
			WaitUntilPermutationReady(*Mat, TierInst, "Mesh3D", "Compute.Shade");
			EXPECT(Mat->GetStats().ShaderCompileCount > CompilesBeforeTier);

			RenderAllFourPipelines(TierInst);
			const auto PxTier = ReadCenterPixel(RtForward);
			EXPECT(PxTier[0] <= 5 && PxTier[1] >= 250 && PxTier[2] >= 250); // cyan (0, 1, 1)

			// ── (f) Seamless Hot-Reload (`UpdateMaterial`): previous PSO served while compiling
			FMaterialPipelineTargetDesc FwdTarget{};
			FwdTarget.ColorFormat    = ERHIFormat::R8G8B8A8_UNorm;
			FwdTarget.DepthFormat    = ERHIFormat::D32_SFloat;
			FwdTarget.DepthCompareOp = ERHICompareOp::GreaterOrEqual;
			const FRHIPipelineHandle PsoBeforeHotReload = Mat->GetOrFallbackGraphicsPipeline(
				SurfInst, "Mesh3D", "Forward3D.Main", FwdTarget);

			auto Graphics = [&](auto Instance)
			{
				return Mat->GetOrFallbackGraphicsPipeline(Instance, "Mesh3D", ForwardPass.GetName(), FwdTarget);
			};
			auto Compute = [&](auto Instance)
			{
				return Mat->GetOrFallbackComputePipeline(Instance, "Mesh3D", ComputePass.GetName());
			};
			const auto OldBoost = Graphics(BoostInst);
			const auto OldBoostCompute = Compute(BoostInst);
			EXPECT(OldBoost != PsoBeforeHotReload && OldBoostCompute != Compute(SurfInst));
			FMaterialInstanceAsset NeighborDesc{};
			NeighborDesc.ParentMaterial = Mat->RegisterMaterial(SurfaceMat);
			const auto Neighbor = Mat->CreateInstance(NeighborDesc);
			EXPECT(Neighbor.IsValid() && Graphics(Neighbor) == PsoBeforeHotReload);
			const auto NeighborCompute = Compute(Neighbor);
			EXPECT(NeighborCompute == Compute(SurfInst));
			FMaterialAsset HotReloaded = SurfaceMat;
			HotReloaded.SetCodeBlock("Surface",
				"#if STATIC_BoostMode\n"
				"surf.BaseColor = vec3(1.0, 0.0, 0.25);\n"
				"#elif STATIC_QualityTier == 2\n"
				"surf.BaseColor = vec3(0.0, 1.0, 0.25);\n"
				"#else\n"
				"surf.BaseColor = vec3(0.0, 0.5, 1.0);\n"
				"#endif\n"
				"surf.Roughness = 0.9;\n"
				"surf.Metallic  = 0.8;\n");
			EXPECT(Mat->UpdateMaterial(SurfaceMaster, HotReloaded));

			// Before pumping the new compile, requesting PSO must still return the previous valid PSO (no flash)!
			const FRHIPipelineHandle PsoDuringHotReload = Mat->GetOrFallbackGraphicsPipeline(
				SurfInst, "Mesh3D", "Forward3D.Main", FwdTarget);
			EXPECT(PsoDuringHotReload == PsoBeforeHotReload);
			EXPECT(Graphics(BoostInst) == OldBoost && Compute(BoostInst) == OldBoostCompute);
			EXPECT(!Mat->IsPermutationReady(BoostInst, "Mesh3D", ForwardPass.GetName()));

			WaitUntilPermutationReady(*Mat, SurfInst, "Mesh3D", "Forward3D.Main");
			WaitUntilPermutationReady(*Mat, SurfInst, "Mesh3D", "Deferred3D.GBuffer");
			WaitUntilPermutationReady(*Mat, SurfInst, "Mesh3D", "Compute.Shade");

			WaitUntilPermutationReady(*Mat, BoostInst, "Mesh3D", ForwardPass.GetName());
			WaitUntilPermutationReady(*Mat, BoostInst, "Mesh3D", GBufferPass.GetName());
			WaitUntilPermutationReady(*Mat, BoostInst, "Mesh3D", ComputePass.GetName());
			Mat->SetAsyncPsoCreationEnabled(true);
			EXPECT(Graphics(BoostInst) == OldBoost && Compute(BoostInst) == OldBoostCompute);
			EXPECT(Mat->GetStats().PendingPsoCreates == 2u);
			EXPECT(!Mat->IsGraphicsPipelineReady(BoostInst, "Mesh3D", ForwardPass.GetName(), FwdTarget));
			EXPECT(!Mat->IsComputePipelineReady(BoostInst, "Mesh3D", ComputePass.GetName()));
			const auto DeadlineHot = std::chrono::steady_clock::now() + 10s;
			while (Mat->GetStats().PendingPsoCreates)
			{
				EXPECT(std::chrono::steady_clock::now() < DeadlineHot);
				Mat->PumpAsyncCompilations();
				std::this_thread::sleep_for(1ms);
			}
			EXPECT(Mat->IsGraphicsPipelineReady(BoostInst, "Mesh3D", ForwardPass.GetName(), FwdTarget));
			EXPECT(Mat->IsComputePipelineReady(BoostInst, "Mesh3D", ComputePass.GetName()));
			Mat->SetAsyncPsoCreationEnabled(false);
			EXPECT(Graphics(BoostInst) != OldBoost && Compute(BoostInst) != OldBoostCompute);
			EXPECT(Graphics(BoostInst) != Graphics(SurfInst) && Compute(BoostInst) != Compute(SurfInst));
			EXPECT(Mat->IsGraphicsPipelineReady(Neighbor, "Mesh3D", ForwardPass.GetName(), FwdTarget));
			EXPECT(Graphics(Neighbor) == PsoBeforeHotReload && Compute(Neighbor) == NeighborCompute);
			EXPECT(Mat->DestroyInstance(Neighbor) && Mat->UnregisterMaterial(NeighborDesc.ParentMaterial));

			const auto Fresh = Mat->CreateInstance(BoostDesc);
			EXPECT(Fresh.IsValid() && Graphics(Fresh) == Graphics(BoostInst) && Compute(Fresh) == Compute(BoostInst));
			EXPECT(Mat->DestroyInstance(Fresh));
			const auto Reused = Mat->CreateInstance(BoostDesc);
			EXPECT(Reused.Index == Fresh.Index && Reused.Generation != Fresh.Generation);
			EXPECT(Graphics(Reused) == Graphics(BoostInst) && Compute(Reused) == Compute(BoostInst));
			RenderAllFourPipelines(Reused);
			const auto PxReloadBoost = ReadCenterPixel(RtForward);
			EXPECT(PxReloadBoost[0] >= 250 && PxReloadBoost[1] <= 5 && std::abs(int(PxReloadBoost[2]) - 64) <= 3);
			EXPECT(Rhi->ReadbackBuffer(CompOutBuf, std::as_writable_bytes(std::span(&CompResult, 1u)), 0u));
			EXPECT(std::fabs(CompResult.X - 1.0f) < 0.02f && std::fabs(CompResult.Y) < 0.02f
				&& std::fabs(CompResult.Z - 0.25f) < 0.02f);
			EXPECT(Mat->DestroyInstance(Reused));

			RenderAllFourPipelines(SurfInst);
			const auto PxAfterReload = ReadCenterPixel(RtForward);
			EXPECT(PxAfterReload[0] <= 5);
			EXPECT(Rhi->ReadbackBuffer(CompOutBuf, std::as_writable_bytes(std::span(&CompResult, 1u)), 0u));
			EXPECT(std::fabs(CompResult.X) < 0.02f && std::fabs(CompResult.Y - 0.5f) < 0.02f
				&& std::fabs(CompResult.Z - 1.0f) < 0.02f);
			EXPECT(std::abs(static_cast<int>(PxAfterReload[1]) - 128) <= 3); // 0.5 * 255
			EXPECT(PxAfterReload[2] >= 250);                                 // 1.0 * 255

			// ── (g) Two-level DDC + PSO Recipe Export + Startup Prewarm + VkPipelineCache + Async PSO
			const std::uint64_t DiskWrites = Mat->GetStats().DdcDiskWrites;
			EXPECT(DiskWrites > 0u);
			EXPECT(Mat->GetStats().RecordedPsoRecipeCount >= 4u);

			// Export recorded PSO recipes (captured automatically during RenderAllFourPipelines)
			FMaterialPsoCollection Recorded{};
			Mat->ExportRecordedPsoCollection(Recorded, "GpuQaRecording");
			EXPECT(Recorded.Recipes.size() >= 4u);

			// Round-trip through MARC binary (just like shipping a `.mpsocache` in a `.mpak`)
			std::vector<std::byte> BakedPsoBytes;
			EXPECT(Mat->SerializePsoCollection(Recorded, EMaterialCodecFormat::Binary, BakedPsoBytes));
			EXPECT(!BakedPsoBytes.empty());
			FMaterialPsoCollection LoadedCollection{};
			EXPECT(Mat->DeserializePsoCollection(LoadedCollection, EMaterialCodecFormat::Binary, BakedPsoBytes));
			EXPECT(LoadedCollection.Recipes.size() == Recorded.Recipes.size());

			// Save RHI's driver pipeline cache bytes before simulated restart.
			std::vector<std::byte> DriverCacheBytes;
			EXPECT(Rhi->SavePipelineCacheBytes(DriverCacheBytes));
			EXPECT(!DriverCacheBytes.empty());

			const std::size_t DroppedMem = Mat->ClearDdcMemoryCache();
			EXPECT(DroppedMem > 0u);

			// Cold-start Material service with disk DDC + persisted pipeline cache + PrewarmPsoCollection!
			Mat->Shutdown();
			EXPECT(Rhi->LoadPipelineCacheBytes(DriverCacheBytes));

			FMaterialServiceConfig WarmCfg = GpuCfg;
			WarmCfg.bRecordPsoRecipes      = false;
			WarmCfg.bEnableAsyncPsoCreate  = true;
			WarmCfg.MaxPsoCreatesPerPump   = 2u; // verify multi-pump progress bar advancement
			EXPECT(Mat->Initialize(WarmCfg));
			EXPECT(Mat->IsAsyncPsoCreationEnabled());
			EXPECT(Mat->RegisterVertexFactory(&SpriteVF));
			EXPECT(Mat->RegisterVertexFactory(&Mesh3DVF));
			EXPECT(Mat->RegisterShadingModel(&SimpleLitModel));
			EXPECT(Mat->RegisterPassTemplate(&SpritePass));
			EXPECT(Mat->RegisterPassTemplate(&ForwardPass));
			EXPECT(Mat->RegisterPassTemplate(&GBufferPass));
			EXPECT(Mat->RegisterPassTemplate(&ComputePass));

			FMaterialHandle ReloadedSprite  = Mat->RegisterMaterial(SpriteMat);
			FMaterialHandle ReloadedSurface = Mat->RegisterMaterial(SurfaceMat);
			EXPECT(ReloadedSprite.IsValid() && ReloadedSurface.IsValid());

			FMaterialInstanceAsset ReloadSpriteInstDesc{};
			ReloadSpriteInstDesc.ParentMaterial = ReloadedSprite;
			FMaterialInstanceHandle ReloadSpriteInst = Mat->CreateInstance(ReloadSpriteInstDesc);
			FMaterialInstanceAsset ReloadSurfInstDesc{};
			ReloadSurfInstDesc.ParentMaterial = ReloadedSurface;
			FMaterialInstanceHandle ReloadSurfInst = Mat->CreateInstance(ReloadSurfInstDesc);
			EXPECT(ReloadSpriteInst.IsValid() && ReloadSurfInst.IsValid());

			// Kick off loading-screen prewarm from the deserialized PSO collection!
			const std::uint32_t PrewarmQueued = Mat->PrewarmPsoCollection(LoadedCollection);
			EXPECT(PrewarmQueued >= 4u);

			{
				const auto Deadline = std::chrono::steady_clock::now() + 10s;
				FMaterialPsoPrewarmProgress Prog = Mat->GetPrewarmProgress();
				while (!Prog.IsFinished())
				{
					EXPECT(std::chrono::steady_clock::now() < Deadline);
					Mat->PumpAsyncCompilations();
					Prog = Mat->GetPrewarmProgress();
					if (!Prog.IsFinished())
					{
						std::this_thread::sleep_for(2ms);
					}
				}
				EXPECT(Prog.Total == LoadedCollection.Recipes.size());
				EXPECT(Prog.Completed == Prog.Total);
				EXPECT(Prog.Built >= 4u);
				EXPECT(Prog.Failed == 0u);
				EXPECT(Prog.GetFraction() >= 0.999f);
			}

			// Verify prewarm loaded SPIR-V directly from disk DDC (zero shaderc calls!) and built real PSOs!
			EXPECT(Mat->GetDdcHitCount() >= 2u);
			EXPECT(Mat->GetStats().ShaderCompileCount == 0u);
			EXPECT(Mat->GetStats().AsyncPsoBuilds >= 4u);
			EXPECT(Mat->IsGraphicsPipelineReady(ReloadSurfInst, "Mesh3D", "Forward3D.Main", FwdTarget));
			EXPECT(Mat->IsComputePipelineReady(ReloadSurfInst, "Mesh3D", "Compute.Shade"));

			// Also verify re-running PrewarmPsoCollection hits ShaderMap cache with 0 new builds!
			EXPECT(Mat->PrewarmPsoCollection(LoadedCollection) == 0u);
			{
				const FMaterialPsoPrewarmProgress HitProg = Mat->GetPrewarmProgress();
				EXPECT(HitProg.IsFinished());
				EXPECT(HitProg.CacheHits >= 4u);
				EXPECT(HitProg.Built == 0u);
				EXPECT(HitProg.Failed == 0u);
			}

			// ── (h) Async PSO creation for an UNRECORDED runtime TargetDesc (no gameplay stutter!)
			FMaterialPipelineTargetDesc UnrecordedTarget = FwdTarget;
			UnrecordedTarget.bOverrideCull = true;
			UnrecordedTarget.CullMode      = ERHICullMode::Front;
			UnrecordedTarget.FrontFace     = ERHIFrontFace::Clockwise;
			EXPECT(!Mat->IsGraphicsPipelineReady(ReloadSurfInst, "Mesh3D", "Forward3D.Main", UnrecordedTarget));

			// No pumping between lookups. Each job must reuse only its own fallback,
			// and neither placeholder may satisfy a ready-PSO or compute-only lookup.
			EXPECT(Mat->RegisterPassTemplate(&AlternatePass));
			const auto LiveGraphics = [&]()
			{
				FRHIResourceInspectStats Stats{};
				Rhi->GetResourceInspectStats(Stats);
				return Stats.LiveGraphicsPsoCount;
			};
			const auto LiveBefore = LiveGraphics();
			const auto Request = [&](std::string_view Pass)
			{
				return Mat->GetOrFallbackGraphicsPipeline(ReloadSurfInst, "Mesh3D", Pass, UnrecordedTarget);
			};
			const auto Ready = [&](std::string_view Pass)
			{
				return Mat->IsGraphicsPipelineReady(ReloadSurfInst, "Mesh3D", Pass, UnrecordedTarget);
			};
			const auto AsyncFallbackPso = Request(ForwardPass.GetName());
			const auto OtherFallback = Request(AlternatePass.GetName());
			EXPECT(AsyncFallbackPso.IsValid() && OtherFallback.IsValid() && AsyncFallbackPso != OtherFallback);
			EXPECT(Request(ForwardPass.GetName()) == AsyncFallbackPso);
			EXPECT(Request(AlternatePass.GetName()) == OtherFallback);
			EXPECT(!Ready(ForwardPass.GetName()) && !Ready(AlternatePass.GetName()));
			EXPECT(!Request(ComputePass.GetName()).IsValid());
			EXPECT(LiveGraphics() == LiveBefore + 2);

			{
				const auto Deadline = std::chrono::steady_clock::now() + 10s;
				while (!Ready(ForwardPass.GetName()) || !Ready(AlternatePass.GetName()))
				{
					EXPECT(std::chrono::steady_clock::now() < Deadline);
					Mat->PumpAsyncCompilations();
					// The alternate shader job was registered after prewarm. Request
					// its PSO once its shader has finished compiling.
					EXPECT(Request(AlternatePass.GetName()).IsValid());
					std::this_thread::sleep_for(2ms);
				}
			}
			const auto AsyncReadyPso = Request(ForwardPass.GetName());
			const auto OtherReady = Request(AlternatePass.GetName());
			EXPECT(AsyncReadyPso.IsValid() && AsyncReadyPso != AsyncFallbackPso);
			EXPECT(OtherReady.IsValid() && OtherReady != OtherFallback);
			EXPECT(LiveGraphics() == LiveBefore + 4);

			// Retire both placeholders after the material epoch gate, before shutdown.
			for (std::size_t I = 0; I <= Rhi->GetFramesInFlight(); ++I)
			{
				FRDGBuilder Empty(*Rdg);
				EXPECT(Empty && Empty.Execute(Tasks));
			}
			EXPECT(Rdg->WaitForSubmissions() && Rhi->WaitIdle());
			Mat->PumpAsyncCompilations();
			EXPECT(LiveGraphics() == LiveBefore + 2);

			// Persist updated driver pipeline cache after prewarm + async builds.
			std::vector<std::byte> PostWarmDriverCache;
			EXPECT(Rhi->SavePipelineCacheBytes(PostWarmDriverCache));
			EXPECT(!PostWarmDriverCache.empty());

			// Cleanup test GPU objects & assert 0 Vulkan validation errors!
			EXPECT(Rhi->GetValidationErrorCount() == 0u);

			Mat->Shutdown();
			Rhi->DestroyBuffer(GlobalsUbo);
			Rhi->DestroyBuffer(CompOutBuf);
			Rhi->DestroyTexture(RtSprite);
			Rhi->DestroyTexture(RtForward);
			Rhi->DestroyTexture(RtGBuf0);
			Rhi->DestroyTexture(RtGBuf1);
			Rhi->DestroyTexture(DepthTex);
			Rdg->Shutdown();
			Rhi->ShutdownDevice();
		}

		// ═══════════════════════════════════════════════════════════════════════════════════════
		// TEST 7: Material Mechanism running transparently on forced Vulkan 1.1 VkRenderPass +
		//         Legacy Sync fallback (same Material API, 0 upper-layer changes, 0 Validation Errors)
		// ═══════════════════════════════════════════════════════════════════════════════════════
		{
			auto CVars = GetCVarRegistry();
			EXPECT(CVars);
			IConsoleVariable* ForceRP   = CVars->Find("r.RHI.ForceRenderPassFallback");
			IConsoleVariable* ForceSync = CVars->Find("r.RHI.ForceLegacySync");
			IConsoleVariable* NoBind    = CVars->Find("r.RHI.DisableBindless");
			EXPECT(ForceRP != nullptr && ForceSync != nullptr && NoBind != nullptr);
			ForceRP->SetInt(1);
			ForceSync->SetInt(1);
			NoBind->SetInt(1);

			FRHIInitDesc RhiDesc{};
			RhiDesc.FramesInFlight      = 2;
			RhiDesc.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
			EXPECT(Rhi->Initialize(std::move(RhiDesc)));
			EXPECT(!Rhi->GetCapabilities().bNativeRenderingScopes);
			EXPECT(!Rhi->GetCapabilities().bFineGrainedBarriers);
			EXPECT(!Rhi->GetCapabilities().bBindless);
			EXPECT(Rdg->Initialize(WorkerPool()));

			FMaterialServiceConfig MatCfg{};
			MatCfg.bEnableAsyncCompile   = true;
			MatCfg.bEnableAsyncPsoCreate = false;
			MatCfg.DdcVirtualDirectory   = "/mem/mat_ddc_fallback";
			EXPECT(Mat->Initialize(MatCfg));

			EXPECT(Mat->RegisterVertexFactory(&SpriteVF));
			EXPECT(Mat->RegisterPassTemplate(&SpritePass));

			FRHIBufferDesc UboDesc{};
			UboDesc.SizeBytes = sizeof(FMaterialGlobalConstants);
			UboDesc.Usage     = ERHIBufferUsage::Uniform | ERHIBufferUsage::TransferDst;
			UboDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
			const FRHIBufferHandle GlobalsUbo = Rhi->CreateBuffer(UboDesc);
			EXPECT(GlobalsUbo.IsValid());

			FMaterialAsset SpriteAsset{};
			SpriteAsset.Name         = "M_FallbackSprite";
			SpriteAsset.Guid         = { 0x3000000000000001ull, 0x4000000000000001ull };
			SpriteAsset.Domain       = "Sprite2D";
			SpriteAsset.ShadingModel = "Unlit";
			SpriteAsset.bTwoSided    = true;
			SpriteAsset.bDepthTest   = false;
			SpriteAsset.bDepthWrite  = false;
			SpriteAsset.UsageTags    = { "Sprite2D" };
			SpriteAsset.Params       = {
				{ "Tint", EMaterialParamType::Float4, EMaterialParamSpaceType::Uniform, { 0.30f, 0.70f, 0.90f, 1.0f } },
			};
			SpriteAsset.SetCodeBlock("Surface",
				"vec4 t = PARAM_Tint;\n"
				"surf.BaseColor = t.rgb;\n"
				"surf.Opacity   = t.a;\n");
			const FMaterialHandle MasterH = Mat->RegisterMaterial(SpriteAsset);
			EXPECT(MasterH.IsValid());

			FMaterialInstanceAsset InstDesc{};
			InstDesc.Name           = "MI_FallbackSprite";
			InstDesc.ParentMaterial = MasterH;
			const FMaterialInstanceHandle InstH = Mat->CreateInstance(InstDesc);
			EXPECT(InstH.IsValid());

			WaitUntilPermutationReady(*Mat, InstH, "Sprite2D", "Sprite2D.Main");

			const FMaterialGlobalConstants G = Mat->GetGlobalConstants();
			EXPECT(Rhi->WriteHostBuffer(GlobalsUbo, std::as_bytes(std::span(&G, 1u)), 0u));

			FMaterialPipelineTargetDesc UiTarget{};
			UiTarget.ColorFormat    = ERHIFormat::R8G8B8A8_UNorm;
			UiTarget.DepthFormat    = ERHIFormat::Unknown;
			UiTarget.bOverrideDepth = true;
			UiTarget.bDepthTest     = false;
			UiTarget.bDepthWrite    = false;
			const FRHIPipelineHandle Pso = Mat->GetOrFallbackGraphicsPipeline(
				InstH, "Sprite2D", "Sprite2D.Main", UiTarget);
			EXPECT(Pso.IsValid());

			FRHITextureDesc RtDesc{};
			RtDesc.Width  = 32;
			RtDesc.Height = 32;
			RtDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
			RtDesc.Usage  = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
			const FRHITextureHandle Rt = Rhi->CreateTexture(RtDesc);
			EXPECT(Rt.IsValid());

			Mat->PumpAsyncCompilations();
			const FTestMaterialPush Push{ Mat->GetInstanceIndex(InstH), {} };
			const FRHITextureHandle DefWhite = Mat->GetDefaultWhiteTexture();

			{
				FRDGBuilder Graph(*Rdg);
				EXPECT(Graph);
				const auto Slot = Graph.GetSlot();
				const FRHIBufferHandle ParamSsbo = Mat->GetMaterialParamSSBO(Slot);
				EXPECT(ParamSsbo.IsValid());
				PrepareParameters(Graph);
				FRDGTextureHandle Target = Graph.ImportExternalTexture("FallbackMatRT", Rt, RtDesc,
					ERHITextureState::Undefined);
				EXPECT(Graph.AddPass("Material.Fallback2D",
					[Target, Pso, GlobalsUbo, ParamSsbo, DefWhite, Push](IRDGPassBuilder& Pass) -> FRDGExecuteFn
					{
						EXPECT(Pass.WriteTexture(Target, ERHITextureState::ColorAttachment));
						return [Target, Pso, GlobalsUbo, ParamSsbo, DefWhite, Push](const FRDGPassContext& Ctx)
						{
							FRHIRenderingColorAttachment Att{};
							Att.Texture    = Ctx.GetRHITexture(Target);
							Att.LoadOp     = ERHILoadOp::Clear;
							Att.StoreOp    = ERHIStoreOp::Store;
							Att.ClearValue = { 0.0f, 0.0f, 0.0f, 1.0f };
							FRHIRenderingInfo Info{};
							Info.RenderArea       = { 32, 32 };
							Info.ColorAttachments = std::span(&Att, 1);
							Ctx.CommandList.BeginRendering(Info);
							Ctx.CommandList.BindPipeline(Pso);
							Ctx.CommandList.BindUniformBuffer(0, GlobalsUbo);
							Ctx.CommandList.BindStorageBuffer(0, ParamSsbo);
							for (std::uint32_t T = 0; T < 4u; ++T)
							{
								Ctx.CommandList.BindSampledTexture(T, DefWhite);
							}
							Ctx.CommandList.PushConstants(Pso, 0, sizeof(Push), &Push);
							Ctx.CommandList.Draw(3);
							Ctx.CommandList.EndRendering();
						};
					}));
				EXPECT(Graph.Execute(Tasks) && !Mat->HasDirtyParameters(Slot));
			}
			EXPECT(Rdg->WaitForSubmissions());

			std::uint32_t W = 0, H = 0;
			std::vector<std::byte> Pixels;
			EXPECT(Rhi->ReadbackTexture(Rt, W, H, Pixels, ERHITextureState::ColorAttachment));
			EXPECT(W == 32 && H == 32);
			const std::size_t Mid = (16u * 32u + 16u) * 4u;
			EXPECT(std::to_integer<int>(Pixels[Mid + 0]) > 55 && std::to_integer<int>(Pixels[Mid + 0]) < 105);
			EXPECT(std::to_integer<int>(Pixels[Mid + 1]) > 155 && std::to_integer<int>(Pixels[Mid + 1]) < 205);
			EXPECT(std::to_integer<int>(Pixels[Mid + 2]) > 205);

			ForceRP->SetInt(0);
			ForceSync->SetInt(0);
			NoBind->SetInt(0);
			EXPECT(Rhi->GetValidationErrorCount() == 0u);

			Mat->Shutdown();
			Rhi->DestroyBuffer(GlobalsUbo);
			Rhi->DestroyTexture(Rt);
			Rdg->Shutdown();
			Rhi->ShutdownDevice();
		}

		Vfs->Unmount(MemMount);
		std::puts("Integration.Material: ALL CPU + MULTI-PIPELINE GPU CHECKS PASSED");
		return 0;
	}
};

#endif

} // namespace

MAHO_IMPLEMENT_ENGINE(FMaterialTestEngine)
