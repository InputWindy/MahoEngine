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
//        (a) 2D / UI Sprite pipeline (custom 2D VF + `Unlit` + `UI.Main`)
//        (b) 3D Forward pipeline (3D VF + custom `SimpleLit` ShadingModel + `Forward3D.Main`, Depth+Color)
//        (c) 3D MRT Deferred G-Buffer pipeline (`Deferred3D.GBuffer` writing 2 MRT targets + readback)
//        (d) Compute Shading pipeline (`Compute.Shade` writing SSBO/output using MaterialParamSSBO)
//        (e) Zero-recompile instance parameter edit verified by GPU pixel readback (0 compile count bump)
//        (f) Seamless Hot-Reload (`UpdateMaterial`) preserving previous PSO during async compile then swapping
//        (g) Vulkan Validation Layer == 0 errors + clean reverse-order module shutdown.

#include <RHI/SpirVBindings.h>
#include <EntryPoint.h>
#include <Material/IMaterial.h>
#include <RHI/IRHI.h>
#if !defined(MAHO_TEST_MATERIAL_UPLOAD_RETRY)
#include <Archive/IArchive.h>
#include <Config/IConfig.h>
#include <Log/ILog.h>
#include <RDG/IRDG.h>
#include "IndexedTriangle.h"
#include "VertexFactoryTests.h"
#include "VertexFactoryRasterTests.h"
#include "VertexFactoryComputeTests.h"
#include <Reflect/IReflect.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <VFS/IVFS.h>
#endif
#include <semaphore>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <new>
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
		// No parameter edit is allowed between the failed attempt and the
		// retry. The empty GPU submission can finish before the retry.
		EXPECT(Rhi->SubmitBatches(0, {}));
		const auto Retry = Mat->TryFlushDirtyParameters(0);
		EXPECT(Retry == EMaterialFlushResult::SlotBusy || Retry == EMaterialFlushResult::Ready);
		EXPECT(Mat->HasDirtyParameters(0) == (Retry == EMaterialFlushResult::SlotBusy));
		if (Retry == EMaterialFlushResult::Ready) EXPECT(Rhi->IsSlotComplete(0));
		EXPECT(Rhi->BeginFrameSlot(0));
		EXPECT(Mat->TryFlushDirtyParameters(0) == EMaterialFlushResult::Ready);
		EXPECT(!Mat->HasDirtyParameters(0));
		const auto Index = Mat->GetInstanceIndex(Instance);
		const auto Layout = Mat->GetParameterSnapshot(0).Constants;
		EXPECT(Index < Layout.MaxInstances);
		const auto Offset = Layout.CustomDataOffsetWords * sizeof(std::uint32_t)
			+ Index * KMaterialCustomDataVec4Count * sizeof(FVec4);
		FVec4 Actual{};
		EXPECT(Rhi->ReadbackBuffer(Mat->GetParameterSnapshot(0).Buffer,
			std::as_writable_bytes(std::span(&Actual, 1)), Offset));
		EXPECT(Actual == Expected);
		EXPECT(Rhi->SubmitBatches(0, {}));
		EXPECT(Mat->TryFlushDirtyParameters(0) == EMaterialFlushResult::Ready);
		EXPECT(Rhi->WaitIdle());
		Mat->Shutdown();
		EXPECT(Rhi->GetCounters().ValidationErrors == 0);
		Rhi->ShutdownDevice();
		return 0;
	}
};
#else

// Material vertex factories for the fullscreen and two-stream triangle draws.

class FMatSprite2DVF final : public IMaterialVertexFactory
{
public:
	std::string_view GetName() const noexcept override { return "Sprite2D"; }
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
	mutable unsigned FailLayoutCountdown = 0;
	std::string_view GetName() const noexcept override { return "Mesh3D"; }
	std::string_view GetUsageTag() const noexcept override { return "Mesh3D"; }

	void GetVertexInputLayout(FVertexInputLayout& Out) const override
	{
		if (FailLayoutCountdown && !--FailLayoutCountdown) throw std::bad_alloc{};
		const auto& Bindings = Tests::FTriangleData::Bindings;
		const auto& Attributes = Tests::FTriangleData::Attributes;
		Out.Bindings.assign(Bindings.begin(), Bindings.end());
		Out.Attributes.assign(Attributes.begin(), Attributes.end());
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

MAHO_BEGIN_SHADER_PARAMETERS(FTestMaterialPush)
	MAHO_SHADER_VALUE(std::uint32_t, InstanceId)
MAHO_END_SHADER_PARAMETERS()
static_assert(sizeof(FTestMaterialPush) == 4);

MAHO_BEGIN_SHADER_PARAMETERS(FShadeParameters)
	MAHO_INCLUDE_SHADER_PARAMETERS(FTestMaterialPush, Push)
	MAHO_WRITE_BUFFER(ShadedOut)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FReservedParameters)
	MAHO_READ_BUFFER(uMahoMaterial)
MAHO_END_SHADER_PARAMETERS()

// ── Material Axis 3: Four Pipeline Pass Templates ───────────────────────────────────────────

// (a) 2D / UI Main Pass (only admits Domain == "UI" or "Sprite2D" with VF "Sprite2D")
class FSprite2DPassTemplate : public IMaterialPassTemplate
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

	FMaterialPassBindingLayout GetBindingLayout(const FMaterialAsset&,
		const IMaterialVertexFactory& VF, bool bBindless) const noexcept override
	{
		return FMaterialPassBindingLayout::FromParameters<FTestMaterialPush>(VF, bBindless);
	}

	bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
		std::string& OutSource, std::string&) const override
	{
		std::string EvalGlsl;
		Ctx.ShadingModel->EmitEvaluateGlsl(Ctx, EvalGlsl);

		OutSource.clear();
		OutSource += Ctx.VersionHeaderGlsl;
		OutSource += Ctx.StaticSwitchDefinesGlsl;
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
						 "    mp.Time = 0.0; mp.WorldTangent = vec4(1.0, 0.0, 0.0, 1.0);\n"
						 "    mp.CameraPosition = vec3(0.0); mp.ScreenUV = mp.UV0;\n"
						 "    mp.InstanceId  = Params.InstanceId;\n"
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
		H.AppendText("TestPass.Sprite2D.Main.v2");
		return H.Finalize128();
	}
};

// The fallback uses the same fullscreen vertex shader as the real pass so its
// generated fragment outputs can be checked by GPU readback.
class FSpriteOutputPass final : public FSprite2DPassTemplate
{
public:
	explicit FSpriteOutputPass(bool DepthOnly) : bDepthOnly(DepthOnly) {}
	std::string_view GetName() const noexcept override { return bDepthOnly ? "Sprite2D.Depth" : "Sprite2D.Mixed"; }

	std::vector<EShaderStageType> GetRequiredStages(const FMaterialAsset&,
		const FMaterialStaticAnalysisResult&) const override
	{
		if (bDepthOnly) return { EShaderStageType::Vertex };
		return { EShaderStageType::Vertex, EShaderStageType::Fragment };
	}

	bool EmitFallbackStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx, std::string& Out) const override
	{
		if (Stage != EShaderStageType::Vertex) return false;
		Out = Ctx.VersionHeaderGlsl + Ctx.VertexFactoryGlsl +
			"void main() { vec4 p; vec3 w, n; vec2 uv; MahoFetchVertex(p, w, n, uv); gl_Position = p; }\n";
		return true;
	}

	bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
		std::string& Out, std::string&) const override
	{
		if (Stage == EShaderStageType::Vertex) return EmitFallbackStageGlsl(Stage, Ctx, Out);
		if (bDepthOnly || Stage != EShaderStageType::Fragment) return false;
		Out = Ctx.VersionHeaderGlsl +
			"layout(location=0) out uint Id;\n"
			"layout(location=1) out vec4 Color;\n"
			"layout(location=2) out uvec2 Pair;\n"
			"void main() { Id=17u; Color=vec4(0,1,0,1); Pair=uvec2(23u,29u); }\n";
		return true;
	}

	FMaterialHash128 GetCodeHash() const noexcept override
	{
		FMaterialHasher H;
		H.AppendText(GetName());
		return H.Finalize128();
	}

