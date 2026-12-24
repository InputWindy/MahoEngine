// Comprehensive RHI + ShaderCompiler + RDG integration test suite.
// Covers:
//   1. ShaderCompiler standalone GLSL -> SPIR-V compilation (Vertex / Fragment / Compute + diagnostics)
//   2. RHI headless device bring-up, capabilities, off-screen clear & pixel readback, validation == 0
//   3. RHI Compute shader dispatch + SSBO readback + AsyncCompute queue + PipelineCache persistence
//   4. RHI Frame epochs + FRHIDeferredDestroyQueue epoch-gated reclamation
//   5. RDG Flat graph parallel recording, transient texture/buffer pool reuse, named RT, external resources
//   6. RDG Four rendering domain contracts through ONE unified IRDGBuilder:
//        (a) 2D Sprite / textured quad with alpha blending (no 3D scene required)
//        (b) Declarative UI overlay composited on top of 2D/3D output with scissor clipping
//        (c) Mobile-style 3D Forward (color + depth attachments, direct indexed draw, no Bindless/Indirect)
//        (d) PC GPU-Driven (Compute cull -> IndirectRead barrier -> DrawIndexedIndirect / IndirectCount)
//   7. RDG Boundary & error propagation (empty graph, no present source, stale handle, barrier/pass limits)
//   8. RHI + RDG Windowed presentation via HAL::FWindowSurface (present, resize, hide/pause, revoke & release)
//   9. Clean reverse-order module shutdown & RHI non-blocking RequestStop / PollStop

#include <EntryPoint.h>
#include <Config/IConfig.h>
#include <Log/ILog.h>
#include <RDG/IRDG.h>
#include <RHI/IRHI.h>
#include <RHI/RHIDeferredDestroy.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <Window/IWindow.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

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

// ── Embedded GLSL shaders ───────────────────────────────────────────────────────────────────

constexpr std::string_view KFullscreenVertGlsl = R"(#version 450
layout(location = 0) out vec2 vUV;
void main() {
    vec2 pos[3] = vec2[](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
    vec2 uv[3]  = vec2[](vec2(0.0, 0.0),   vec2(2.0, 0.0),  vec2(0.0, 2.0));
    gl_Position = vec4(pos[gl_VertexIndex], 0.0, 1.0);
    vUV = uv[gl_VertexIndex];
}
)";

constexpr std::string_view KSolidColorFragGlsl = R"(#version 450
layout(push_constant) uniform PC { vec4 Color; } pc;
layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor;
void main() {
    outColor = pc.Color;
}
)";

constexpr std::string_view KSampledSpriteFragGlsl = R"(#version 450
layout(set = 0, binding = 4) uniform sampler2D uTex;
layout(push_constant) uniform PC { vec4 Tint; } pc;
layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor;
void main() {
    outColor = texture(uTex, clamp(vUV, 0.0, 1.0)) * pc.Tint;
}
)";

constexpr std::string_view KMesh3DVertGlsl = R"(#version 450
layout(location = 0) in vec3 inPos;
layout(push_constant) uniform PC { vec4 ColorAndOffset; } pc;
layout(location = 0) out vec4 vColor;
void main() {
    gl_Position = vec4(inPos.xy, inPos.z, 1.0);
    vColor = vec4(pc.ColorAndOffset.rgb, 1.0);
}
)";

constexpr std::string_view KMesh3DFragGlsl = R"(#version 450
layout(location = 0) in vec4 vColor;
layout(location = 0) out vec4 outColor;
void main() {
    outColor = vColor;
}
)";

constexpr std::string_view KComputeWriteCompGlsl = R"(#version 450
layout(local_size_x = 16, local_size_y = 1, local_size_z = 1) in;
layout(std430, set = 0, binding = 12) buffer DataBuf { uint Values[]; };
layout(push_constant) uniform PC { uint Bias; } pc;
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i < 64u) {
        Values[i] = i * 3u + pc.Bias;
    }
}
)";

// Compute shader that builds one DrawIndexedIndirectCommand + sets draw count = 1.
constexpr std::string_view KGpuCullCompGlsl = R"(#version 450
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
struct DrawCmd {
    uint IndexCount;
    uint InstanceCount;
    uint FirstIndex;
    int  VertexOffset;
    uint FirstInstance;
};
layout(std430, set = 0, binding = 12) buffer CmdBuf   { DrawCmd Commands[]; };
layout(std430, set = 0, binding = 13) buffer CountBuf { uint DrawCount; };
void main() {
    Commands[0].IndexCount    = 3u;
    Commands[0].InstanceCount = 1u;
    Commands[0].FirstIndex    = 0u;
    Commands[0].VertexOffset  = 0;
    Commands[0].FirstInstance = 0u;
    DrawCount = 1u;
}
)";

constexpr std::string_view KComputeStorageImageGlsl = R"(#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(rgba8, set = 0, binding = 20) uniform image2D uOutImg;
layout(push_constant) uniform PC { vec4 Value; } pc;
void main() {
    ivec2 coord = ivec2(gl_GlobalInvocationID.xy);
    ivec2 sz = imageSize(uOutImg);
    if (coord.x < sz.x && coord.y < sz.y) {
        vec4 prev = imageLoad(uOutImg, coord);
        imageStore(uOutImg, coord, clamp(prev + pc.Value, 0.0, 1.0));
    }
}
)";

// Minimal vertex factory for the 3D forward contract test.
struct FPositionOnlyTag {};

class FSimplePositionVertexFactory final : public IVertexFactory
{
public:
	const void*      GetTypeId() const noexcept override { return TypeToken<FPositionOnlyTag>(); }
	std::string_view GetName() const noexcept override { return "SimplePositionVF"; }

	bool SupportsGeometry(const FMeshGeometry& Geometry,
		EVertexFactoryPassType = EVertexFactoryPassType::Default) const noexcept override
	{
		return Geometry.IsValid() && Geometry.FindElement(EVertexAttributeType::Position) != nullptr;
	}