private:
	bool bDepthOnly;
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

	FMaterialPassBindingLayout GetBindingLayout(const FMaterialAsset&,
		const IMaterialVertexFactory& VF, bool bBindless) const noexcept override
	{
		return FMaterialPassBindingLayout::FromParameters<FTestMaterialPush>(VF, bBindless);
	}

	bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
		std::string& OutSource, std::string&) const override
	{
		std::string EvalGlsl;
		Ctx.ShadingModel->EmitEvaluateGlsl(Ctx, EvalGlsl);

		OutSource.clear();
		OutSource += Ctx.VersionHeaderGlsl;
		OutSource += Ctx.StaticSwitchDefinesGlsl;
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
						 "    mv.WorldPos = wp; mv.WorldNormal = n; mv.UV0 = uv; mv.InstanceId = Params.InstanceId;\n"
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
						 "    mp.InstanceId  = Params.InstanceId;\n"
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

	FMaterialPassBindingLayout GetBindingLayout(const FMaterialAsset&,
		const IMaterialVertexFactory& VF, bool bBindless) const noexcept override
	{
		return FMaterialPassBindingLayout::FromParameters<FTestMaterialPush>(VF, bBindless);
	}

	bool EmitStageGlsl(EShaderStageType Stage, const FMaterialEmitContext& Ctx,
		std::string& OutSource, std::string&) const override
	{
		OutSource.clear();
		OutSource += Ctx.VersionHeaderGlsl;
		OutSource += Ctx.StaticSwitchDefinesGlsl;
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
						 "    mp.UV0 = vUV0; mp.VertexColor = vec4(1.0); mp.InstanceId = Params.InstanceId;\n"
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

	FMaterialPassBindingLayout GetBindingLayout(const FMaterialAsset&,
		const IMaterialVertexFactory& VF, bool bBindless) const noexcept override
	{
		return FMaterialPassBindingLayout::FromParameters<FShadeParameters>(VF, bBindless,
			{.Cube = true, .Array2D = true});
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
		OutSource += Ctx.ParameterAbiGlsl;
		OutSource += Ctx.ShadingModelLibraryGlsl;
		OutSource += "void MahoSurface(in FMaterialPixelParams mp, inout FMaterialSurfaceOut surf) {\n";
		OutSource += std::string(Ctx.FindWrappedCodeBlock("Surface"));
		OutSource += "}\n";
		OutSource += EvalGlsl;
		OutSource += "void main() {\n"
					 "    FMaterialPixelParams mp;\n"
					 "    mp.WorldPos = vec3(0.0); mp.WorldNormal = vec3(0.0, 0.0, 1.0);\n"
					 "    mp.UV0 = vec2(0.5); mp.VertexColor = vec4(1.0); mp.InstanceId = Params.InstanceId;\n"
					 "    FMaterialSurfaceOut surf = MahoDefaultSurface();\n"
					 "    MahoSurface(mp, surf);\n"
					 "    uvec4 words = floatBitsToUint(MahoEvaluateShading(surf, mp));\n"
					 "    for (uint i = 0u; i < 4u; ++i) ShadedOut[4u * gl_GlobalInvocationID.x + i] = words[i];\n"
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

// Only graph handles survive into the recorder. This declaration is common
// to raster and compute templates, including the forced non-bindless path.
struct FMaterialGraphInputs
{
	FRDGBufferHandle Globals, Table;
	FRDGTextureHandle White;

	void Read(IRDGPassBuilder& Pass) const
	{
		EXPECT(Pass.ReadBuffer(Globals, ERHIBufferState::UniformRead));
		EXPECT(Pass.ReadBuffer(Table, ERHIBufferState::ShaderRead));
		if (White.IsValid()) EXPECT(Pass.ReadTexture(White));
	}

	void Bind(const FRDGPassContext& Ctx, std::uint32_t TableSlot = 0) const
	{
		Ctx.CommandList.BindUniformBuffer(0, Ctx.GetRHIBuffer(Globals, ERHIBufferState::UniformRead));
		Ctx.CommandList.BindStorageBuffer(TableSlot, Ctx.GetRHIBuffer(Table, ERHIBufferState::ShaderRead));
		if (White.IsValid())
		{
			const auto Texture = Ctx.GetRHITexture(White);
			for (std::uint32_t T = 0; T < 4; ++T) Ctx.CommandList.BindSampledTexture(T, Texture);
		}
	}

	void Check(const FRDGGraphInspectSnapshot& Graph, std::string_view Name,
		std::initializer_list<std::string_view> Outputs) const
	{
		const auto It = std::find_if(Graph.Passes.begin(), Graph.Passes.end(),
			[Name](const FRDGPassInspectInfo& Pass) { return Pass.Name == Name; });
		EXPECT(It != Graph.Passes.end() && It->bAlive);
		const auto& Reads = It->ReadResources;
		EXPECT(std::count(Reads.begin(), Reads.end(), "Material.Globals") == 1);
		EXPECT(std::count(Reads.begin(), Reads.end(), "Material.Table") == 1);
		EXPECT(std::count(Reads.begin(), Reads.end(), "Material.White") == (White.IsValid() ? 1 : 0));
		const auto& Writes = It->WriteResources;
		EXPECT(Writes.size() == Outputs.size());
		for (const auto Output : Outputs) EXPECT(std::count(Writes.begin(), Writes.end(), Output) == 1);
	}
};

void WaitUntilPermutationReady(IMaterialService& Mat, FMaterialInstanceHandle Inst,
	std::string_view Vf, std::string_view Pass)
{
	const auto Deadline = std::chrono::steady_clock::now() + 10s;
	for (;;)
	{
		const auto State = Mat.GetPermutationState(Inst, Vf, Pass);
		if (State == EMaterialPermutationState::Ready) return;
		if (State != EMaterialPermutationState::Pending || std::chrono::steady_clock::now() > Deadline)
		{
			FMaterialServiceInspectSnapshot Snapshot;
			Mat.GetInspectSnapshot(Snapshot);
			std::string Reason = State == EMaterialPermutationState::Pending ? "Timed out"
				: State == EMaterialPermutationState::Failed ? "Failed" : "Unavailable";
			Reason += " material permutation " + std::string(Vf) + "/" + std::string(Pass);
			for (const auto& Job : Snapshot.Jobs)
				if (Job.VertexFactoryName == Vf && Job.PassName == Pass && !Job.Diagnostic.Message.empty())
					Reason += " (" + Job.DebugName + ") " + Job.Diagnostic.Message;
			throw std::runtime_error(Reason);
		}
		Mat.PumpAsyncCompilations();
		std::this_thread::sleep_for(2ms);
	}
}

void CheckRegistrationRollback(IMaterialService& Mat)
{
	// Share the fault counter across passes so map iteration order cannot affect
	// the test. The first permutation has a binding when the second allocation fails.
	struct FFaultPass final : FForward3DPassTemplate
	{
		std::string_view Name;
		unsigned& Countdown;
		FFaultPass(std::string_view InName, unsigned& InCountdown) : Name(InName), Countdown(InCountdown) {}
		std::string_view GetName() const noexcept override { return Name; }
		std::vector<EShaderStageType> GetRequiredStages(const FMaterialAsset& Asset,
			const FMaterialStaticAnalysisResult& Analysis) const override
		{
			if (Countdown && --Countdown == 0) throw std::bad_alloc{};
			return FForward3DPassTemplate::GetRequiredStages(Asset, Analysis);
		}
		bool EmitStageGlsl(EShaderStageType, const FMaterialEmitContext&,
			std::string&, std::string& Error) const override
		{
			Error = "registration rollback diagnostic";
			return false;
		}
	};
	unsigned Countdown = 0;
	FFaultPass A("Rollback.A", Countdown), B("Rollback.B", Countdown);
	FMatMesh3DVF Factory;
	FSimpleLitShadingModel Model;
	FMaterialServiceConfig Config{};
	Config.bEnableAsyncCompile = Config.bEnableAsyncPsoCreate = false;
	Config.InitialMaxInstances = 16;
	Config.InitialMaxParamVec4 = Config.InitialMaxTextureRefs = 64;
	EXPECT(Mat.Initialize(Config) && !Mat.IsGpuReady());
	EXPECT(Mat.RegisterVertexFactory(&Factory) && Mat.RegisterShadingModel(&Model));
	EXPECT(Mat.RegisterPassTemplate(&A) && Mat.RegisterPassTemplate(&B));

	auto Inspect = [&]
	{
		FMaterialServiceInspectSnapshot Result;
		Mat.GetInspectSnapshot(Result);
		return Result;
	};
	auto FailAtStage = [&](auto Register, unsigned FailAt = 2)
	{
		const auto Before = Inspect();
		Countdown = FailAt;
		bool Threw = false;
		try { (void)Register(); }
		catch (const std::bad_alloc&) { Threw = true; }
		EXPECT(Threw && Countdown == 0);
		const auto After = Inspect();
		EXPECT(After.LiveMasterCount == Before.LiveMasterCount && After.LiveInstanceCount == Before.LiveInstanceCount);
		EXPECT(Mat.GetStats().InstanceCount == Before.LiveInstanceCount);
		EXPECT(After.VertexFactoryCount == Before.VertexFactoryCount && After.PassTemplateCount == Before.PassTemplateCount
			&& After.ShadingModelCount == Before.ShadingModelCount && After.Jobs.size() == Before.Jobs.size());
		for (std::size_t I = 0; I < Before.Jobs.size(); ++I)
		{
			const auto& Old = Before.Jobs[I];
			const auto& Current = After.Jobs[I];
			EXPECT(Current.DebugName == Old.DebugName && Current.StateCode == Old.StateCode
				&& Current.Diagnostic.Message == Old.Diagnostic.Message);
		}
	};

	FMaterialAsset Asset{};
	Asset.Name = "M_RegistrationRollback";
	Asset.ShadingModel = Model.GetName();
	Asset.Params = { { "Scale", EMaterialParamType::Float }, { "Map", EMaterialParamType::Texture2D },
		{ "Toggle", EMaterialParamType::Bool, EMaterialParamSpaceType::StaticSwitch },
		{ "Tier", EMaterialParamType::Int, EMaterialParamSpaceType::StaticSwitch } };
	Asset.SetCodeBlock("Surface", "surf.BaseColor = vec3(PARAM_Scale);");
	FailAtStage([&] { return Mat.RegisterMaterial(Asset); });
	const auto OriginalMaster = Mat.RegisterMaterial(Asset);
	EXPECT(OriginalMaster.IsValid() && Mat.UnregisterMaterial(OriginalMaster));
	FailAtStage([&] { return Mat.RegisterMaterial(Asset); });
	FMaterialInstanceAsset Desc{};
	Desc.ParentMaterial = Mat.RegisterMaterial(Asset);
	EXPECT(Desc.ParentMaterial.Index == OriginalMaster.Index && Desc.ParentMaterial != OriginalMaster);
	const auto Parent = Mat.CreateInstance(Desc);
	EXPECT(Parent.IsValid() && Inspect().Jobs.size() == 2);
	Desc.ParentInstance = Parent;
	Desc.Bools.push_back({ "Toggle", true });
	FailAtStage([&] { return Mat.CreateInstance(Desc); });
	EXPECT(Mat.SetInstanceScalar(Parent, "Scale", 2.0f));
	const auto Original = Mat.CreateInstance(Desc);
	const auto OriginalIndex = Mat.GetInstanceIndex(Original);
	EXPECT(Original.IsValid() && Inspect().Jobs.size() == 4 && Mat.DestroyInstance(Original));

	// Exercise a recycled slot repeatedly. A leaked header or either slice
	// would force the 16/64/64 parameter regions to grow during this loop.
	const auto Resizes = Mat.GetStats().SsboResizeCount;
	for (unsigned I = 0; I < 65; ++I) FailAtStage([&] { return Mat.CreateInstance(Desc); });
	const auto Child = Mat.CreateInstance(Desc);
	EXPECT(Child.IsValid() && Child.Index == Original.Index && Child.Generation != Original.Generation);
	EXPECT(Mat.GetInstanceIndex(Child) == OriginalIndex && Mat.GetStats().SsboResizeCount == Resizes);
	EXPECT(Inspect().Jobs.size() == 4 && Mat.SetInstanceScalar(Parent, "Scale", 3.0f));

	// A failed static edit must not change the descriptor inherited by a later child.
	FailAtStage([&] { return Mat.SetInstanceBool(Parent, "Toggle", true); });
	FMaterialInstanceAsset Inherited{};
	Inherited.ParentInstance = Parent;
	Countdown = 2;
	const auto Sibling = Mat.CreateInstance(Inherited);
	EXPECT(Countdown == 2 && Sibling.IsValid() && Mat.DestroyInstance(Sibling));
	Countdown = 0;
	// Fail after preparing a reparent. The original link must still propagate.
	const auto Root = Mat.CreateInstance(Inherited);
	EXPECT(Root.IsValid());
	Inherited.ParentInstance = Child;
	FailAtStage([&] { return Mat.UpdateInstance(Root, Inherited); });
	Inherited.ParentInstance = Root;
	EXPECT(!Mat.UpdateInstance(Parent, Inherited)); // Still a cycle.
	// A valid reverse edge also proves that Root did not stick under Child.
	auto MoveChild = Desc;
	MoveChild.ParentInstance = Root;
	EXPECT(Mat.UpdateInstance(Child, MoveChild) && Mat.UpdateInstance(Child, Desc));
	EXPECT(Mat.DestroyInstance(Root));

	// Removing Child would change its descendant from (true, 2) to (false, 2).
	// Failing its new permutation must preserve both the parent edge and the slots.
	FMaterialInstanceAsset GrandchildDesc;
	GrandchildDesc.ParentInstance = Child;
	GrandchildDesc.Ints.push_back({ "Tier", 2 });
	const auto Grandchild = Mat.CreateInstance(GrandchildDesc);
	EXPECT(Grandchild.IsValid());
	FailAtStage([&] { return Mat.DestroyInstance(Child); });
	EXPECT(Mat.GetInstanceIndex(Child) == OriginalIndex);
	Inherited.ParentInstance = Grandchild;
	EXPECT(!Mat.UpdateInstance(Parent, Inherited));
	EXPECT(Mat.DestroyInstance(Grandchild));

	// Fail first in the master and then while resolving the child's static
	// permutation. No new layout or partial replacement may become visible.
	auto Larger = Asset;
	Larger.Params.push_back({ "World", EMaterialParamType::Mat4 });
	FailAtStage([&] { return Mat.UpdateMaterial(Desc.ParentMaterial, Larger); });
	for (unsigned I = 0; I < 32; ++I)
		FailAtStage([&] { return Mat.UpdateMaterial(Desc.ParentMaterial, Larger); }, 4);
	FMaterialAsset Current;
	EXPECT(Mat.GetMaterial(Desc.ParentMaterial, Current) && !Current.FindParam("World"));
	EXPECT(!Mat.SetInstanceMatrix(Child, "World", FMat4::Identity()));
	EXPECT(Mat.GetStats().SsboResizeCount == Resizes && Mat.GetInstanceIndex(Child) == OriginalIndex);
	EXPECT(Mat.UpdateMaterial(Desc.ParentMaterial, Larger));
	EXPECT(Mat.SetInstanceMatrix(Child, "World", FMat4::Identity()));
	EXPECT(Mat.UpdateMaterial(Desc.ParentMaterial, Asset) && Inspect().Jobs.size() == 4);

	EXPECT(Mat.UnregisterPassTemplate(B.GetName()));
	FailAtStage([&] { return Mat.RegisterPassTemplate(&B); });
	EXPECT(!Mat.FindPassTemplate(B.GetName()) && Mat.RegisterPassTemplate(&B));
	EXPECT(Mat.UnregisterVertexFactory(Factory.GetName()));
	FailAtStage([&] { return Mat.RegisterVertexFactory(&Factory); });
	EXPECT(!Mat.FindVertexFactory(Factory.GetName()) && Mat.RegisterVertexFactory(&Factory));
	EXPECT(Mat.UnregisterShadingModel(Model.GetName()));
	FailAtStage([&] { return Mat.RegisterShadingModel(&Model); });
	EXPECT(!Mat.FindShadingModel(Model.GetName()) && Mat.RegisterShadingModel(&Model));

	// A failed registration sharing an existing failed job must not retry it.
	Mat.PumpAsyncCompilations();
	const auto Failed = Inspect();
	EXPECT(Failed.FailedJobCount == 4);
	for (const auto& Job : Failed.Jobs) EXPECT(Job.Diagnostic.Message == "registration rollback diagnostic");
	FailAtStage([&] { return Mat.RegisterMaterial(Asset); });
	FailAtStage([&] { return Mat.CreateInstance(Desc); });
	EXPECT(Mat.DestroyInstance(Child) && Mat.DestroyInstance(Parent));
	EXPECT(Mat.UnregisterMaterial(Desc.ParentMaterial) && Inspect().Jobs.empty());
	Mat.Shutdown();
}

// Run after the resize benchmark, with an empty parameter pool and no shader templates.
void CheckPackedUniformEdits(IMaterialService& Mat, IRHI& Rhi)
{
	using Type = EMaterialParamType;
	FMaterialAsset Asset{};
	Asset.Name = "M_PackedEdits";
	Asset.Params = {
		{ "AWeight", Type::Float }, { "BUv", Type::Float2 }, { "CTint", Type::Float3 },
		{ "DLayer", Type::Int }, { "EColor", Type::Float4 }, { "FTransformMatrix", Type::Mat4 },
		{ "GMap", Type::Texture2D }
	};
	for (unsigned I = 0; I < 32; ++I)
		Asset.Params.push_back({ "Flag" + std::to_string(100 + I), Type::Bool });
	Asset.SetCodeBlock("Surface", "surf.BaseColor = PARAM_CTint;");
	FMaterialInstanceAsset Desc{};
	Desc.ParentMaterial = Mat.RegisterMaterial(Asset);
	EXPECT(Desc.ParentMaterial.IsValid());
	const auto Create = [&](FMaterialInstanceHandle Parent = {})
	{
		Desc.ParentInstance = Parent;
		const auto Instance = Mat.CreateInstance(Desc);
		EXPECT(Instance.IsValid());
		return Instance;
	};

	// Seven vec4s per instance. Matrix #36 starts at byte 36 * 112 + 48 = 4080.
	// Its isolated edit must set both bit 63 and bit 0 of the next dirty word.
	std::array<FMaterialInstanceHandle, 33> Padding;
	for (auto& Handle : Padding) Handle = Create();
	const auto Root = Create();
	const auto Sibling = Create(Root);
	const auto Child = Create(Root);
	const auto Leaf = Create(Child);
	const auto Snapshot = Mat.GetParameterSnapshot(0);
	EXPECT(Snapshot.Buffer.IsValid() && Snapshot.Buffer != Mat.GetParameterSnapshot(1).Buffer);
	const auto& C = Snapshot.Constants;
	std::vector<std::byte> Table(C.CustomDataOffsetWords * sizeof(std::uint32_t));
	const auto ReadSlot = [&](std::size_t Slot, bool Flush)
	{
		const auto Current = Mat.GetParameterSnapshot(Slot);
		EXPECT(Current.Revision == Snapshot.Revision && Current.Buffer.IsValid());
		EXPECT(Rhi.BeginFrameSlot(Slot));
		if (Flush)
		{
			EXPECT(Mat.TryFlushDirtyParameters(Slot, Current.Revision) == EMaterialFlushResult::Ready);
			EXPECT(!Mat.HasDirtyParameters(Slot));
		}
		EXPECT(Rhi.ReadbackBuffer(Current.Buffer, Table));
		EXPECT(Rhi.SubmitBatches(Slot, {}));
	};
	struct FValues
	{
		FMaterialGpuHeader Header;
		std::array<float, 28> Params;
		std::uint32_t Texture;
	};
	const auto ReadInstance = [&](FMaterialInstanceHandle Handle)
	{
		FValues Values{};
		auto& H = Values.Header;
		const auto Index = Mat.GetInstanceIndex(Handle);
		EXPECT(Index < C.MaxInstances);
		std::memcpy(&H, Table.data() + 4u * C.HeaderOffsetWords + Index * sizeof(H), sizeof(H));
		EXPECT(H.Generation == Handle.Generation && H.ParamVec4Count == 7 && H.TextureRefCount == 1);
		EXPECT(std::uint64_t{H.ParamVec4Offset} + 7 <= C.MaxParamVec4 && H.TextureRefOffset < C.MaxTextureRefs);
		std::memcpy(Values.Params.data(), Table.data() + 4u * C.ParamDataOffsetWords
			+ H.ParamVec4Offset * sizeof(FVec4), sizeof(Values.Params));
		std::memcpy(&Values.Texture, Table.data() + 4u * (C.TextureRefOffsetWords + H.TextureRefOffset),
			sizeof(Values.Texture));
		return Values;
	};

	ReadSlot(0, true);
	ReadSlot(1, true);
	const auto Initial = ReadInstance(Leaf);
	EXPECT((4u * C.ParamDataOffsetWords + Initial.Header.ParamVec4Offset * sizeof(FVec4) + 48u) % 4096u == 4080u);
	// Same-value edits must still establish a local override for future parent changes.
	EXPECT(Mat.SetInstanceScalar(Child, "AWeight", 0.f));
	EXPECT(Mat.SetInstanceBool(Child, "Flag131", false));
	EXPECT(!Mat.HasDirtyParameters(0) && !Mat.HasDirtyParameters(1));
	FMat4 Local{}, Inherited{};
	for (int I = 0; I < 16; ++I)
	{
		Local.M[I] = float(I + 2);
		Inherited.M[I] = -Local.M[I];
	}
	EXPECT(Mat.SetInstanceMatrix(Leaf, "FTransformMatrix", Inherited));
	EXPECT(Mat.SetInstanceMatrix(Leaf, "FTransformMatrix", Local));
	ReadSlot(0, true);
	EXPECT(Mat.HasDirtyParameters(1));
	const auto Edited = ReadInstance(Leaf);
	EXPECT(std::equal(Edited.Params.begin() + 12, Edited.Params.end(), Local.M));
	ReadSlot(1, false);
	EXPECT(ReadInstance(Leaf).Params == Initial.Params && Mat.HasDirtyParameters(1));

	const auto White = Mat.GetDefaultTextureRef(0);
	const auto Normal = Mat.GetDefaultTextureRef(2);
	EXPECT(White.Packed != Normal.Packed);
	EXPECT(Mat.SetInstanceTexture(Child, "GMap", White));
	EXPECT(Mat.SetInstanceScalar(Root, "AWeight", -0.5f));
	// Write backwards so an overlong Float2/Float3 write corrupts a checked neighbour.
	EXPECT(Mat.SetInstanceVector(Root, "EColor", { 7.f, 8.f, 9.f, 10.f }));
	EXPECT(Mat.SetInstanceInt(Root, "DLayer", -123456789));
	EXPECT(Mat.SetInstanceVector(Root, "CTint", { 3.f, 4.f, 5.f, 99.f }));
	EXPECT(Mat.SetInstanceVector(Root, "BUv", { 1.f, 2.f, 99.f, 99.f }));
	EXPECT(Mat.SetInstanceMatrix(Root, "FTransformMatrix", Inherited));
	EXPECT(Mat.SetInstanceTexture(Root, "GMap", Normal));
	EXPECT(Mat.SetInstanceBool(Root, "Flag130", true));
	EXPECT(Mat.SetInstanceBool(Root, "Flag131", true));
	EXPECT(Mat.SetInstanceBool(Root, "Flag100", true));
	EXPECT(Mat.SetInstanceBool(Root, "Flag100", false));
	for (const auto Slot : { 1u, 0u })
	{
		EXPECT(Mat.HasDirtyParameters(Slot));
		ReadSlot(Slot, true);
		for (const auto Handle : { Root, Sibling, Child, Leaf })
		{
			const auto Values = ReadInstance(Handle);
			const auto& P = Values.Params;
			const bool Overridden = Handle == Child || Handle == Leaf;
			EXPECT(P[0] == (Overridden ? 0.f : -0.5f));
			EXPECT(P[1] == 1.f && P[2] == 2.f && P[3] == 3.f && P[4] == 4.f && P[5] == 5.f);
			EXPECT(std::bit_cast<std::int32_t>(P[6]) == -123456789);
			EXPECT(P[7] == 7.f && P[8] == 8.f && P[9] == 9.f && P[10] == 10.f && P[11] == 0.f);
			EXPECT(std::equal(P.begin() + 12, P.end(), Handle == Leaf ? Local.M : Inherited.M));
			EXPECT(Values.Header.BoolBits == (Overridden ? 0x40000000u : 0xc0000000u));
			EXPECT(Values.Texture == (Overridden ? White.Packed : Normal.Packed));
		}
	}
	EXPECT(!Mat.HasDirtyParameters(0) && !Mat.HasDirtyParameters(1));
	for (const auto Handle : { Leaf, Child, Sibling, Root }) EXPECT(Mat.DestroyInstance(Handle));
	for (const auto Handle : Padding) EXPECT(Mat.DestroyInstance(Handle));
	EXPECT(Mat.UnregisterMaterial(Desc.ParentMaterial));
	EXPECT(Rhi.WaitIdle());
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
		{
			auto Compiler = GetShaderCompiler();
			EXPECT(Compiler && Maho::Tests::CheckVertexFactories(*Compiler));
		}

		// Mount an in-memory VFS at /Saved for disk-layer DDC testing.
		const FVFSMountHandle MemMount = Vfs->MountMemory("/Saved", 10);
		EXPECT(MemMount.IsValid());

		FMatSprite2DVF             SpriteVF;
		FMatMesh3DVF               Mesh3DVF;
		FSimpleLitShadingModel     SimpleLitModel;
		FSprite2DPassTemplate      SpritePass;
		FSpriteOutputPass          DepthPass(true), MixedPass(false);
		FForward3DPassTemplate     ForwardPass;
		FAlternateForwardPass      AlternatePass;
		FDeferredGBufferPassTemplate GBufferPass;
		FComputeShadePassTemplate  ComputePass;

		// ═══════════════════════════════════════════════════════════════════════════════════
		// PHASE A: Pure-CPU tests BEFORE RHI device is initialized (`IsGpuReady() == false`)
		// ═══════════════════════════════════════════════════════════════════════════════════
		{
			CheckRegistrationRollback(*Mat);
			FMaterialServiceConfig CpuCfg{};
			CpuCfg.InitialMaxInstances   = 4; // small on purpose to test dynamic growth!
			CpuCfg.InitialMaxParamVec4   = 16;
			CpuCfg.InitialMaxTextureRefs = 8;
			CpuCfg.bEnableAsyncCompile   = false;
			CpuCfg.DdcVirtualDirectory   = "/Saved/MaterialCpuDDC";
			EXPECT(Mat->Initialize(CpuCfg));
			EXPECT(Mat->IsInitialized());
			EXPECT(!Mat->IsGpuReady() && !Mat->HasDirtyParameters(0));

			// Built-in Unlit shading model must be registered by default.
			EXPECT(Mat->FindShadingModel("Unlit") != nullptr);
			EXPECT(Mat->RegisterVertexFactory(&SpriteVF));
			EXPECT(Mat->RegisterVertexFactory(&Mesh3DVF));
			EXPECT(Mat->FindVertexFactory(SpriteVF.GetName()) == &SpriteVF);
			EXPECT(Mat->FindVertexFactory(Mesh3DVF.GetName()) == &Mesh3DVF);
			EXPECT(!Mat->FindVertexFactory("Unknown.Mesh"));
			EXPECT(Mat->RegisterShadingModel(&SimpleLitModel));
			struct FInvalidName final : FSprite2DPassTemplate
			{
				std::string_view GetName() const noexcept override { return {"A\0B", 3}; }
			} InvalidName;
			EXPECT(!Mat->RegisterPassTemplate(&InvalidName));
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

				// The same typed declarations drive the shader, its layout and host bindings.
				std::string CompGlsl;
				FMaterialCompileDiagnostic CompDiag{};
				EXPECT(Mat->CompileCheck(MatA, "Mesh3D", "Compute.Shade", CompDiag,
					nullptr, nullptr, &CompGlsl, true));
				EXPECT(CompDiag.bSuccess);
				EXPECT(CompGlsl.find("layout(offset=0) uint InstanceId;") != std::string::npos);
				EXPECT(CompGlsl.find("binding=" + std::to_string(SpirVBindings::StorageBuffer(0))
					+ ",std430) writeonly buffer") != std::string::npos);
				EXPECT(CompGlsl.find("binding = " + std::to_string(SpirVBindings::StorageBuffer(1))
					+ ") readonly buffer MahoMaterialParamSSBO") != std::string::npos);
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
				CookTarget.PassName = "Sprite2D.Main";
				FMaterialPsoCollection Cooked{};
				Cooked.Name = "CpuOfflineCook";
				EXPECT(Mat->CollectCookPsoRecipes(std::span(&CookTarget, 1u), Cooked) == 0u);
				CookTarget.TargetDesc.Targets.ColorAttachmentCount = 1;
				CookTarget.TargetDesc.Targets.ColorFormats[0] = ERHIFormat::R8G8B8A8_UNorm;
				CookTarget.TargetDesc.Targets.DepthFormat = ERHIFormat::D24_UNorm_S8_UInt;
				CookTarget.TargetDesc.Targets.SampleCount = ERHISampleCount::Count4;
				CookTarget.TargetDesc.bUsePerAttachmentBlend = true;
				CookTarget.TargetDesc.ColorBlendModes[0] = ERHIBlendModeType::Additive;
				CookTarget.TargetDesc.bStencilTest = true;
				CookTarget.TargetDesc.StencilFront.CompareOp = ERHICompareOp::Equal;
				CookTarget.TargetDesc.StencilFront.CompareMask = 7u;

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
				const std::string_view JsonText(reinterpret_cast<const char*>(PsoJsonBytes.data()), PsoJsonBytes.size());
				EXPECT(JsonText.find("\"ColorFormats\"") != std::string_view::npos);
				EXPECT(JsonText.find("\"ColorFormat\"") == std::string_view::npos);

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
					EXPECT(Target.Targets == CookTarget.TargetDesc.Targets);
					EXPECT(Target.bUsePerAttachmentBlend && Target.ColorBlendModes[0] == ERHIBlendModeType::Additive);
					auto Opaque = Collection->Recipes[0];
					Opaque.TargetDesc.ColorBlendModes[0] = static_cast<std::uint32_t>(ERHIBlendModeType::Opaque);
					EXPECT(Opaque.ComputeRecipeId() != Collection->Recipes[0].ComputeRecipeId());
				}
				// Identical shader IR does not determine the fixed-function state.
				// Without a GUID, two names remain distinct across recording and prewarm.
				FMaterialPsoCollection Named;
				auto NamedRecipe = FromBin.Recipes.front();
				NamedRecipe.MaterialGuid = {};
				Named.Recipes.push_back(NamedRecipe);
				NamedRecipe.MaterialName += ".Missing";
				Named.Recipes.push_back(NamedRecipe);
				EXPECT(Named.Recipes[0].ComputeRecipeId() != Named.Recipes[1].ComputeRecipeId());
				EXPECT(Mat->PrewarmPsoCollection(Named) == 1u);
				EXPECT(Mat->GetPrewarmProgress().Skipped == 1u && Mat->GetPrewarmProgress().Total == 2u);
				EXPECT(FromBin.Recipes[0].TargetDesc.bStencilTest);
				EXPECT(FromBin.Recipes[0].TargetDesc.StencilFront.CompareMask == 7u);
				EXPECT(FromJson.Version == KMaterialPsoCollectionVersion && FromBin.Version == FromJson.Version);
				FMaterialPipelineTargetDesc DepthOnly{};
				DepthOnly.Targets.DepthFormat = ERHIFormat::D32_SFloat;
				const auto DepthRecipe = FMaterialPsoTargetDesc::FromTargetDesc(DepthOnly);
				EXPECT(DepthRecipe.ColorFormats.empty() && DepthRecipe.ToTargetDesc().Targets == DepthOnly.Targets);
				auto Malformed = FromBin;
				Malformed.Recipes[0].TargetDesc.ColorFormats.resize(KMaxRHIColorAttachments + 1,
					static_cast<std::uint32_t>(ERHIFormat::R8G8B8A8_UNorm));
				Malformed.Recipes[1].TargetDesc.SampleCount = 257u;
				const auto AddMalformed = [&](auto Edit)
				{
					Edit(Malformed.Recipes.emplace_back(FromBin.Recipes.front()).TargetDesc);
				};
				AddMalformed([](auto& T) { T.Topology = 256u; });
				AddMalformed([](auto& T) { T.PolygonMode = 2u; });
				AddMalformed([](auto& T) { T.FrontFace = 256u; });
				AddMalformed([](auto& T) { T.bOverrideCull = true; T.CullMode = 256u; });
				AddMalformed([](auto& T) { T.bUsePerAttachmentBlend = false; T.bOverrideBlend = true; T.BlendMode = 256u; });
				AddMalformed([](auto& T) { T.ColorBlendModes[0] = 256u; });
				AddMalformed([](auto& T) { T.StencilFront.PassOp = 256u; });
				AddMalformed([](auto& T) { T.StencilFront.FailOp = 8u; });
				AddMalformed([](auto& T) { T.StencilBack.DepthFailOp = 256u; });
				AddMalformed([](auto& T) { T.StencilBack.CompareOp = 8u; });
				for (const auto& Recipe : Malformed.Recipes) EXPECT(!Recipe.TargetDesc.ToTargetDesc().Targets.IsValid());
				EXPECT(Mat->PrewarmPsoCollection(Malformed) == 0u);
				const auto Rejected = Mat->GetPrewarmProgress();
				EXPECT(Rejected.IsFinished() && Rejected.Failed == Malformed.Recipes.size() && Rejected.CacheHits == 0);
				FromBin.Version = KMaterialPsoCollectionVersion - 1;
				EXPECT(!Mat->SerializePsoCollection(FromBin, EMaterialCodecFormat::Binary, PsoBinBytes));
				EXPECT(PsoBinBytes.empty());
				EXPECT(Mat->PrewarmPsoCollection(FromBin) == 0u);

				// Vertex-only templates can cook depth-only recipes, never color.
				EXPECT(Mat->RegisterPassTemplate(&DepthPass));
				FMaterialCookPassTarget DepthCook{ std::string(DepthPass.GetName()), false, DepthOnly };
				FMaterialPsoCollection DepthRecipes{};
				EXPECT(Mat->CollectCookPsoRecipes(std::span(&DepthCook, 1u), DepthRecipes) == 2u);
				DepthCook.TargetDesc = CookTarget.TargetDesc;
				EXPECT(Mat->CollectCookPsoRecipes(std::span(&DepthCook, 1u), DepthRecipes) == 0u);
				DepthRecipes.Recipes[0].TargetDesc = Cooked.Recipes[0].TargetDesc;
				DepthRecipes.Recipes[1].TargetDesc.DepthCompareOp = 256u;
				EXPECT(Mat->PrewarmPsoCollection(DepthRecipes) == 0u);
				EXPECT(Mat->GetPrewarmProgress().Failed == 2u);
				EXPECT(Mat->UnregisterPassTemplate(DepthPass.GetName()));

				for (const bool Bindless : {false, true})
				{
					auto Typed = ComputePass.GetBindingLayout(MatA, Mesh3DVF, Bindless);
					EXPECT(Typed.IsValid(Bindless));
					EXPECT(Typed.Layout.PushConstantBytes == sizeof(FTestMaterialPush));
					EXPECT(Typed.Layout.StorageBufferBindingCount == 2 && Typed.MaterialParamSsboSlot == 1);
					EXPECT(Typed.Layout.SampledTextureBindingCount == (Bindless ? 2u : 6u));
					EXPECT(Typed.GetParameterBindings().size() == 2);
					EXPECT(Typed.GetParameterBindings()[1].Active && Typed.GetParameterBindings()[1].Slot == 0);
					Typed.MaterialParamSsboSlot = 0;
					EXPECT(!Typed.IsValid(Bindless)); // overlaps the extra output buffer
					auto Reserved = FMaterialPassBindingLayout::FromParameters<FReservedParameters>(Mesh3DVF, Bindless);
					EXPECT(!Reserved.IsValid(Bindless) && Reserved.GetError().find("uMahoMaterial") != std::string::npos);
				}
				struct FConflictPass final : FForward3DPassTemplate
				{
					std::string_view GetName() const noexcept override { return "Test.Conflict"; }
					FMaterialPassBindingLayout GetBindingLayout(const FMaterialAsset&,
						const IMaterialVertexFactory& VF, bool bBindless) const noexcept override
					{
						auto Result = FMaterialPassBindingLayout::FromParameters<FShadeParameters>(VF, bBindless);
						Result.MaterialParamSsboSlot = 0;
						return Result;
					}
				} ConflictPass;
				EXPECT(Mat->RegisterPassTemplate(&ConflictPass));
				FMaterialCompileDiagnostic Conflict{};
				EXPECT(!Mat->CompileCheck(MatA, "Mesh3D", ConflictPass.GetName(), Conflict));
				EXPECT(!Conflict.bSuccess && Conflict.Section == "Template"
					&& Conflict.Message == "invalid material parameter layout");
				EXPECT(Mat->UnregisterPassTemplate(ConflictPass.GetName()));

				EXPECT(!FMaterialPassBindingLayout{}.IsValid(false));
				auto Invalid = FMaterialPassBindingLayout::FromParameters<FTestMaterialPush>(Mesh3DVF, false);
				EXPECT(Invalid.IsValid(false));
				Invalid.MaterialTextureBaseSlot = 0xffffffffu;
				EXPECT(!Invalid.IsValid(false));
				Invalid.MaterialTextureBaseSlot = 0;
				Invalid.MaterialCubeTextureSlot = 2;
				EXPECT(!Invalid.IsValid(false)); // overlaps the 2D range
				Invalid.MaterialCubeTextureSlot = KMaterialInvalidSlot;
				Invalid.Layout.PushConstantBytes = 3;
				EXPECT(!Invalid.IsValid(false));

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
			FThreadedServer Releaser("MaterialReleaseTest");
			EXPECT(Releaser.Initialize());
			std::binary_semaphore Started{0}, Finished{0};
			bool Released = false;
			EXPECT(Releaser.TryPost([&, Lease = GetMaterialService()]() mutable
			{
				Started.release();
				Released = Lease && Lease->UnregisterPassTemplate(Blocked.GetName());
				Finished.release();
			}));
			EXPECT(Started.try_acquire_for(5s));
			const bool EarlyRelease = Finished.try_acquire_for(10ms);
			Blocked.Resume.release();
			Checker.Shutdown();
			Releaser.Shutdown();
			EXPECT(!EarlyRelease && Released && Checked && Blocked.Calls == 2);
			EXPECT(!Mat->FindPassTemplate(Blocked.GetName()));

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
			if (Revised.Calls != 2 || Mat->GetStats().ShaderCompileCount != 1)
			{
				const auto Stats = Mat->GetStats();
				std::fprintf(stderr, "revised calls=%u compile=%u hits=%u misses=%u pending=%u\n",
					Revised.Calls, Stats.ShaderCompileCount, Stats.DdcHits, Stats.DdcMisses, Stats.PendingCompiles);
			}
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
		const auto WaitForGraph = [&Rdg, &Rhi]
		{
			// Even a failed submission can have queued work. Drain both sides
			// before checking results or releasing any material inputs.
			const bool Submitted = Rdg->WaitForSubmissions();
			const bool Idle = Rhi->WaitIdle();
			EXPECT(Submitted && Idle);
		};
		const auto PrepareParameters = [&Mat, &Rhi](FRDGBuilder& Graph)
		{
			const auto Slot = Graph.GetSlot();
			const auto Snapshot = Mat->GetParameterSnapshot(Slot);
			const auto& Constants = Snapshot.Constants;
			EXPECT(Snapshot.Buffer.IsValid() && Snapshot.Revision && Constants.LayoutMagic == KMaterialLayoutMagic);
			if (Mat->HasDirtyParameters(Slot))
			{
				EXPECT(Graph.OnSlotReady([Service = &*Mat, Slot, Revision = Snapshot.Revision]
				{
					return Service->TryFlushDirtyParameters(Slot, Revision) == EMaterialFlushResult::Ready;
				}));
			}

			// The constants and table come from the same allocation revision.
			// RDG owns the constants and stages them after slot admission.
			FMaterialGraphInputs Inputs;
			Inputs.Globals = Graph.CreateTransientBuffer({sizeof(Constants), ERHIBufferUsage::Uniform,
				ERHIMemoryUsage::CpuToGpu, "Material.Globals"}, std::as_bytes(std::span(&Constants, 1)));
			Inputs.Table = Graph.ImportExternalBuffer("Material.Table", Snapshot.Buffer,
				Snapshot.BufferDesc, ERHIBufferState::ShaderRead);
			EXPECT(Inputs.Globals.IsValid() && Inputs.Table.IsValid());
			if (!Rhi->GetCapabilities().bBindless)
			{
				FRHITextureDesc Desc{};
				Desc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
				Inputs.White = Graph.ImportExternalTexture("Material.White", Mat->GetDefaultWhiteTexture(),
					Desc, ERHITextureState::ShaderRead);
				EXPECT(Inputs.White.IsValid());
			}
			return Inputs;
		};
		{
			FRHIInitDesc RhiInit{};
			RhiInit.FramesInFlight      = 2;
			RhiInit.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
			EXPECT(Rhi->Initialize(std::move(RhiInit)));
			EXPECT(Rhi->IsInitialized());
			EXPECT(Rdg->Initialize(WorkerPool()));
			EXPECT(Maho::Tests::CheckVertexInputs(*Rdg));
			{
				auto Compiler = GetShaderCompiler();
				EXPECT(Compiler);
				EXPECT(Maho::Tests::CheckVertexRaster(*Rdg, *Rhi, *Compiler, Tasks));
				EXPECT(Maho::Tests::CheckVertexCompute(*Rdg, *Rhi, *Compiler, Tasks));
			}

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
			EXPECT(!Mat->GetParameterSnapshot(Rhi->GetFramesInFlight()).Buffer.IsValid());
			EXPECT(Rhi->BeginFrameSlot(1));
			// The initial shadow is all zero. Seed a nonzero word so a lost
			// retry cannot accidentally pass on a zero-filled GPU allocation.
			const auto PendingBuffer = Mat->GetParameterSnapshot(1).Buffer;
			std::uint32_t InitialWord = 0xa5a5a5a5u;
			EXPECT(Rhi->WriteHostBuffer(PendingBuffer, std::as_bytes(std::span(&InitialWord, 1))));
			EXPECT(Rhi->SubmitBatches(1, {}));
			EXPECT(Mat->HasDirtyParameters(1));
			const auto Retry = Mat->TryFlushDirtyParameters(1);
			EXPECT(Retry == EMaterialFlushResult::SlotBusy || Retry == EMaterialFlushResult::Ready);
			EXPECT(Mat->HasDirtyParameters(1) == (Retry == EMaterialFlushResult::SlotBusy));
			if (Retry == EMaterialFlushResult::Ready) EXPECT(Rhi->IsSlotComplete(1));
			EXPECT(Rhi->BeginFrameSlot(1));
			EXPECT(Mat->TryFlushDirtyParameters(1) == EMaterialFlushResult::Ready);
			EXPECT(Rhi->ReadbackBuffer(PendingBuffer, std::as_writable_bytes(std::span(&InitialWord, 1))));
			EXPECT(InitialWord == 0u);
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
				for (unsigned I = 0; I < (std::max)(4096u, Captured.Constants.MaxInstances); ++I)
				{
					Extra.push_back(Mat->CreateInstance(Desc));
					EXPECT(Extra.back().IsValid());
				}
				const auto Resized = Mat->GetParameterSnapshot(0);
				EXPECT(Resized.Revision != Captured.Revision && Resized.Buffer != Captured.Buffer);
				EXPECT(Mat->TryFlushDirtyParameters(0, Captured.Revision) == EMaterialFlushResult::StaleSnapshot);
				EXPECT(Mat->HasDirtyParameters(0));
				EXPECT(ReadScalar(Parent) == 0.75f);

				// Exercise the same material edit pattern with contiguous and
				// permuted instance order. Keep the second ring slot pending.
				for (const unsigned Step : {1u, 4051u})
				{
					EXPECT(Rhi->BeginFrameSlot(0));
					std::array<double, 17> EditUs{}, UploadUs{};
					using Clock = std::chrono::steady_clock;
					for (std::size_t Round = 0; Round <= EditUs.size(); ++Round)
					{
						const auto Start = Clock::now();
						for (unsigned I = 0; I < 4096; ++I)
						{
							const unsigned Index = (I * Step) & 4095u;
							EXPECT(Mat->SetInstanceScalar(Extra[Index], "S", static_cast<float>(Index + Round)));
						}
						const auto Edited = Clock::now();
						EXPECT(Mat->TryFlushDirtyParameters(0, Resized.Revision) == EMaterialFlushResult::Ready);
						const auto Uploaded = Clock::now();
						if (Round == 0) continue;
						EditUs[Round - 1] = std::chrono::duration<double, std::micro>(Edited - Start).count();
						UploadUs[Round - 1] = std::chrono::duration<double, std::micro>(Uploaded - Edited).count();
					}
					EXPECT(!Mat->HasDirtyParameters(0) && Mat->HasDirtyParameters(1));
					std::sort(EditUs.begin(), EditUs.end());
					std::sort(UploadUs.begin(), UploadUs.end());
					std::printf("Material edits=4096 step=%u update_us_p50=%.2f p95=%.2f flush_us_p50=%.2f p95=%.2f\n",
						Step, EditUs[8], EditUs[16], UploadUs[8], UploadUs[16]);
					EXPECT(Rhi->SubmitBatches(0, {}));
					for (unsigned I : {0u, 1777u, 4095u})
						EXPECT(ReadScalar(Extra[I]) == static_cast<float>(I + EditUs.size()));
				}

				// 65 disjoint uploads exercise two complete batches and one tail.
				// Measure only the host flush and verify edited and untouched data.
				EXPECT(Rhi->BeginFrameSlot(0));
				std::array<double, 25> FlushUs{};
				for (std::size_t Iteration = 0; Iteration < FlushUs.size(); ++Iteration)
				{
					for (std::size_t I = 0; I < 260; I += 4)
						EXPECT(Mat->SetInstanceCustomData(Extra[I],
							{float(I + 1), float(Iteration), -1.f, 3.f}, {}, {}, {}));
					EXPECT(Mat->HasDirtyParameters(0));
					const auto Start = std::chrono::steady_clock::now();
					EXPECT(Mat->TryFlushDirtyParameters(0, Resized.Revision) == EMaterialFlushResult::Ready);
					FlushUs[Iteration] = std::chrono::duration<double, std::micro>(
						std::chrono::steady_clock::now() - Start).count();
					EXPECT(!Mat->HasDirtyParameters(0));
				}
				std::sort(FlushUs.begin(), FlushUs.end());
				std::printf("material sparse writes=65 repeats=25 median_us=%.3f\n", FlushUs[FlushUs.size() / 2]);
				std::vector<FVec4> Values(Resized.Constants.MaxInstances * KMaterialCustomDataVec4Count);
				EXPECT(Rhi->ReadbackBuffer(Resized.Buffer, std::as_writable_bytes(std::span(Values)),
					4u * Resized.Constants.CustomDataOffsetWords));
				for (std::size_t I = 0; I < 260; ++I)
				{
					const auto Index = Mat->GetInstanceIndex(Extra[I]);
					EXPECT(Index < Resized.Constants.MaxInstances);
					const auto Expected = I % 4 ? FVec4{} : FVec4{float(I + 1), 24.f, -1.f, 3.f};
					EXPECT(Values[Index * KMaterialCustomDataVec4Count] == Expected);
				}
				EXPECT(Rhi->SubmitBatches(0, {}));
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
			CheckPackedUniformEdits(*Mat, *Rhi);

			EXPECT(Mat->RegisterVertexFactory(&SpriteVF));
			EXPECT(Mat->RegisterVertexFactory(&Mesh3DVF));
			EXPECT(Mat->RegisterShadingModel(&SimpleLitModel));
			EXPECT(Mat->RegisterPassTemplate(&SpritePass));
			EXPECT(Mat->RegisterPassTemplate(&ForwardPass));
			EXPECT(Mat->RegisterPassTemplate(&GBufferPass));
			EXPECT(Mat->RegisterPassTemplate(&ComputePass));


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

			// A valid target cannot bypass pass pruning. An empty target cannot
			// implicitly acquire a color attachment, even on a valid sprite pass.
			{
				FMaterialPipelineTargetDesc T{};
				EXPECT(!Mat->GetGraphicsPipeline(SpriteInst, "Sprite2D", "Sprite2D.Main", T, EMaterialPipelinePolicy::AllowFallback).IsValid());
				T.Targets.ColorAttachmentCount = 1;
				T.Targets.ColorFormats[0] = ERHIFormat::R8G8B8A8_UNorm;
				EXPECT(!Mat->GetGraphicsPipeline(SpriteInst, "Mesh3D", "Forward3D.Main", T, EMaterialPipelinePolicy::AllowFallback).IsValid());
			}

			// Use the same texture description for creation and graph import.
			FRHITextureDesc ColorRtDesc{};
			ColorRtDesc.Width  = 32;
			ColorRtDesc.Height = 32;
			ColorRtDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
			ColorRtDesc.Usage  = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc | ERHITextureUsage::Sampled;
			auto MakeColorRt = [&](const char* Name)
			{
				auto D = ColorRtDesc;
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

			// No pass-specific physical bindings or extra buffer layout arithmetic.
			const auto ComputeLayout = ComputePass.GetBindingLayout(SurfaceMat, Mesh3DVF, Rhi->GetCapabilities().bBindless);
			const auto OutputSlot = ComputeLayout.GetParameterBindings()[1].Slot;
			const auto TableSlot = ComputeLayout.MaterialParamSsboSlot;
			auto RenderAllFourPipelines = [&](FMaterialInstanceHandle ActiveSurfInst)
			{
				Mat->PumpAsyncCompilations();

				const FRHIComputePipelineHandle PsoCompute = Mat->GetComputePipeline(
					ActiveSurfInst, "Mesh3D", "Compute.Shade", EMaterialPipelinePolicy::AllowFallback);

				EXPECT(PsoCompute.IsValid());

				const FTestMaterialPush PushSprite{ Mat->GetInstanceIndex(SpriteInst) };
				const FTestMaterialPush PushSurf{ Mat->GetInstanceIndex(ActiveSurfInst) };

				{
					FRDGBuilder Graph(*Rdg);
					EXPECT(Graph);
					const auto Slot = Graph.GetSlot();
					const auto Material = PrepareParameters(Graph);

					const auto hSprite = Graph.ImportExternalTexture("RtSprite", RtSprite, ColorRtDesc, ERHITextureState::Undefined);
					const auto hFwd    = Graph.ImportExternalTexture("RtForward", RtForward, ColorRtDesc, ERHITextureState::Undefined);
					const auto hGB0    = Graph.ImportExternalTexture("RtGBuf0", RtGBuf0, ColorRtDesc, ERHITextureState::Undefined);
					const auto hGB1    = Graph.ImportExternalTexture("RtGBuf1", RtGBuf1, ColorRtDesc, ERHITextureState::Undefined);
					const auto hDepth  = Graph.ImportExternalTexture("Depth", DepthTex, DepthDesc, ERHITextureState::Undefined);
					const auto hComp   = Graph.ImportExternalBuffer("CompOut", CompOutBuf, CompOutDesc, ERHIBufferState::Undefined);

					// 2D / UI Sprite
					FRDGRenderTargetBindingSlots SpriteSlots{};
					SpriteSlots[0] = { hSprite, ERHILoadOp::Clear, ERHIStoreOp::Store, {} };
					EXPECT(Graph.AddPass("Mat.Sprite2D", SpriteSlots,
						[=, &Mat](IRDGPassBuilder& B, const FRHIRenderTargetLayout& Layout) -> FRDGExecuteFn
						{
							Material.Read(B);
							FMaterialPipelineTargetDesc Target{ .Targets = Layout };
							Target.bOverrideDepth = true;
							const auto Pso = Mat->GetGraphicsPipeline(
								SpriteInst, "Sprite2D", "Sprite2D.Main", Target, EMaterialPipelinePolicy::AllowFallback);
							EXPECT(Pso.IsValid());
							Target.bDepthBias = true;
							Target.DepthBiasConstant = 4.f;
							Target.DepthBiasSlope = 0.5f;
							Target.DepthCompareOp = ERHICompareOp::Less;
							EXPECT(Mat->IsGraphicsPipelineReady(SpriteInst, "Sprite2D", "Sprite2D.Main", Target));
							EXPECT(Mat->GetGraphicsPipeline(SpriteInst, "Sprite2D", "Sprite2D.Main", Target, EMaterialPipelinePolicy::AllowFallback) == Pso);
							Target.DepthCompareOp = static_cast<ERHICompareOp>(255);
							EXPECT(!Mat->IsGraphicsPipelineReady(SpriteInst, "Sprite2D", "Sprite2D.Main", Target));
							EXPECT(!Mat->GetGraphicsPipeline(SpriteInst, "Sprite2D", "Sprite2D.Main", Target, EMaterialPipelinePolicy::AllowFallback).IsValid());
							return [=](const FRDGPassContext& Ctx)
							{
								IRHIPassCommands& Cmd = Ctx.CommandList;
								Cmd.SetViewport(0, 0, 32, 32); Cmd.SetScissor(0, 0, 32, 32);
								Cmd.BindPipeline(Pso);
								Material.Bind(Ctx);
								Cmd.PushConstants(0, std::as_bytes(std::span(&PushSprite, 1)));
								Cmd.Draw(3u);
							};
						}));

					Tests::FTriangleBuffers Inputs{};
					EXPECT(Tests::AddTriangleUpload(Graph.View(), Inputs));

					// Both mesh passes derive their PSOs from the bound color and depth textures.
					auto MeshSetup = [=, &Mat](std::string_view PassName)
					{
						return [=, &Mat](IRDGPassBuilder& B, const FRHIRenderTargetLayout& Layout) -> FRDGExecuteFn
						{
							Material.Read(B);
							EXPECT(Inputs.Read(B));
							FMaterialPipelineTargetDesc Target{ .Targets = Layout };
							Target.DepthCompareOp = ERHICompareOp::GreaterOrEqual;
							const auto Pso = Mat->GetGraphicsPipeline(
								ActiveSurfInst, "Mesh3D", PassName, Target, EMaterialPipelinePolicy::AllowFallback);
							EXPECT(Pso.IsValid());
							return [=](const FRDGPassContext& Ctx)
							{
								IRHIPassCommands& Cmd = Ctx.CommandList;
								Cmd.SetViewport(0, 0, 32, 32); Cmd.SetScissor(0, 0, 32, 32);
								Cmd.BindPipeline(Pso);
								Material.Bind(Ctx);
								Cmd.PushConstants(0, std::as_bytes(std::span(&PushSurf, 1)));
								EXPECT(Inputs.Bind(Ctx));
								Cmd.DrawIndexed(Tests::FTriangleData::IndexCount);
							};
						};
					};
					FRDGRenderTargetBindingSlots ForwardSlots{};
					ForwardSlots[0] = { hFwd, ERHILoadOp::Clear, ERHIStoreOp::Store, {} };
					ForwardSlots.DepthStencil = { hDepth, ERHILoadOp::Clear, ERHIStoreOp::Store, 0.f };
					EXPECT(Graph.AddPass("Mat.Forward3D", ForwardSlots, MeshSetup("Forward3D.Main")));

					FRDGRenderTargetBindingSlots GBufferSlots{};
					GBufferSlots[0] = { hGB0, ERHILoadOp::Clear, ERHIStoreOp::Store, {} };
					GBufferSlots[1] = { hGB1, ERHILoadOp::Clear, ERHIStoreOp::Store, {} };
					GBufferSlots.DepthStencil = ForwardSlots.DepthStencil;
					EXPECT(Graph.AddPass("Mat.DeferredGBuffer", GBufferSlots, MeshSetup("Deferred3D.GBuffer")));

					EXPECT(Graph.AddPass("Mat.ComputeShade",
						[=](IRDGPassBuilder& B) -> FRDGExecuteFn
						{
							Material.Read(B);
							EXPECT(B.WriteBuffer(hComp, ERHIBufferState::StorageReadWrite));
							return [=](const FRDGPassContext& Ctx)
							{
								IRHIPassCommands& Cmd = Ctx.CommandList;
								Cmd.BindComputePipeline(PsoCompute);
								Material.Bind(Ctx, TableSlot);
								Cmd.BindStorageBuffer(OutputSlot, Ctx.GetRHIBuffer(hComp, ERHIBufferState::StorageReadWrite));
								Cmd.PushConstants(0, std::as_bytes(std::span(&PushSurf, 1)));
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

					const auto Run = Graph.Execute(Tasks);
					WaitForGraph();
					EXPECT(Run && !Mat->HasDirtyParameters(Slot));
					FRDGGraphInspectSnapshot Snapshot;
					EXPECT(Rdg->GetLastCompiledGraphSnapshot(Snapshot) && Snapshot.GraphId == Run.GraphId);
					Material.Check(Snapshot, "Mat.Sprite2D", {"RtSprite"});
					Material.Check(Snapshot, "Mat.Forward3D", {"RtForward", "Depth"});
					Material.Check(Snapshot, "Mat.DeferredGBuffer", {"RtGBuf0", "RtGBuf1", "Depth"});
					Material.Check(Snapshot, "Mat.ComputeShade", {"CompOut"});
				}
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
			FwdTarget.Targets.ColorAttachmentCount = 1;
			FwdTarget.Targets.ColorFormats[0] = ColorRtDesc.Format;
			FwdTarget.Targets.DepthFormat = DepthDesc.Format;
			FwdTarget.Targets.SampleCount = ColorRtDesc.SampleCount;
			FwdTarget.DepthCompareOp = ERHICompareOp::GreaterOrEqual;
			EXPECT(Mat->IsGraphicsPipelineReady(SurfInst, "Mesh3D", "Forward3D.Main", FwdTarget));
			auto DifferentTarget = FwdTarget;
			DifferentTarget.Targets.ColorFormats[0] = ERHIFormat::B8G8R8A8_UNorm;
			EXPECT(!Mat->IsGraphicsPipelineReady(SurfInst, "Mesh3D", "Forward3D.Main", DifferentTarget));
			DifferentTarget = FwdTarget;
			DifferentTarget.Targets.SampleCount = ERHISampleCount::Count4;
			EXPECT(!Mat->IsGraphicsPipelineReady(SurfInst, "Mesh3D", "Forward3D.Main", DifferentTarget));
			DifferentTarget = FwdTarget;
			DifferentTarget.Targets.DepthFormat = ERHIFormat::Unknown;
			EXPECT(!Mat->IsGraphicsPipelineReady(SurfInst, "Mesh3D", "Forward3D.Main", DifferentTarget));
			const FRHIPipelineHandle PsoBeforeHotReload = Mat->GetGraphicsPipeline(
				SurfInst, "Mesh3D", "Forward3D.Main", FwdTarget, EMaterialPipelinePolicy::AllowFallback);

			auto Graphics = [&](auto Instance)
			{
				return Mat->GetGraphicsPipeline(Instance, "Mesh3D", ForwardPass.GetName(), FwdTarget, EMaterialPipelinePolicy::AllowFallback);
			};
			auto Compute = [&](auto Instance)
			{
				return Mat->GetComputePipeline(Instance, "Mesh3D", ComputePass.GetName(), EMaterialPipelinePolicy::AllowFallback);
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

			// Requests are exact by default. A previous PSO is visible only by explicit policy.
			EXPECT(!Mat->GetGraphicsPipeline(SurfInst, "Mesh3D", ForwardPass.GetName(), FwdTarget).IsValid());
			EXPECT(!Mat->GetComputePipeline(BoostInst, "Mesh3D", ComputePass.GetName()).IsValid());
			EXPECT(Mat->GetInstanceIndex(Neighbor, SurfaceMaster) == KMaterialInvalidSlot);
			EXPECT(Mat->GetInstanceIndex(Neighbor, NeighborDesc.ParentMaterial) == Mat->GetInstanceIndex(Neighbor));
			const FRHIPipelineHandle PsoDuringHotReload = Mat->GetGraphicsPipeline(
				SurfInst, "Mesh3D", "Forward3D.Main", FwdTarget, EMaterialPipelinePolicy::AllowFallback);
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
			const auto GBufferRecipe = std::find_if(LoadedCollection.Recipes.begin(), LoadedCollection.Recipes.end(),
				[&](const auto& Recipe) { return Recipe.PassName == GBufferPass.GetName(); });
			EXPECT(GBufferRecipe != LoadedCollection.Recipes.end());
			const auto GBufferLayout = GBufferRecipe->TargetDesc.ToTargetDesc().Targets;
			EXPECT(GBufferLayout.ColorAttachmentCount == 2 && GBufferLayout.ColorFormats[0] == ColorRtDesc.Format
				&& GBufferLayout.ColorFormats[1] == ColorRtDesc.Format && GBufferLayout.DepthFormat == DepthDesc.Format
				&& GBufferLayout.SampleCount == ColorRtDesc.SampleCount);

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

			// Prepare the two mesh graphics requests together. Building the second
			// request fails after the first has entered the async dispatch path.
			WaitUntilPermutationReady(*Mat, ReloadSurfInst, "Mesh3D", ForwardPass.GetName());
			WaitUntilPermutationReady(*Mat, ReloadSurfInst, "Mesh3D", GBufferPass.GetName());
			std::stable_partition(LoadedCollection.Recipes.begin(), LoadedCollection.Recipes.end(),
				[](const auto& Recipe) { return Recipe.VertexFactoryName == "Mesh3D" && !Recipe.bCompute; });
			// A failure building the batch itself must settle its progress even
			// when the caller pumps once more before retrying the same collection.
			// Each graphics recipe first freezes its binding layout and then
			// requests the PSO layout. Fail the second recipe's PSO request.
			Mesh3DVF.FailLayoutCountdown = 4;
			bool FailedPrewarm = false;
			try { (void)Mat->PrewarmPsoCollection(LoadedCollection); }
			catch (const std::bad_alloc&) { FailedPrewarm = true; }
			EXPECT(FailedPrewarm && Mat->GetPrewarmProgress().IsFinished());
			Mat->PumpAsyncCompilations();
			EXPECT(Mat->GetPrewarmProgress().IsFinished() && Mat->GetPrewarmProgress().Failed >= 2u);
			EXPECT(Mat->GetStats().PendingPsoCreates == 0u);

			// Kick off loading-screen prewarm from the deserialized PSO collection!
			const std::uint32_t PrewarmQueued = Mat->PrewarmPsoCollection(LoadedCollection);
			EXPECT(PrewarmQueued >= 4u);
			Mesh3DVF.FailLayoutCountdown = 2;
			bool FailedSecondLayout = false;
			try { Mat->PumpAsyncCompilations(); }
			catch (const std::bad_alloc&) { FailedSecondLayout = true; }
			EXPECT(FailedSecondLayout && Mat->GetStats().PendingPsoCreates == 1u);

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
			EXPECT(Mat->GetStats().AsyncPsoBuilds >= 4u && Mat->GetStats().PendingPsoCreates == 0u);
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

			// Neither malformed request may alias the already cached opaque triangle PSO.
			FMaterialPsoCollection InvalidVariants{};
			InvalidVariants.Recipes = { *GBufferRecipe, *GBufferRecipe };
			auto& PerAttachment = InvalidVariants.Recipes[0].TargetDesc;
			PerAttachment.bUsePerAttachmentBlend = true;
			PerAttachment.ColorBlendModes[0] = 256u;
			InvalidVariants.Recipes[1].TargetDesc.Topology = 256u;
			EXPECT(Mat->PrewarmPsoCollection(InvalidVariants) == 0u);
			const auto InvalidProgress = Mat->GetPrewarmProgress();
			EXPECT(InvalidProgress.IsFinished() && InvalidProgress.Failed == 2 && InvalidProgress.CacheHits == 0);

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
				return Mat->GetGraphicsPipeline(ReloadSurfInst, "Mesh3D", Pass, UnrecordedTarget, EMaterialPipelinePolicy::AllowFallback);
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
			WaitForGraph();
			Mat->PumpAsyncCompilations();
			EXPECT(LiveGraphics() == LiveBefore + 2);

			// Vertex-only passes must reject color even while waiting for the shader.
			EXPECT(Mat->RegisterPassTemplate(&DepthPass));
			const auto GetDepth = [&](const FMaterialPipelineTargetDesc& Target)
			{
				return Mat->GetGraphicsPipeline(ReloadSpriteInst, "Sprite2D", DepthPass.GetName(), Target, EMaterialPipelinePolicy::AllowFallback);
			};
			EXPECT(!GetDepth(FwdTarget).IsValid());
			WaitUntilPermutationReady(*Mat, ReloadSpriteInst, "Sprite2D", DepthPass.GetName());
			Mat->SetAsyncPsoCreationEnabled(false);
			EXPECT(!GetDepth(FwdTarget).IsValid() && LiveGraphics() == LiveBefore + 2);
			FMaterialPipelineTargetDesc DepthTarget{};
			DepthTarget.Targets.DepthFormat = DepthDesc.Format;
			DepthTarget.bOverrideDepth = DepthTarget.bDepthWrite = DepthTarget.bDepthTest = true;
			EXPECT(GetDepth(DepthTarget).IsValid());
			EXPECT(Mat->IsGraphicsPipelineReady(ReloadSpriteInst, "Sprite2D", DepthPass.GetName(), DepthTarget));
			EXPECT(!Mat->IsGraphicsPipelineReady(ReloadSpriteInst, "Sprite2D", DepthPass.GetName(), FwdTarget));

			// The built-in checkerboard shares an MRT with scalar and two-lane
			// integer outputs. Check the actual words, then repeat with the real PSO.
			EXPECT(Mat->RegisterPassTemplate(&MixedPass));
			const FRHIBufferDesc PixelDesc{ 16, ERHIBufferUsage::TransferDst, ERHIMemoryUsage::GpuToCpu, "MixedPixel" };
			const auto PixelBuffer = Rhi->CreateBuffer(PixelDesc);
			EXPECT(PixelBuffer.IsValid());
			for (const bool Exact : {false, true})
			{
				if (Exact) WaitUntilPermutationReady(*Mat, ReloadSpriteInst, "Sprite2D", MixedPass.GetName());
				FRDGBuilder Graph(*Rdg);
				EXPECT(Graph);
				FRDGRenderTargetBindingSlots Slots{};
				const auto BindColor = [&](std::size_t Index, ERHIFormat Format, const char* Name)
				{
					const auto Texture = Graph.CreateTransientTexture({ 1, 1, 1, Format,
						ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc, Name });
					Slots[Index] = { Texture, ERHILoadOp::Clear, ERHIStoreOp::Store, { 7.f, 13.f, 0.f, 1.f } };
				};
				BindColor(0, ERHIFormat::R32_UInt, "Mixed.Id");
				BindColor(1, ERHIFormat::R8G8B8A8_UNorm, "Mixed.Color");
				BindColor(2, ERHIFormat::R32G32_UInt, "Mixed.Pair");
				EXPECT(Graph.AddPass("Material.Mixed", Slots,
					[&](IRDGPassBuilder&, const FRHIRenderTargetLayout& Layout) -> FRDGExecuteFn
					{
						FMaterialPipelineTargetDesc Target{ .Targets = Layout };
						const auto Pso = Mat->GetGraphicsPipeline(
							ReloadSpriteInst, "Sprite2D", MixedPass.GetName(), Target, EMaterialPipelinePolicy::AllowFallback);
						EXPECT(Pso.IsValid());
						EXPECT(Mat->IsGraphicsPipelineReady(ReloadSpriteInst, "Sprite2D", MixedPass.GetName(), Target) == Exact);
						return [Pso](const FRDGPassContext& Ctx)
						{
							Ctx.CommandList.BindPipeline(Pso);
							Ctx.CommandList.Draw(3);
						};
					}));
				const auto Out = Graph.ImportExternalBuffer("MixedPixel", PixelBuffer, PixelDesc, ERHIBufferState::Undefined);
				EXPECT(Graph.AddPass("Material.MixedReadback", [=](IRDGPassBuilder& Pass) -> FRDGExecuteFn
				{
					for (std::size_t I = 0; I < 3; ++I) EXPECT(Pass.ReadTexture(Slots[I].Texture, ERHITextureState::TransferSrc));
					EXPECT(Pass.WriteBuffer(Out, ERHIBufferState::TransferDst));
					return [=](const FRDGPassContext& Ctx)
					{
						const auto Dest = Ctx.GetRHIBuffer(Out, ERHIBufferState::TransferDst);
						for (std::size_t I = 0; I < 3; ++I)
							Ctx.CommandList.CopyTextureToBuffer(Ctx.GetRHITexture(Slots[I].Texture), Dest, {}, I * 4);
					};
				}, ERDGPassFlags::NeverCull));
				const auto Run = Graph.Execute(Tasks);
				WaitForGraph();
				EXPECT(Run);
				std::array<std::uint32_t, 4> Words{};
				auto Bytes = std::as_writable_bytes(std::span(Words));
				EXPECT(Rhi->ReadbackBuffer(PixelBuffer, Bytes));
				EXPECT(Words[0] == (Exact ? 17u : 0u) && Words[2] == (Exact ? 23u : 0u) && Words[3] == (Exact ? 29u : 0u));
				for (std::size_t I = 4; I < 7; ++I)
				{
					const int Expected = Exact ? (I == 5 ? 255 : 0) : 89; // Green or 0.35 grey.
					EXPECT(std::abs(std::to_integer<int>(Bytes[I]) - Expected) <= 1);
				}
				EXPECT(Bytes[7] == std::byte{0xff});
			}
			Rhi->DestroyBuffer(PixelBuffer);

			// Persist updated driver pipeline cache after prewarm + async builds.
			std::vector<std::byte> PostWarmDriverCache;
			EXPECT(Rhi->SavePipelineCacheBytes(PostWarmDriverCache));
			EXPECT(!PostWarmDriverCache.empty());

			// Cleanup test GPU objects & assert 0 Vulkan validation errors!
			EXPECT(Rhi->GetCounters().ValidationErrors == 0u);

			Mat->Shutdown();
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

			FRHITextureDesc RtDesc{};
			RtDesc.Width  = 32;
			RtDesc.Height = 32;
			RtDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
			RtDesc.Usage  = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
			const FRHITextureHandle Rt = Rhi->CreateTexture(RtDesc);
			EXPECT(Rt.IsValid());

			Mat->PumpAsyncCompilations();
			const FTestMaterialPush Push{ Mat->GetInstanceIndex(InstH) };

			{
				FRDGBuilder Graph(*Rdg);
				EXPECT(Graph);
				const auto Slot = Graph.GetSlot();
				const auto Material = PrepareParameters(Graph);
				EXPECT(Material.White.IsValid());
				FRDGTextureHandle Target = Graph.ImportExternalTexture("FallbackMatRT", Rt, RtDesc,
					ERHITextureState::Undefined);
				FRDGRenderTargetBindingSlots Slots{};
				Slots[0] = { Target, ERHILoadOp::Clear, ERHIStoreOp::Store, { 0.0f, 0.0f, 0.0f, 1.0f } };
				EXPECT(Graph.AddPass("Material.Fallback2D", Slots,
					[=, &Mat](IRDGPassBuilder& Pass, const FRHIRenderTargetLayout& Layout) -> FRDGExecuteFn
					{
						Material.Read(Pass);
						FMaterialPipelineTargetDesc UiTarget{ .Targets = Layout };
						UiTarget.bOverrideDepth = true;
						const auto Pso = Mat->GetGraphicsPipeline(
							InstH, "Sprite2D", "Sprite2D.Main", UiTarget, EMaterialPipelinePolicy::AllowFallback);
						EXPECT(Pso.IsValid());
						return [Pso, Material, Push](const FRDGPassContext& Ctx)
						{
							Ctx.CommandList.BindPipeline(Pso);
							Material.Bind(Ctx);
							Ctx.CommandList.PushConstants(0, std::as_bytes(std::span(&Push, 1)));
							Ctx.CommandList.Draw(3);
						};
					}));
				const auto Run = Graph.Execute(Tasks);
				WaitForGraph();
				EXPECT(Run && !Mat->HasDirtyParameters(Slot));
				FRDGGraphInspectSnapshot Snapshot;
				EXPECT(Rdg->GetLastCompiledGraphSnapshot(Snapshot) && Snapshot.GraphId == Run.GraphId);
				Material.Check(Snapshot, "Material.Fallback2D", {"FallbackMatRT"});
			}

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
			EXPECT(Rhi->GetCounters().ValidationErrors == 0u);

			Mat->Shutdown();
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