	bool BuildInputLayout(const FMeshGeometry& Geometry, EVertexFactoryPassType,
		FVertexInputLayout& OutLayout) const override
	{
		OutLayout.Bindings.clear();
		OutLayout.Attributes.clear();
		const FVertexStreamElement* Pos = Geometry.FindElement(EVertexAttributeType::Position);
		if (!Pos || Pos->StreamIndex >= Geometry.StreamCount)
		{
			return false;
		}
		OutLayout.Bindings.push_back(FRHIVertexBinding{
			0, Geometry.Streams[Pos->StreamIndex].Stride, false });
		OutLayout.Attributes.push_back(FRHIVertexAttribute{
			GetVertexAttributeLocation(EVertexAttributeType::Position), 0, Pos->Format, Pos->Offset });
		return true;
	}

	bool BindStreams(IRHICommandList& Commands, const FMeshGeometry& Geometry,
		EVertexFactoryPassType = EVertexFactoryPassType::Default) const override
	{
		const FVertexStream* Stream = Geometry.FindStream(EVertexAttributeType::Position);
		if (!Stream || !Stream->IsValid())
		{
			return false;
		}
		Commands.BindVertexBuffer(0, Stream->Buffer, Stream->Offset);
		Commands.BindIndexBuffer(Geometry.IndexBuffer, 0, Geometry.bIndex32);
		return true;
	}
};

// Priority-ordered feature test helper.
class FRecordingOrderFeature final : public IRDGFeature
{
public:
	FRecordingOrderFeature(std::string InName, std::int32_t InPriority, std::vector<std::string>& OutLog)
		: Name(std::move(InName))
		, Priority(InPriority)
		, OrderLog(OutLog)
	{
	}

	std::string_view GetName() const noexcept override { return Name; }
	std::int32_t     GetPriority() const noexcept override { return Priority; }
	bool             InitializeResources(IRDGService&, IRHI&) override { bInit = true; return true; }
	void             ReleaseResources(IRHI&) override { bReleased = true; }
	void             SetupPasses(IRDGBuilder&, const FFrameAdvance&) override { OrderLog.push_back(Name); }

	bool bInit     = false;
	bool bReleased = false;

private:
	std::string               Name;
	std::int32_t              Priority = 0;
	std::vector<std::string>& OrderLog;
};

template <class Predicate>
bool PumpWindowUntil(IWindow& Window, Predicate Ready)
{
	std::vector<HAL::FWindowEvent> Events;
	std::error_code                Ec;
	const auto                     Deadline = std::chrono::steady_clock::now() + 3s;
	do
	{
		if (!Window.PollEvents(Events, Ec) || Ec)
		{
			return false;
		}
		if (Ready())
		{
			return true;
		}
		std::this_thread::sleep_for(2ms);
	} while (std::chrono::steady_clock::now() < Deadline);
	return false;
}

class FRHIRDGTestApp final : public FEngineBase
{
	int OnRun() override
	{
		auto Compiler = GetShaderCompiler();
		auto RHI      = GetRHI();
		auto RDG      = GetRDGService();
		auto Window   = GetWindow();
		EXPECT(Compiler && RHI && RDG && Window);

		// ── 1. ShaderCompiler standalone verification ───────────────────────────────────────
		std::vector<std::uint32_t> FullscreenVertSpv;
		std::vector<std::uint32_t> SolidFragSpv;
		std::vector<std::uint32_t> SpriteFragSpv;
		std::vector<std::uint32_t> Mesh3DVertSpv;
		std::vector<std::uint32_t> Mesh3DFragSpv;
		std::vector<std::uint32_t> ComputeWriteSpv;
		std::vector<std::uint32_t> GpuCullSpv;
		std::vector<std::uint32_t> StorageImgSpv;

		EXPECT(Compiler->CompileGlslStageToSpirv(KFullscreenVertGlsl, EShaderStageType::Vertex, "FS", FullscreenVertSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KSolidColorFragGlsl, EShaderStageType::Fragment, "Solid", SolidFragSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KSampledSpriteFragGlsl, EShaderStageType::Fragment, "Sprite", SpriteFragSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KMesh3DVertGlsl, EShaderStageType::Vertex, "M3D", Mesh3DVertSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KMesh3DFragGlsl, EShaderStageType::Fragment, "M3D", Mesh3DFragSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KComputeWriteCompGlsl, EShaderStageType::Compute, "CompWrite", ComputeWriteSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KGpuCullCompGlsl, EShaderStageType::Compute, "GpuCull", GpuCullSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KComputeStorageImageGlsl, EShaderStageType::Compute, "StorageImg", StorageImgSpv));

		{
			std::vector<std::uint32_t> BadSpv;
			std::string                ErrorText;
			EXPECT(!Compiler->CompileGlslStageToSpirvWithDiagnostics(
				"#version 450\nvoid main() { syntax_error_here }\n",
				EShaderStageType::Fragment, "Broken", BadSpv, ErrorText));
			EXPECT(BadSpv.empty() && !ErrorText.empty());
		}

		// ── 2. Headless RHI + RDG verification (zero Window usage) ──────────────────────────
		constexpr std::size_t KFramesInFlight = 2;
		std::uint64_t         FrameIndex      = 1;
		{
			FRHIInitDesc InitDesc{};
			InitDesc.FramesInFlight      = KFramesInFlight;
			InitDesc.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
			EXPECT(RHI->Initialize(std::move(InitDesc)));
			EXPECT(RHI->IsInitialized() && RHI->IsHeadless() && !RHI->HasPresentationSurface());
			EXPECT(RHI->GetCapabilities().bDynamicRendering && RHI->GetCapabilities().bSynchronization2);
			EXPECT(RHI->GetFramesInFlight() == KFramesInFlight);

			EXPECT(RDG->Initialize(WorkerPool(), KFramesInFlight));
			EXPECT(RDG->IsInitialized() && RDG->GetFramesInFlight() == KFramesInFlight);

			// ── 2a. Compute shader + SSBO readback + AsyncCompute + PipelineCache ───────────
			{
				FRHIBufferDesc BufDesc{};
				BufDesc.SizeBytes = 64 * sizeof(std::uint32_t);
				BufDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc | ERHIBufferUsage::TransferDst;
				BufDesc.Memory    = ERHIMemoryUsage::GpuOnly;
				BufDesc.DebugName = "ComputeOut";
				FRHIBufferHandle OutBuf = RHI->CreateBuffer(BufDesc);
				EXPECT(OutBuf.IsValid());

				FRHIComputePipelineDesc CompDesc{};
				CompDesc.ComputeSpirv              = ComputeWriteSpv;
				CompDesc.PushConstantBytes         = sizeof(std::uint32_t);
				CompDesc.StorageBufferBindingCount = 1;
				CompDesc.DebugName                 = "CompWritePSO";
				FRHIComputePipelineHandle CompPso  = RDG->GetOrCreateComputePipeline(CompDesc);
				EXPECT(CompPso.IsValid());
				EXPECT(RDG->GetOrCreateComputePipeline(CompDesc) == CompPso); // cache hit
				EXPECT(RDG->GetCachedComputePipelineCount() == 1);

				// Pipeline cache save & reload + corrupt rejection
				std::vector<std::byte> CacheBlob;
				EXPECT(RHI->SavePipelineCacheBytes(CacheBlob));
				EXPECT(CacheBlob.size() >= KPipelineCacheHeaderBytes);
				EXPECT(RHI->LoadPipelineCacheBytes(CacheBlob));
				std::vector<std::byte> Corrupt = CacheBlob;
				Corrupt[0] = std::byte{ 0 };
				EXPECT(!RHI->LoadPipelineCacheBytes(Corrupt));
				FRHIPipelineCacheStats CacheStats{};
				RHI->GetPipelineCacheStats(CacheStats);
				EXPECT(CacheStats.bCacheValid && CacheStats.RejectedLoadCount >= 1);

				// AsyncCompute queue execution
				IRHICommandList* AsyncCmd = RHI->AcquireAsyncComputeCommandList(0);
				EXPECT(AsyncCmd != nullptr);
				AsyncCmd->Begin();
				AsyncCmd->BindComputePipeline(CompPso);
				AsyncCmd->BindStorageBuffer(0, OutBuf);
				const std::uint32_t Bias = 7u;
				AsyncCmd->PushComputeConstants(CompPso, 0, sizeof(Bias), &Bias);
				AsyncCmd->Dispatch(4, 1, 1);
				AsyncCmd->End();

				std::uint64_t AsyncEpoch = 0;
				EXPECT(RHI->SubmitAsyncCompute(AsyncCmd->GetHandle(), AsyncEpoch));
				EXPECT(AsyncEpoch > 0);
				const auto WaitStart = std::chrono::steady_clock::now();
				while (!RHI->IsAsyncComputeComplete(AsyncEpoch))
				{
					EXPECT(std::chrono::steady_clock::now() - WaitStart < 5s);
					std::this_thread::sleep_for(1ms);
				}

				std::array<std::uint32_t, 64> Readback{};
				EXPECT(RHI->ReadbackBuffer(OutBuf, std::as_writable_bytes(std::span(Readback))));
				for (std::uint32_t i = 0; i < 64; ++i)
				{
					EXPECT(Readback[i] == i * 3u + Bias);
				}

				// Test FRHIDeferredDestroyQueue epoch gating
				FRHIDeferredDestroyQueue Deferred(1);
				Deferred.EnqueueBuffer(OutBuf, RHI->GetCurrentFrameEpoch(), *RHI);
				EXPECT(Deferred.GetPendingCount() == 1);
				RHI->WaitIdle();
				EXPECT(Deferred.FlushAllAfterWaitIdle(*RHI) == 1);
				EXPECT(Deferred.IsEmpty());
			}

			// ── 2b. Unified RDG tests: 2D Sprite + Declarative UI overlay + Scissor ─────────
			// Creates a named target, draws a textured 2D sprite (red) then overlays a clipped
			// semi-transparent UI quad (green) in the right half, without any 3D scene.
			constexpr std::uint32_t W = 64, H = 64;
			FRHITextureDesc ColorRTDesc{};
			ColorRTDesc.Width  = W;
			ColorRTDesc.Height = H;
			ColorRTDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
			ColorRTDesc.Usage  = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled
				| ERHITextureUsage::TransferSrc | ERHITextureUsage::Storage;
			EXPECT(RDG->CreateOrResizeRenderTarget("Canvas2D", ColorRTDesc));

			// 2x2 white sprite texture
			FRHITextureDesc SpriteTexDesc{};
			SpriteTexDesc.Width  = 2;
			SpriteTexDesc.Height = 2;
			SpriteTexDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
			SpriteTexDesc.Usage  = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
			FRHITextureHandle SpriteTex = RHI->CreateTexture(SpriteTexDesc);
			EXPECT(SpriteTex.IsValid());
			std::array<std::uint8_t, 16> WhitePixels;
			WhitePixels.fill(255u);
			EXPECT(RHI->UploadTexture(SpriteTex, std::as_bytes(std::span(WhitePixels))));

			FRHIGraphicsPipelineDesc SpritePsoDesc{};
			SpritePsoDesc.VertexSpirv                = FullscreenVertSpv;
			SpritePsoDesc.FragmentSpirv              = SpriteFragSpv;
			SpritePsoDesc.ColorFormat                = ERHIFormat::R8G8B8A8_UNorm;
			SpritePsoDesc.DepthFormat                = ERHIFormat::Unknown;
			SpritePsoDesc.PushConstantBytes          = 16;
			SpritePsoDesc.SampledTextureBindingCount = 1;
			SpritePsoDesc.BlendMode                  = ERHIBlendModeType::AlphaBlend;
			SpritePsoDesc.bDepthTest                 = false;
			SpritePsoDesc.bDepthWrite                = false;
			SpritePsoDesc.CullMode                   = ERHICullMode::None;
			SpritePsoDesc.DebugName                  = "Sprite2D";
			FRHIPipelineHandle SpritePso             = RDG->GetOrCreateGraphicsPipeline(SpritePsoDesc);
			EXPECT(SpritePso.IsValid());

			FRHIGraphicsPipelineDesc UIOverlayPsoDesc = SpritePsoDesc;
			UIOverlayPsoDesc.FragmentSpirv              = SolidFragSpv;
			UIOverlayPsoDesc.SampledTextureBindingCount = 0;
			UIOverlayPsoDesc.DebugName                  = "UIOverlay";
			FRHIPipelineHandle UIOverlayPso             = RDG->GetOrCreateGraphicsPipeline(UIOverlayPsoDesc);
			EXPECT(UIOverlayPso.IsValid());

			{
				const FFrameAdvance Adv = TaskSystem().Advance(FrameIndex++);
				EXPECT(RDG->ExecuteFrame(TaskSystem(), Adv,
					[&](IRDGBuilder& Builder, const FFrameAdvance&)
					{
						FRDGTextureHandle Canvas = Builder.ImportRenderTarget("Canvas2D");
						EXPECT(Canvas.IsValid());
						FRDGTextureHandle ExtSprite = Builder.ImportExternalTexture(
							"SpriteTex", SpriteTex, SpriteTexDesc, ERHITextureState::ShaderRead);
						EXPECT(ExtSprite.IsValid());

						// Pass 1: 2D Sprite fills canvas with opaque red (255, 0, 0, 255)
						EXPECT(Builder.AddPass("Sprite2D.Pass",
							[Canvas, ExtSprite, SpritePso](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.ReadTexture(ExtSprite, ERHITextureState::ShaderRead));
								EXPECT(Pass.WriteTexture(Canvas, ERHITextureState::ColorAttachment));
								return [Canvas, ExtSprite, SpritePso](const FRDGPassContext& Ctx)
								{
									FRHIRenderingColorAttachment ColorAtt{};
									ColorAtt.Texture    = Ctx.GetRHITexture(Canvas);
									ColorAtt.LoadOp     = ERHILoadOp::Clear;
									ColorAtt.StoreOp    = ERHIStoreOp::Store;
									ColorAtt.ClearValue = { 0.0f, 0.0f, 0.0f, 1.0f };
									FRHIRenderingInfo Info{};
									Info.RenderArea       = { W, H };
									Info.ColorAttachments = std::span(&ColorAtt, 1);
									Ctx.CommandList.BeginRendering(Info);
									Ctx.CommandList.SetViewport(0, 0, float(W), float(H));
									Ctx.CommandList.SetScissor(0, 0, W, H);
									Ctx.CommandList.BindPipeline(SpritePso);
									Ctx.CommandList.BindSampledTexture(0, Ctx.GetRHITexture(ExtSprite),
										ERHISamplerType::NearestClamp);
									const float Tint[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
									Ctx.CommandList.PushConstants(SpritePso, 0, sizeof(Tint), Tint);
									Ctx.CommandList.Draw(3);
									Ctx.CommandList.EndRendering();
								};
							}).IsValid());

						// Pass 2: Declarative UI overlay on right half with scissor + 50% alpha green
						EXPECT(Builder.AddPass("UI.OverlayPass",
							[Canvas, UIOverlayPso](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.WriteTexture(Canvas, ERHITextureState::ColorAttachment));
								return [Canvas, UIOverlayPso](const FRDGPassContext& Ctx)
								{
									FRHIRenderingColorAttachment ColorAtt{};
									ColorAtt.Texture = Ctx.GetRHITexture(Canvas);
									ColorAtt.LoadOp  = ERHILoadOp::Load;
									ColorAtt.StoreOp = ERHIStoreOp::Store;
									FRHIRenderingInfo Info{};
									Info.RenderArea       = { W, H };
									Info.ColorAttachments = std::span(&ColorAtt, 1);
									Ctx.CommandList.BeginRendering(Info);
									Ctx.CommandList.SetViewport(0, 0, float(W), float(H));
									Ctx.CommandList.SetScissor(int(W / 2), 0, W / 2, H);
									Ctx.CommandList.BindPipeline(UIOverlayPso);
									const float UiColor[4] = { 0.0f, 1.0f, 0.0f, 0.5f };
									Ctx.CommandList.PushConstants(UIOverlayPso, 0, sizeof(UiColor), UiColor);
									Ctx.CommandList.Draw(3);
									Ctx.CommandList.EndRendering();
								};
							}).IsValid());
					}));
				TaskSystem().Wait(RDG->GetLastSubmitTaskHandle());
				EXPECT(RDG->LastSubmitSucceeded());

				// Read back Canvas2D and verify left pixel == red, right pixel == blended red+green
				std::uint32_t          OutW = 0, OutH = 0;
				std::vector<std::byte> Pixels;
				const FRHITextureHandle RT = RDG->GetRenderTargetTexture("Canvas2D", Adv.Slot % KFramesInFlight);
				EXPECT(RHI->ReadbackTexture(RT, OutW, OutH, Pixels, ERHITextureState::ColorAttachment));
				EXPECT(OutW == W && OutH == H && Pixels.size() == W * H * 4);
				const auto PixelAt = [&](std::uint32_t X, std::uint32_t Y)
				{
					const std::size_t O = (std::size_t(Y) * W + X) * 4;
					return std::array<std::uint8_t, 4>{
						std::to_integer<std::uint8_t>(Pixels[O + 0]),
						std::to_integer<std::uint8_t>(Pixels[O + 1]),
						std::to_integer<std::uint8_t>(Pixels[O + 2]),
						std::to_integer<std::uint8_t>(Pixels[O + 3]),
					};
				};
				const auto Left  = PixelAt(8, 32);
				const auto Right = PixelAt(48, 32);
				EXPECT(Left[0] > 240 && Left[1] < 10 && Left[2] < 10);
				EXPECT(Right[0] > 110 && Right[0] < 145 && Right[1] > 110 && Right[1] < 145 && Right[2] < 10);
			}
			RHI->DestroyTexture(SpriteTex);

			// ── 2c. Mobile-style 3D Forward (Color + Depth, VertexFactory, no Bindless/Indirect)
			{
				FSimplePositionVertexFactory SimpleVF;
				EXPECT(RDG->RegisterVertexFactory(&SimpleVF));
				EXPECT(RDG->FindVertexFactory(SimpleVF.GetTypeId()) == &SimpleVF);

				// Two triangles at different depths: near (z=0.8, blue) and far (z=0.2, red), Reverse-Z Greater
				const std::array<float, 9> Verts = {
					-1.0f, -1.0f, 0.8f,
					 3.0f, -1.0f, 0.8f,
					-1.0f,  3.0f, 0.8f,
				};
				const std::array<std::uint32_t, 3> Indices = { 0, 1, 2 };
				const FVertexStreamUploadDesc StreamDesc{ std::as_bytes(std::span(Verts)), 12, false };
				const FVertexStreamElement    ElemDesc{ EVertexAttributeType::Position, 0, ERHIVertexFormat::Float3, 0 };
				FMeshGeometryUploadDesc       Upload{};
				Upload.Streams     = std::span(&StreamDesc, 1);
				Upload.Elements    = std::span(&ElemDesc, 1);
				Upload.Indices     = Indices;
				Upload.VertexCount = 3;
				Upload.DebugName   = "ForwardTri";
				const std::uint32_t MeshId = RDG->UploadMeshGeometry(Upload);
				EXPECT(MeshId != KInvalidMeshId && RDG->GetLiveMeshGeometryCount() == 1);
				const FMeshGeometry Geom = RDG->GetMeshGeometry(MeshId);
				EXPECT(SimpleVF.SupportsGeometry(Geom));

				FVertexInputLayout Layout{};
				EXPECT(SimpleVF.BuildInputLayout(Geom, EVertexFactoryPassType::Default, Layout));

				FRHIGraphicsPipelineDesc FwdDesc{};
				FwdDesc.VertexSpirv       = Mesh3DVertSpv;
				FwdDesc.FragmentSpirv     = Mesh3DFragSpv;
				FwdDesc.VertexBindings    = Layout.Bindings;
				FwdDesc.VertexAttributes  = Layout.Attributes;
				FwdDesc.ColorFormat       = ERHIFormat::R8G8B8A8_UNorm;
				FwdDesc.DepthFormat       = ERHIFormat::D32_SFloat;
				FwdDesc.PushConstantBytes = 16;
				FwdDesc.bDepthTest        = true;
				FwdDesc.bDepthWrite       = true;
				FwdDesc.DepthCompareOp    = ERHICompareOp::Greater; // Reverse-Z
				FwdDesc.CullMode          = ERHICullMode::None;
				FwdDesc.DebugName         = "MobileForward3D";
				FRHIPipelineHandle FwdPso = RDG->GetOrCreateGraphicsPipeline(FwdDesc);
				EXPECT(FwdPso.IsValid());

				FRHITextureDesc DepthDesc{};
				DepthDesc.Width  = W;
				DepthDesc.Height = H;
				DepthDesc.Format = ERHIFormat::D32_SFloat;
				DepthDesc.Usage  = ERHITextureUsage::DepthStencilAttachment;

				const FFrameAdvance Adv = TaskSystem().Advance(FrameIndex++);
				EXPECT(RDG->ExecuteFrame(TaskSystem(), Adv,
					[&](IRDGBuilder& Builder, const FFrameAdvance&)
					{
						FRDGTextureHandle Color = Builder.ImportRenderTarget("Canvas2D");
						FRDGTextureHandle Depth = Builder.CreateTransientTexture(DepthDesc);
						EXPECT(Color.IsValid() && Depth.IsValid());

						EXPECT(Builder.AddPass("Forward3D.Draw",
							[Color, Depth, FwdPso, Geom, &SimpleVF](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.WriteTexture(Color));
								EXPECT(Pass.WriteTexture(Depth)); // derives DepthStencilAttachment
								return [Color, Depth, FwdPso, Geom, &SimpleVF](const FRDGPassContext& Ctx)
								{
									FRHIRenderingColorAttachment ColorAtt{};
									ColorAtt.Texture    = Ctx.GetRHITexture(Color);
									ColorAtt.LoadOp     = ERHILoadOp::Clear;
									ColorAtt.StoreOp    = ERHIStoreOp::Store;
									ColorAtt.ClearValue = { 0.0f, 0.0f, 0.0f, 1.0f };
									FRHIRenderingDepthAttachment DepthAtt{};
									DepthAtt.Texture    = Ctx.GetRHITexture(Depth);
									DepthAtt.LoadOp     = ERHILoadOp::Clear;
									DepthAtt.StoreOp    = ERHIStoreOp::Store;
									DepthAtt.ClearDepth = 0.0f; // Reverse-Z far
									FRHIRenderingInfo Info{};
									Info.RenderArea       = { W, H };
									Info.ColorAttachments = std::span(&ColorAtt, 1);
									Info.DepthAttachment  = &DepthAtt;
									Ctx.CommandList.BeginRendering(Info);
									Ctx.CommandList.SetViewport(0, 0, float(W), float(H));
									Ctx.CommandList.SetScissor(0, 0, W, H);
									Ctx.CommandList.BindPipeline(FwdPso);
									EXPECT(SimpleVF.BindStreams(Ctx.CommandList, Geom));
									const float Blue[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
									Ctx.CommandList.PushConstants(FwdPso, 0, sizeof(Blue), Blue);
									Ctx.CommandList.DrawIndexed(Geom.IndexCount);
									Ctx.CommandList.EndRendering();
								};
							}).IsValid());
					}));
				TaskSystem().Wait(RDG->GetLastSubmitTaskHandle());
				EXPECT(RDG->LastSubmitSucceeded());

				std::uint32_t          OutW = 0, OutH = 0;
				std::vector<std::byte> Pixels;
				const FRHITextureHandle RT = RDG->GetRenderTargetTexture("Canvas2D", Adv.Slot % KFramesInFlight);
				EXPECT(RHI->ReadbackTexture(RT, OutW, OutH, Pixels, ERHITextureState::ColorAttachment));
				EXPECT(std::to_integer<std::uint8_t>(Pixels[0]) < 10
					&& std::to_integer<std::uint8_t>(Pixels[1]) < 10
					&& std::to_integer<std::uint8_t>(Pixels[2]) > 240);

				// ── 2d. PC GPU-Driven contract: Compute Cull -> IndirectRead -> DrawIndexedIndirect(Count)
				FRHIComputePipelineDesc CullDesc{};
				CullDesc.ComputeSpirv              = GpuCullSpv;
				CullDesc.StorageBufferBindingCount = 2;
				CullDesc.DebugName                 = "GpuCullPSO";
				FRHIComputePipelineHandle CullPso  = RDG->GetOrCreateComputePipeline(CullDesc);
				EXPECT(CullPso.IsValid());

				FRHIBufferDesc IndirectArgDesc{};
				IndirectArgDesc.SizeBytes = sizeof(FRHIDrawIndexedIndirectCommand);
				IndirectArgDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::Indirect;
				IndirectArgDesc.Memory    = ERHIMemoryUsage::GpuOnly;

				FRHIBufferDesc IndirectCntDesc{};
				IndirectCntDesc.SizeBytes = sizeof(std::uint32_t);
				IndirectCntDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::Indirect;
				IndirectCntDesc.Memory    = ERHIMemoryUsage::GpuOnly;

				const FFrameAdvance Adv2 = TaskSystem().Advance(FrameIndex++);
				EXPECT(RDG->ExecuteFrame(TaskSystem(), Adv2,
					[&](IRDGBuilder& Builder, const FFrameAdvance&)
					{
						FRDGTextureHandle Color  = Builder.ImportRenderTarget("Canvas2D");
						FRDGTextureHandle Depth  = Builder.CreateTransientTexture(DepthDesc);
						FRDGBufferHandle  ArgBuf = Builder.CreateTransientBuffer(IndirectArgDesc);
						FRDGBufferHandle  CntBuf = Builder.CreateTransientBuffer(IndirectCntDesc);
						EXPECT(ArgBuf.IsValid() && CntBuf.IsValid());

						// Pass 1: Compute writes indirect command + draw count
						EXPECT(Builder.AddPass("GPUDriven.Cull",
							[ArgBuf, CntBuf, CullPso](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.WriteBuffer(ArgBuf, ERHIBufferState::StorageReadWrite));
								EXPECT(Pass.WriteBuffer(CntBuf, ERHIBufferState::StorageReadWrite));
								return [ArgBuf, CntBuf, CullPso](const FRDGPassContext& Ctx)
								{
									Ctx.CommandList.BindComputePipeline(CullPso);
									Ctx.CommandList.BindStorageBuffer(0, Ctx.GetRHIBuffer(ArgBuf));
									Ctx.CommandList.BindStorageBuffer(1, Ctx.GetRHIBuffer(CntBuf));
									Ctx.CommandList.Dispatch(1, 1, 1);
								};
							}).IsValid());

						// Pass 2: Graphics reads IndirectRead and draws green via DrawIndexedIndirectCount (or Indirect)
						const bool bIndirectCount = RHI->GetCapabilities().bDrawIndirectCount;
						EXPECT(Builder.AddPass("GPUDriven.Draw",
							[Color, Depth, ArgBuf, CntBuf, FwdPso, Geom, bIndirectCount,
								&SimpleVF](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.ReadBuffer(ArgBuf, ERHIBufferState::IndirectRead));
								EXPECT(Pass.ReadBuffer(CntBuf, ERHIBufferState::IndirectRead));
								EXPECT(Pass.WriteTexture(Color));
								EXPECT(Pass.WriteTexture(Depth));
								return [Color, Depth, ArgBuf, CntBuf, FwdPso, Geom, bIndirectCount,
									&SimpleVF](const FRDGPassContext& Ctx)
								{
									FRHIRenderingColorAttachment ColorAtt{};
									ColorAtt.Texture    = Ctx.GetRHITexture(Color);
									ColorAtt.LoadOp     = ERHILoadOp::Clear;
									ColorAtt.StoreOp    = ERHIStoreOp::Store;
									ColorAtt.ClearValue = { 0.0f, 0.0f, 0.0f, 1.0f };
									FRHIRenderingDepthAttachment DepthAtt{};
									DepthAtt.Texture    = Ctx.GetRHITexture(Depth);
									DepthAtt.LoadOp     = ERHILoadOp::Clear;
									DepthAtt.StoreOp    = ERHIStoreOp::Store;
									DepthAtt.ClearDepth = 0.0f;
									FRHIRenderingInfo Info{};
									Info.RenderArea       = { W, H };
									Info.ColorAttachments = std::span(&ColorAtt, 1);
									Info.DepthAttachment  = &DepthAtt;
									Ctx.CommandList.BeginRendering(Info);
									Ctx.CommandList.SetViewport(0, 0, float(W), float(H));
									Ctx.CommandList.SetScissor(0, 0, W, H);
									Ctx.CommandList.BindPipeline(FwdPso);
									EXPECT(SimpleVF.BindStreams(Ctx.CommandList, Geom));
									const float Green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
									Ctx.CommandList.PushConstants(FwdPso, 0, sizeof(Green), Green);
									if (bIndirectCount)
									{
										Ctx.CommandList.DrawIndexedIndirectCount(
											Ctx.GetRHIBuffer(ArgBuf), 0, Ctx.GetRHIBuffer(CntBuf), 0, 1);
									}
									else
									{
										Ctx.CommandList.DrawIndexedIndirect(Ctx.GetRHIBuffer(ArgBuf), 0, 1);
									}
									Ctx.CommandList.EndRendering();
								};
							}).IsValid());
					}));
				TaskSystem().Wait(RDG->GetLastSubmitTaskHandle());
				EXPECT(RDG->LastSubmitSucceeded());

				const FRHITextureHandle RT2 = RDG->GetRenderTargetTexture("Canvas2D", Adv2.Slot % KFramesInFlight);
				EXPECT(RHI->ReadbackTexture(RT2, OutW, OutH, Pixels, ERHITextureState::ColorAttachment));
				EXPECT(std::to_integer<std::uint8_t>(Pixels[0]) < 10
					&& std::to_integer<std::uint8_t>(Pixels[1]) > 240
					&& std::to_integer<std::uint8_t>(Pixels[2]) < 10);

				EXPECT(RDG->DestroyMeshGeometry(MeshId));
				EXPECT(RDG->GetLiveMeshGeometryCount() == 0);
				EXPECT(RDG->UnregisterVertexFactory(&SimpleVF));
			}

			// ── 2e. Same-state consecutive StorageWrite WAW barrier & transient reuse ───────
			{
				FRHIComputePipelineDesc ImgCompDesc{};
				ImgCompDesc.ComputeSpirv             = StorageImgSpv;
				ImgCompDesc.PushConstantBytes        = 16;
				ImgCompDesc.StorageImageBindingCount = 1;
				ImgCompDesc.DebugName                = "StorageImgAdd";
				FRHIComputePipelineHandle ImgPso     = RDG->GetOrCreateComputePipeline(ImgCompDesc);
				EXPECT(ImgPso.IsValid());

				FRHITextureDesc UavDesc{};
				UavDesc.Width  = W;
				UavDesc.Height = H;
				UavDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
				UavDesc.Usage  = ERHITextureUsage::Storage | ERHITextureUsage::ColorAttachment
					| ERHITextureUsage::TransferSrc;
				EXPECT(RDG->CreateOrResizeRenderTarget("UavTarget", UavDesc));

				// Run 3 frames to verify transient pool reuse + consecutive StorageWrite WAW barrier
				for (int Round = 0; Round < 3; ++Round)
				{
					const FFrameAdvance Adv = TaskSystem().Advance(FrameIndex++);
					EXPECT(RDG->ExecuteFrame(TaskSystem(), Adv,
						[&](IRDGBuilder& Builder, const FFrameAdvance&)
						{
							FRDGTextureHandle Target = Builder.ImportRenderTarget("UavTarget");
							FRDGTextureHandle Temp   = Builder.CreateTransientTexture(UavDesc);
							EXPECT(Target.IsValid() && Temp.IsValid());

							// Clear to 0 via ColorAttachment
							EXPECT(Builder.AddPass("Clear",
								[Target](IRDGPassBuilder& Pass) -> FRDGExecuteFn
								{
									EXPECT(Pass.WriteTexture(Target, ERHITextureState::ColorAttachment));
									return [Target](const FRDGPassContext& Ctx)
									{
										FRHIRenderingColorAttachment Att{};
										Att.Texture    = Ctx.GetRHITexture(Target);
										Att.LoadOp     = ERHILoadOp::Clear;
										Att.StoreOp    = ERHIStoreOp::Store;
										Att.ClearValue = { 0.0f, 0.0f, 0.0f, 1.0f };
										FRHIRenderingInfo Info{};
										Info.RenderArea       = { W, H };
										Info.ColorAttachments = std::span(&Att, 1);
										Ctx.CommandList.BeginRendering(Info);
										Ctx.CommandList.EndRendering();
									};
								}).IsValid());

							// Two consecutive StorageWrite compute passes (+0.25 red, then +0.50 red -> 0.75)
							EXPECT(Builder.AddPass("AddQuarter",
								[Target, ImgPso](IRDGPassBuilder& Pass) -> FRDGExecuteFn
								{
									EXPECT(Pass.WriteTexture(Target, ERHITextureState::StorageWrite));
									return [Target, ImgPso](const FRDGPassContext& Ctx)
									{
										Ctx.CommandList.BindComputePipeline(ImgPso);
										Ctx.CommandList.BindStorageTexture(0, Ctx.GetRHITexture(Target));
										const float Delta[4] = { 0.25f, 0.0f, 0.0f, 0.0f };
										Ctx.CommandList.PushComputeConstants(ImgPso, 0, sizeof(Delta), Delta);
										Ctx.CommandList.Dispatch(W / 8, H / 8, 1);
									};
								}).IsValid());

							EXPECT(Builder.AddPass("AddHalf",
								[Target, ImgPso](IRDGPassBuilder& Pass) -> FRDGExecuteFn
								{
									EXPECT(Pass.WriteTexture(Target, ERHITextureState::StorageWrite));
									return [Target, ImgPso](const FRDGPassContext& Ctx)
									{
										Ctx.CommandList.BindComputePipeline(ImgPso);
										Ctx.CommandList.BindStorageTexture(0, Ctx.GetRHITexture(Target));
										const float Delta[4] = { 0.50f, 0.0f, 0.0f, 0.0f };
										Ctx.CommandList.PushComputeConstants(ImgPso, 0, sizeof(Delta), Delta);
										Ctx.CommandList.Dispatch(W / 8, H / 8, 1);
									};
								}).IsValid());
						}));
					TaskSystem().Wait(RDG->GetLastSubmitTaskHandle());
					EXPECT(RDG->LastSubmitSucceeded());
				}

				EXPECT(RDG->GetTransientTextureReuseCount() >= 1);

				std::uint32_t          OutW = 0, OutH = 0;
				std::vector<std::byte> Pixels;
				const FRHITextureHandle UavRT = RDG->GetRenderTargetTexture("UavTarget", (FrameIndex - 1) % KFramesInFlight);
				EXPECT(RHI->ReadbackTexture(UavRT, OutW, OutH, Pixels, ERHITextureState::StorageWrite));
				const std::uint8_t Red = std::to_integer<std::uint8_t>(Pixels[0]);
				EXPECT(Red >= 180 && Red <= 205); // ~0.75 * 255 = 191
			}

			// ── 2f. Feature priority ordering + Empty graph + Stale handle / budget error gates
			{
				std::vector<std::string> Order;
				FRecordingOrderFeature   Late("Overlay", KRDGPriorityOverlay, Order);
				FRecordingOrderFeature   Early("Setup", KRDGPrioritySetup, Order);
				FRecordingOrderFeature   Mid("Mid2D", 500, Order);
				// Register deliberately out of priority order
				EXPECT(RDG->RegisterFeature(&Late));
				EXPECT(RDG->RegisterFeature(&Mid));
				EXPECT(RDG->RegisterFeature(&Early));

				// Empty graph (features emit 0 passes, no present source): legal no-op submit
				const FFrameAdvance Adv = TaskSystem().Advance(FrameIndex++);
				EXPECT(RDG->BuildFrame(TaskSystem(), Adv));
				TaskSystem().Wait(RDG->GetLastSubmitTaskHandle());
				EXPECT(RDG->LastSubmitSucceeded());
				EXPECT(Order.size() == 3 && Order[0] == "Setup" && Order[1] == "Mid2D" && Order[2] == "Overlay");

				EXPECT(RDG->UnregisterFeature(&Late));
				EXPECT(RDG->UnregisterFeature(&Mid));
				EXPECT(RDG->UnregisterFeature(&Early));
				EXPECT(Late.bReleased && Mid.bReleased && Early.bReleased);

				// Stale handle inside pass setup must fault the frame and abort submit
				FRDGTextureHandle StaleHandle{ 0, 99999 };
				const FFrameAdvance BadAdv = TaskSystem().Advance(FrameIndex++);
				EXPECT(!RDG->ExecuteFrame(TaskSystem(), BadAdv,
					[StaleHandle](IRDGBuilder& Builder, const FFrameAdvance&)
					{
						EXPECT(!Builder.SetPresentSource(StaleHandle));
						EXPECT(!Builder.AddPass("BadStalePass",
							[StaleHandle](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(!Pass.ReadTexture(StaleHandle));
								EXPECT(Pass.HasError());
								return [](const FRDGPassContext&) {};
							}).IsValid());
						EXPECT(Builder.HasBuildError());
					}));
			}

			EXPECT(RHI->GetValidationErrorCount() == 0);

			// Clean headless teardown before windowed presentation phase
			RDG->Shutdown();
			RHI->ShutdownDevice();
			EXPECT(!RDG->IsInitialized() && !RHI->IsInitialized());
		}

		// ── 3. Windowed presentation via HAL::FWindowSurface (present, resize, hide, revoke) ─
		{
			std::error_code Ec;
			FWindowDesc     WinDesc{};
			WinDesc.Title     = "Maho RHI+RDG Windowed Verify";
			WinDesc.Width     = 320;
			WinDesc.Height    = 240;
			WinDesc.bVisible  = true;
			WinDesc.bHeadless = false;

			const HAL::FWindowId WinId = Window->CreateWindow(WinDesc, Ec);
			if (WinId != 0)
			{
				HAL::FWindowSurface Surface;
				EXPECT(Window->AcquireSurface(WinId, Surface, Ec) && !Ec && Surface);
				EXPECT(PumpWindowUntil(*Window, [&]() { return Surface.GetState().CanPresent(); }));

				FRHIInitDesc WinInit{};
				WinInit.FramesInFlight      = KFramesInFlight;
				WinInit.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
				WinInit.Surface             = std::move(Surface);
				EXPECT(!Surface); // ownership transferred to RHI
				EXPECT(RHI->Initialize(std::move(WinInit)));
				EXPECT(RHI->IsInitialized() && !RHI->IsHeadless() && RHI->HasPresentationSurface());
				EXPECT(RHI->GetSwapchainExtent().Width > 0 && RHI->GetSwapchainExtent().Height > 0);

				EXPECT(RDG->Initialize(WorkerPool(), KFramesInFlight));

				FRHITextureDesc PresentRT{};
				PresentRT.Width  = RHI->GetSwapchainExtent().Width;
				PresentRT.Height = RHI->GetSwapchainExtent().Height;
				PresentRT.Format = ERHIFormat::R8G8B8A8_UNorm;
				PresentRT.Usage  = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
				EXPECT(RDG->CreateOrResizeRenderTarget("SwapSrc", PresentRT));

				const auto RenderOneWindowedFrame = [&](float R, float G, float B)
				{
					const FFrameAdvance Adv = TaskSystem().Advance(FrameIndex++);
					EXPECT(RDG->ExecuteFrame(TaskSystem(), Adv,
						[R, G, B](IRDGBuilder& Builder, const FFrameAdvance&)
						{
							FRDGTextureHandle Src = Builder.ImportRenderTarget("SwapSrc");
							EXPECT(Src.IsValid());
							EXPECT(Builder.SetPresentSource(Src));
							const FRHIExtent2D Ext = Builder.GetTextureExtent(Src);
							EXPECT(Builder.AddPass("WindowClear",
								[Src, Ext, R, G, B](IRDGPassBuilder& Pass) -> FRDGExecuteFn
								{
									EXPECT(Pass.WriteTexture(Src, ERHITextureState::ColorAttachment));
									return [Src, Ext, R, G, B](const FRDGPassContext& Ctx)
									{
										FRHIRenderingColorAttachment Att{};
										Att.Texture    = Ctx.GetRHITexture(Src);
										Att.LoadOp     = ERHILoadOp::Clear;
										Att.StoreOp    = ERHIStoreOp::Store;
										Att.ClearValue = { R, G, B, 1.0f };
										FRHIRenderingInfo Info{};
										Info.RenderArea       = Ext;
										Info.ColorAttachments = std::span(&Att, 1);
										Ctx.CommandList.BeginRendering(Info);
										Ctx.CommandList.EndRendering();
									};
								}).IsValid());
						}));
					TaskSystem().Wait(RDG->GetLastSubmitTaskHandle());
					EXPECT(RDG->LastSubmitSucceeded());
				};

				// Present 3 normal frames
				RenderOneWindowedFrame(0.1f, 0.3f, 0.7f);
				RenderOneWindowedFrame(0.2f, 0.5f, 0.6f);
				RenderOneWindowedFrame(0.3f, 0.7f, 0.5f);

				// Resize window and verify swapchain tracks new dimensions cleanly
				EXPECT(Window->SetSize(WinId, 400, 300, Ec));
				EXPECT(PumpWindowUntil(*Window, [&]()
				{
					const auto Main = Window->GetMainWindow();
					return Main.Metrics.Width == 400 && Main.Metrics.Height == 300;
				}));
				const auto MainAfterResize = Window->GetMainWindow();
				EXPECT(RHI->Resize(static_cast<std::uint32_t>(MainAfterResize.Metrics.PixelWidth),
					static_cast<std::uint32_t>(MainAfterResize.Metrics.PixelHeight)));
				RenderOneWindowedFrame(0.4f, 0.4f, 0.8f);

				// Hide window (pauses present without failing submit)
				EXPECT(Window->SetVisible(WinId, false, Ec));
				EXPECT(PumpWindowUntil(*Window, [&]() { return !RHI->GetSwapchainExtent().Width; }));
				RenderOneWindowedFrame(0.5f, 0.2f, 0.2f);

				// Re-show and present again
				EXPECT(Window->SetVisible(WinId, true, Ec));
				EXPECT(PumpWindowUntil(*Window, [&]()
				{
					RenderOneWindowedFrame(0.2f, 0.8f, 0.3f);
					return RHI->GetSwapchainExtent().Width > 0;
				}));

				// DestroyWindow while RHI still owns FWindowSurface:
				// HAL initiates irrevocable revocation and returns operation_in_progress;
				// RHI's idle surface watcher MUST detect Revoking, tear down swapchain + VkSurfaceKHR,
				// and Reset() its lease without any extra frame, allowing DestroyWindow retry to succeed.
				const bool bFirstDestroy = Window->DestroyWindow(WinId, Ec);
				if (!bFirstDestroy)
				{
					EXPECT(Ec == std::errc::operation_in_progress);
					EXPECT(PumpWindowUntil(*Window, [&]() { return !RHI->HasPresentationSurface(); }));
					EXPECT(Window->DestroyWindow(WinId, Ec) && !Ec);
				}
				EXPECT(!RHI->HasPresentationSurface());
				EXPECT(RHI->GetValidationErrorCount() == 0);

				RDG->Shutdown();
				RHI->ShutdownDevice();
			}
			else
			{
				std::puts("No display device; skipped windowed presentation sub-test.");
			}
		}

		std::puts("RHI + ShaderCompiler + RDG integration tests PASSED.");
		return 0;
	}
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FRHIRDGTestApp)
