// Comprehensive RHI + ShaderCompiler + RDG integration test suite.
// Covers:
//   1. ShaderCompiler standalone GLSL -> SPIR-V compilation (Vertex / Fragment / Compute + diagnostics)
//   2. RHI headless device bring-up, capabilities, off-screen clear & pixel readback, validation == 0
//   3. RHI Compute shader dispatch + SSBO readback + AsyncCompute queue + PipelineCache persistence
//   4. RHI Frame epochs + FRHIDeferredDestroyQueue epoch-gated reclamation
//   5. RDG Flat graph parallel recording, transient texture/buffer pool reuse, named RT, external resources
//   6. RDG Four rendering domain contracts through ONE unified FRDGBuilder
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
#include "IndexedTriangle.h"
#include <RHI/IRHI.h>
#include <RHI/RHIDeferredDestroy.h>
#include <Runtime/Async/TaskSystem.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <Window/IWindow.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using namespace std::chrono_literals;

template<class T>
concept HasCpuScheduling = requires(T& Pass, int& Data) { Pass.ReadCpu(Data); }
	|| requires(T& Pass, int& Data) { Pass.WriteCpu(Data); }
	|| requires(T& Pass, std::span<int> Data) { Pass.ReadCpuSpan(Data); }
	|| requires(T& Pass, std::span<int> Data) { Pass.WriteCpuSpan(Data); }
	|| requires(T& Pass) { Pass.AddCpuClaim([](FTaskBuilder&) {}); }
	|| requires(T& Pass, FTaskHandle Task) { Pass.DependsOnCpuTask(Task); };

static_assert(!HasCpuScheduling<IRDGPassBuilder>);
template<class T>
concept CanDriveGraph = requires(T& Graph, FTaskSystem& Tasks) { Graph.Execute(Tasks); }
	|| requires(T& Graph) { Graph.Abort(); };
template<class T>
concept CanControlList = requires(T& Cmd) { Cmd.Begin(); }
	|| requires(T& Cmd) { Cmd.End(); }
	|| requires(T& Cmd) { Cmd.MemoryAliasingBarrier(); }
	|| requires(T& Cmd) { Cmd.ResetGpuIntervals(1); }
	|| requires(T& Cmd) { Cmd.TransitionTexture({}, {}, {}); }
	|| requires(T& Cmd) { Cmd.GenerateMipmaps({}); };
template<class T, class Owner>
concept CanRecoverOwner = requires(T& View) { static_cast<Owner&>(View); };
static_assert(!CanRecoverOwner<FRDGGraphView, FRDGBuilder>);
static_assert(!CanRecoverOwner<IRDGPipelineCache, IRDGService>);
static_assert(!CanRecoverOwner<IRHIPassCommands, IRHICommandList>);
static_assert(CanDriveGraph<FRDGBuilder> && !CanDriveGraph<FRDGGraphView>);
static_assert(!std::is_move_constructible_v<FRDGGraphView>);
static_assert(CanControlList<IRHICommandList> && !CanControlList<decltype(FRDGPassContext::CommandList)>);
static_assert(!std::is_constructible_v<FRDGExecuteFn,
	decltype([](const FRDGPassContext&) { return false; })>);
static_assert(std::is_constructible_v<FRDGExecuteFn,
	decltype([Data = std::unique_ptr<const int>{}](const FRDGPassContext&) { (void)Data; })>);
static_assert(!std::is_constructible_v<FRDGExecuteFn,
	decltype([Counter = 0](const FRDGPassContext&) mutable { ++Counter; })>);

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

constexpr std::string_view KMrt2FragGlsl = R"(#version 450
layout(push_constant) uniform PC { vec4 Color0; vec4 Color1; } pc;
layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor0;
layout(location = 1) out vec4 outColor1;
void main() {
    outColor0 = pc.Color0;
    outColor1 = pc.Color1;
}
)";

constexpr std::string_view KSampledArrayFragGlsl = R"(#version 450
layout(set = 0, binding = 4) uniform sampler2DArray uTexArray;
layout(push_constant) uniform PC { float Layer; float Mip; vec2 Pad; } pc;
layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor;
void main() {
    outColor = textureLod(uTexArray, vec3(clamp(vUV, 0.0, 1.0), pc.Layer), pc.Mip);
}
)";

constexpr std::string_view KSampledDepthFragGlsl = R"(#version 450
layout(set = 0, binding = 4) uniform sampler2D uDepth;
layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor;
void main() {
    float d = texture(uDepth, clamp(vUV, 0.0, 1.0)).r;
    outColor = vec4(d, d, d, 1.0);
}
)";

constexpr std::string_view KComputeFillFragGlsl = R"(#version 450
layout(set = 0, binding = 12) readonly buffer InBuf { uint Values[]; };
layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor;
void main() {
    float v = float(Values[10] & 255u) / 255.0;
    outColor = vec4(v, 0.0, 1.0 - v, 1.0);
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
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUV;
layout(push_constant) uniform PC { vec4 ColorAndOffset; } pc;
layout(location = 0) out vec4 vColor;
void main() {
    gl_Position = vec4(inPos, 1.0);
    vColor = vec4(pc.ColorAndOffset.rgb * inNormal.z, 1.0);
    if (any(notEqual(inUV * 2.0 - 1.0, inPos.xy))) vColor.rgb = vec3(1, 0, 0);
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

void CheckRhiRequestValidation(IRHI& RHI, IRDGService& RDG, const FRHIComputePipelineDesc& Valid)
{
	const auto& Caps = RHI.GetCapabilities();
	EXPECT(Caps.ShaderFormat == ERHIShaderFormat::SpirV && !Caps.bSupportsDirectSwapchainRender);
	EXPECT(!Caps.bRayTracing && !Caps.bMeshShaders);
	EXPECT(Caps.MaxIndirectDrawCount >= 1 && (Caps.SupportedSampleCountsMask & 1u) != 0);

	FRHIComputePipelineDesc Bad = Valid;
	Bad.ComputeShader.Format = ERHIShaderFormat::Dxil;
	EXPECT(!RDG.GetOrCreateComputePipeline(Bad).IsValid()); // same bytes, distinct input contract
	Bad = Valid;
	Bad.ComputeShader.Bytes = Valid.ComputeShader.Bytes.subspan(1);
	EXPECT(!RHI.CreateComputePipeline(Bad).IsValid());
	std::vector<std::byte> Unaligned(Valid.ComputeShader.Bytes.size() + 1);
	std::memcpy(Unaligned.data() + 1, Valid.ComputeShader.Bytes.data(), Valid.ComputeShader.Bytes.size());
	Bad.ComputeShader.Bytes = std::span<const std::byte>(Unaligned).subspan(1);
	EXPECT(!RDG.GetOrCreateComputePipeline(Bad).IsValid());
	Bad = Valid;
	Bad.Layout.StorageBufferBindingCount = KMaxStorageBufferBindings + 1;
	EXPECT(!RHI.CreateComputePipeline(Bad).IsValid());
	Bad = Valid;
	Bad.Layout.PushConstantBytes = 3;
	EXPECT(!RHI.CreateComputePipeline(Bad).IsValid());
	EXPECT(RDG.GetCachedComputePipelineCount() == 1);

	FRHITextureDesc Texture{};
	Texture.MipLevels = 2; // 1x1
	EXPECT(!RHI.CreateTexture(Texture).IsValid());
	EXPECT(RHI.GetTextureMemoryRequirements(Texture).SizeBytes == 0);
	Texture.MipLevels = 1;
	Texture.SampleCount = static_cast<ERHISampleCount>(3);
	EXPECT(!RHI.CreateTexture(Texture).IsValid());
	Texture.SampleCount = ERHISampleCount::Count1;
	Texture.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::Transient;
	EXPECT(!RHI.CreateTexture(Texture).IsValid());

	EXPECT(RHI.BeginFrameSlot(0));
	EXPECT(RHI.AcquireCommandList(0, SIZE_MAX) == nullptr);
	EXPECT(RHI.AcquireCommandList(0, SIZE_MAX, ERHIQueueType::AsyncCompute) == nullptr);
	auto* List = RHI.AcquireCommandList(0, 0);
	EXPECT(List && !List->GetRecordingResult().Executable);
	List->Begin();
	List->BindUniformBuffer(KMaxUniformBindings, {});
	List->Draw(3); // preserve the first error even after another invalid command
	const auto ListResult = List->End();
	EXPECT(!ListResult.Executable && ListResult.Error == ERHIRecordingError::InvalidArgument);
	const auto InvalidHandle = ListResult.Handle;
	EXPECT(!RHI.SubmitBatches(0, std::array{ FRHISubmitBatch{ ERHIQueueType::Graphics, { &InvalidHandle, 1 } } }));

	EXPECT(RHI.BeginFrameSlot(0));
	auto* Next = RHI.AcquireCommandList(0, 0);
	EXPECT(Next && Next->GetRecordingResult().Error == ERHIRecordingError::None);
	Next->Begin();
	const auto NextResult = Next->End();
	EXPECT(NextResult.Executable);
	auto* PerSlot = RHI.AcquireCommandList(0, 0, ERHIQueueType::AsyncCompute);
	EXPECT((PerSlot != nullptr) == Caps.bSupportsAsyncComputeBatches);
	const auto Gfx = NextResult.Handle;
	FRHIQueuePoint ComputePoint{};
	const auto Before = RHI.GetCurrentFrameEpoch();
	std::array<FRHICommandListHandle, 2> Duplicates{ Gfx, Gfx };
	EXPECT(!RHI.SubmitBatches(0, std::array{ FRHISubmitBatch{ ERHIQueueType::Graphics, Duplicates } }));
	EXPECT(Next->GetRecordingResult().Executable && RHI.GetCurrentFrameEpoch() == Before);
	std::array<FRHISubmitBatch, 3> Batches{};
	Batches[0].CommandLists = { &Gfx, 1 };
	Batches[1].CommandLists = { &Gfx, 1 };
	EXPECT(!RHI.SubmitBatches(0, Batches));
	EXPECT(Next->GetRecordingResult().Executable && RHI.GetCurrentFrameEpoch() == Before);
	if (PerSlot)
	{
		PerSlot->Begin();
		const auto PerSlotResult = PerSlot->End();
		const auto Compute = PerSlotResult.Handle;
		EXPECT(!RHI.SubmitAsyncCompute(Compute, ComputePoint));
		Batches[1].Queue = ERHIQueueType::AsyncCompute;
		Batches[1].CommandLists = { &Compute, 1 };
		Batches[2] = Batches[1];
		EXPECT(!RHI.SubmitBatches(0, Batches));
		EXPECT(Next->GetRecordingResult().Executable && PerSlot->GetRecordingResult().Executable && RHI.GetCurrentFrameEpoch() == Before);
		Batches[1] = Batches[0];
		Batches[0] = Batches[2];
		Batches[1].WaitBatchIndex = 0;
		EXPECT(RHI.SubmitBatches(0, { Batches.data(), 2 }));
		EXPECT(RHI.WaitIdle());
		EXPECT(!PerSlot->GetRecordingResult().Executable);
		EXPECT(!RHI.SubmitBatches(0, { Batches.data(), 1 }));
	}
	else
	{
		EXPECT(RHI.SubmitBatches(0, std::array{ FRHISubmitBatch{ ERHIQueueType::Graphics, { &Gfx, 1 } } }));
		EXPECT(RHI.WaitIdle());
	}
	EXPECT(!Next->GetRecordingResult().Executable && RHI.GetCurrentFrameEpoch() == Before + 1);
	EXPECT(!RHI.SubmitBatches(0, std::array{ FRHISubmitBatch{ ERHIQueueType::Graphics, { &Gfx, 1 } } }));

	auto* Standalone = RHI.AcquireAsyncComputeCommandList();
	EXPECT(Standalone);
	Standalone->Begin();
	const auto StandaloneResult = Standalone->End();
	const auto AsyncHandle = StandaloneResult.Handle;
	EXPECT(RHI.SubmitAsyncCompute(AsyncHandle, ComputePoint) && ComputePoint.IsValid());
	EXPECT(!RHI.SubmitAsyncCompute(AsyncHandle, ComputePoint) && !ComputePoint.IsValid());
	EXPECT(RHI.WaitIdle());
	EXPECT(!RHI.SubmitAsyncCompute(AsyncHandle, ComputePoint) && !ComputePoint.IsValid());
}

void TestTextureTransfers(IRHI& RHI)
{
	FRHITextureDesc Desc{};
	Desc.Width = Desc.Height = 4;
	Desc.Usage = ERHITextureUsage::TransferSrc | ERHITextureUsage::TransferDst | ERHITextureUsage::Sampled;
	const auto Single = RHI.CreateTexture(Desc);
	Desc.MipLevels = 3;
	const auto Mips = RHI.CreateTexture(Desc);
	Desc.Format = ERHIFormat::R32_UInt;
	const auto Integer = RHI.CreateTexture(Desc);
	Desc.Format = ERHIFormat::R8G8B8A8_UNorm;
	Desc.Dimension = ERHITextureDimension::Texture2DArray;
	Desc.ArrayLayers = 2;
	const auto Layers = RHI.CreateTexture(Desc);
	EXPECT(Single.IsValid() && Mips.IsValid() && Layers.IsValid() && Integer.IsValid());

	// Two layers at each of 4x4, 2x2 and 1x1. Distinct bytes catch accidental
	// loss of neighboring subresources when copying an individual mip.
	constexpr std::array<std::size_t, 3> Offsets{ 0, 128, 160 };
	std::array<std::byte, 168> Pixels{};
	std::fill_n(Pixels.begin(), 64, std::byte{ 0x7D });
	for (std::size_t I = 64; I < Pixels.size(); ++I) Pixels[I] = static_cast<std::byte>(I);
	const auto Base = std::span(Pixels).first(64);
	const auto Before = RHI.GetCounters().BlockingUploads;
	EXPECT(!RHI.UploadTextureBlocking(Single, {}));
	EXPECT(!RHI.UploadTextureBlocking(Single, Base.first(63)));
	EXPECT(!RHI.UploadTextureBlocking(Single, std::span(Pixels).first(65)));
	EXPECT(!RHI.UploadTextureBlocking(Mips, Base));
	EXPECT(!RHI.UploadTextureBlocking(Layers, Base));
	EXPECT(!RHI.UploadTextureBlocking(Layers, Pixels));
	EXPECT(RHI.GetCounters().BlockingUploads == Before);

	using State = ERHITextureState;
	using Error = ERHIRecordingError;
	auto Reject = [&](FRHITextureHandle Texture, State From, State To, Error Expected,
		ERHIQueueType Queue = ERHIQueueType::Graphics)
	{
		EXPECT(RHI.BeginFrameSlot(0));
		auto* Cmd = RHI.AcquireCommandList(0, 0, Queue);
		EXPECT(Cmd);
		Cmd->Begin();
		Cmd->GenerateMipmaps(Texture, From, To);
		const auto CmdResult = Cmd->End();
		EXPECT(!CmdResult.Executable && CmdResult.Error == Expected);
	};
	Reject(Single, State::TransferDst, State::ShaderRead, Error::InvalidArgument);
	Reject(Layers, State::TransferDst, State::ShaderRead, Error::InvalidArgument);
	Reject(Integer, State::TransferDst, State::ShaderRead, Error::Unsupported);
	Reject(Mips, State::Undefined, State::ShaderRead, Error::InvalidArgument);
	Reject(Mips, State::TransferDst, State::Present, Error::InvalidArgument);
	Reject(Mips, State::TransferDst, State::StorageWrite, Error::InvalidArgument);
	if (RHI.GetCapabilities().bSupportsAsyncComputeBatches)
		Reject(Mips, State::TransferDst, State::ShaderRead, Error::InvalidState, ERHIQueueType::AsyncCompute);

	// Layered mips, one generated texel, one patched texel, then a compressed block.
	std::array<std::byte, 272> Result{};
	FRHIBufferDesc Buffer{};
	Buffer.SizeBytes = Pixels.size();
	Buffer.Usage = ERHIBufferUsage::TransferSrc;
	Buffer.Memory = ERHIMemoryUsage::CpuToGpu;
	const auto Upload = RHI.CreateBuffer(Buffer);
	Buffer.SizeBytes = Result.size();
	Buffer.Usage = ERHIBufferUsage::TransferDst;
	Buffer.Memory = ERHIMemoryUsage::GpuToCpu;
	const auto Readback = RHI.CreateBuffer(Buffer);
	EXPECT(Upload.IsValid() && Readback.IsValid() && RHI.WriteHostBuffer(Upload, Pixels));
	auto RejectCopy = [&](FRHITextureHandle Texture, FRHITextureCopyRegion Region, std::uint64_t Offset = 0)
	{
		for (bool ToTexture : { false, true })
		{
			EXPECT(RHI.BeginFrameSlot(0));
			auto* List = RHI.AcquireCommandList(0, 0);
			EXPECT(List);
			List->Begin();
			if (ToTexture) List->CopyBufferToTexture(Upload, Texture, Region, Offset);
			else List->CopyTextureToBuffer(Texture, Readback, Region, Offset);
			const auto ListResult = List->End();
			EXPECT(!ListResult.Executable && ListResult.Error == Error::InvalidArgument);
		}
	};
	RejectCopy(Layers, { .LayerCount = 0 });
	RejectCopy(Layers, { .BaseArrayLayer = 1, .LayerCount = UINT32_MAX });
	RejectCopy(Layers, { .MipLevel = UINT32_MAX });
	RejectCopy(Layers, { .Extent = { 1, 0, 1 } });
	RejectCopy(Layers, { .TextureOffset = { -1, 0, 0 }, .Extent = { 1, 1, 1 } });
	RejectCopy(Layers, { .TextureOffset = { 1, 0, 0 } });
	RejectCopy(Layers, {}, 2);
	RejectCopy(Layers, {}, UINT64_MAX - 3);

	const auto& Caps = RHI.GetCapabilities();
	FRHITextureHandle Compressed{}, TailWritten{}, RightEdge{};
	FRHITextureCopyRegion Tail{};
	if (Caps.bTextureCompressionBC || Caps.bTextureCompressionETC2 || Caps.bTextureCompressionASTC)
	{
		Desc.Width = Desc.Height = 7;
		Desc.MipLevels = Desc.ArrayLayers = 1;
		Desc.Dimension = ERHITextureDimension::Texture2D;
		Desc.Format = Caps.bTextureCompressionBC ? ERHIFormat::BC7_UNorm
			: Caps.bTextureCompressionETC2 ? ERHIFormat::ETC2_R8G8B8A8_UNorm : ERHIFormat::ASTC_4x4_UNorm;
		Desc.Height = 8;
		RightEdge = RHI.CreateTexture(Desc);
		EXPECT(RightEdge.IsValid());
		Desc.Height = 7;
		Compressed = RHI.CreateTexture(Desc);
		TailWritten = RHI.CreateTexture(Desc);
		EXPECT(Compressed.IsValid() && TailWritten.IsValid());
		RejectCopy(Compressed, { .TextureOffset = { 1, 0, 0 }, .Extent = { 4, 4, 1 } });
		RejectCopy(Compressed, { .Extent = { 3, 3, 1 } });
		Tail.TextureOffset = { 4, 4, 0 };
		Tail.Extent = { 3, 3, 1 }; // A partial block at the right and bottom edges is legal.
	}

	const auto ReadsBefore = RHI.GetCounters().Readbacks;
	EXPECT(RHI.BeginFrameSlot(0));
	auto* Cmd = RHI.AcquireCommandList(0, 0);
	EXPECT(Cmd);
	Cmd->Begin();
	Cmd->TransitionTexture(Mips, State::Undefined, State::TransferDst);
	Cmd->CopyBufferToTexture(Upload, Mips);
	Cmd->GenerateMipmaps(Mips, State::TransferDst, State::ShaderRead);
	Cmd->GenerateMipmaps(Mips, State::ShaderRead, State::TransferSrc);
	FRHITextureCopyRegion Last{};
	Last.MipLevel = 2;
	Cmd->CopyTextureToBuffer(Mips, Readback, Last, Pixels.size());
	Cmd->TransitionTexture(Layers, State::Undefined, State::TransferDst);
	FRHITextureCopyRegion Pair{};
	Pair.LayerCount = 2;
	for (Pair.MipLevel = 0; Pair.MipLevel < Offsets.size(); ++Pair.MipLevel)
		Cmd->CopyBufferToTexture(Upload, Layers, Pair, Offsets[Pair.MipLevel]);
	// Patch one texel of just the second layer. Verify all surrounding bytes.
	FRHITextureCopyRegion Patch{};
	Patch.BaseArrayLayer = 1;
	Patch.TextureOffset = { 2, 1, 0 };
	Patch.Extent = { 1, 1, 1 };
	Cmd->TransitionTexture(Layers, State::TransferDst, State::TransferDst);
	Cmd->CopyBufferToTexture(Upload, Layers, Patch, 128);
	Cmd->TransitionTexture(Layers, State::TransferDst, State::TransferSrc);
	Cmd->CopyTextureToBuffer(Layers, Readback, Patch, 172);
	if (Compressed.IsValid())
	{
		// Round-trip a 3x4 edge block on a 7x8 texture in one command list.
		auto Edge = Tail;
		Edge.Extent.Height = 4;
		Cmd->TransitionTexture(RightEdge, State::Undefined, State::TransferDst);
		Cmd->CopyBufferToTexture(Upload, RightEdge, Edge, 144);
		Cmd->TransitionTexture(RightEdge, State::TransferDst, State::TransferSrc);
		Cmd->CopyTextureToBuffer(RightEdge, Readback, Edge, 256);
		Cmd->TransitionTexture(Compressed, State::Undefined, State::TransferDst);
		// Use distinct addressing on each side. The same wrong block offset on
		// both copies would otherwise pass a symmetric round trip.
		Cmd->CopyBufferToTexture(Upload, Compressed, {}, 64);
		Cmd->TransitionTexture(TailWritten, State::Undefined, State::TransferDst);
		Cmd->CopyBufferToTexture(Upload, TailWritten, Tail, 128);
		Cmd->TransitionTexture(Compressed, State::TransferDst, State::TransferSrc);
		Cmd->TransitionTexture(TailWritten, State::TransferDst, State::TransferSrc);
		Cmd->CopyTextureToBuffer(Compressed, Readback, Tail, 176);
		Cmd->CopyTextureToBuffer(TailWritten, Readback, {}, 192);
	}
	for (Pair.MipLevel = 0; Pair.MipLevel < Offsets.size(); ++Pair.MipLevel)
		Cmd->CopyTextureToBuffer(Layers, Readback, Pair, Offsets[Pair.MipLevel]);
	const auto CmdResult = Cmd->End();
	EXPECT(CmdResult.Executable);
	const auto Handle = CmdResult.Handle;
	EXPECT(RHI.SubmitBatches(0, std::array{ FRHISubmitBatch{ ERHIQueueType::Graphics, { &Handle, 1 } } }));
	EXPECT(RHI.WaitIdle() && RHI.ReadbackBuffer(Readback, Result));
	EXPECT(RHI.GetCounters().Readbacks == ReadsBefore && RHI.GetCounters().BlockingUploads == Before);
	auto Expected = Pixels;
	std::copy_n(Pixels.begin() + 128, 4, Expected.begin() + 64 + (1 * 4 + 2) * 4);
	EXPECT(std::equal(Expected.begin(), Expected.end(), Result.begin()));
	EXPECT(std::equal(Base.begin(), Base.begin() + 4, Result.begin() + 168));
	EXPECT(std::equal(Pixels.begin() + 128, Pixels.begin() + 132, Result.begin() + 172));
	if (Compressed.IsValid())
	{
		EXPECT(std::equal(Pixels.begin() + 112, Pixels.begin() + 128, Result.begin() + 176));
		EXPECT(std::equal(Pixels.begin() + 128, Pixels.begin() + 144, Result.begin() + 240));
		EXPECT(std::equal(Pixels.begin() + 144, Pixels.begin() + 160, Result.begin() + 256));
		RHI.DestroyTexture(RightEdge);
		RHI.DestroyTexture(TailWritten);
		RHI.DestroyTexture(Compressed);
	}
	EXPECT(RHI.GetCounters().ValidationErrors == 0);
	RHI.DestroyBuffer(Readback);
	RHI.DestroyBuffer(Upload);
	for (const auto Texture : { Single, Mips, Integer, Layers }) RHI.DestroyTexture(Texture);
}

// A snapshot owns its inputs. The probe observes lifetime without accessing a freed object.
struct FObjectProbe
{
	std::atomic<unsigned> Attempts{}, Live{}, Prepared{}, Recorded{};
	std::atomic<bool> BadOrder{};
	std::weak_ptr<const unsigned> PrepareCapture, PassCapture;

	bool Released(unsigned Expected) const
	{
		return Attempts == Expected && Live == 0 && !BadOrder && PrepareCapture.expired() && PassCapture.expired();
	}
};

struct alignas(256) FAlignedInput
{
	std::array<std::byte, 256> Bytes{};
};

struct FGraphInput
{
	const std::shared_ptr<FObjectProbe> Probe;
	const std::unique_ptr<const unsigned> Ordinal;
	const FGraphInput* const Address = this;

	FGraphInput(std::shared_ptr<FObjectProbe> Observer, std::unique_ptr<const unsigned> Value)
		: Probe(std::move(Observer)), Ordinal(std::move(Value))
	{
		++Probe->Attempts;
		if (!Ordinal) throw std::runtime_error("injected graph input construction failure");
		++Probe->Live;
	}

	FGraphInput(const FGraphInput&) = delete;
	FGraphInput(FGraphInput&&) = delete;
	~FGraphInput() noexcept
	{
		const auto Last = Probe->Live.fetch_sub(1);
		if (Address != this || !Ordinal || Last != *Ordinal
			|| !Probe->PrepareCapture.expired() || !Probe->PassCapture.expired())
			Probe->BadOrder = true;
	}
};

struct FThrowingDestructor { ~FThrowingDestructor() noexcept(false) {} };

template<class T, class... Args>
concept CanAllocObject = requires(FRDGBuilder& Graph, Args&&... Values)
{
	Graph.AllocObject<T>(std::forward<Args>(Values)...);
};

static_assert(CanAllocObject<FGraphInput, std::shared_ptr<FObjectProbe>, std::unique_ptr<const unsigned>>);
static_assert(!CanAllocObject<FGraphInput> && !CanAllocObject<FThrowingDestructor>);
static_assert(!CanAllocObject<void> && !CanAllocObject<int[2]> && !CanAllocObject<int&, int&>);
static_assert(std::is_same_v<decltype(std::declval<FRDGBuilder&>().AllocObject<int>(1)), const int*>);
static_assert(noexcept(std::declval<FRDGBuilder&>().AllocObject<int>(1)));

void CheckGraphObjects(IRDGService& RDG, FTaskSystem& Tasks)
{
	// Moving over a live builder cancels its old graph. Growth must preserve
	// all earlier addresses, and cancellation unwinds in reverse construction order.
	{
		const auto Old = std::make_shared<FObjectProbe>();
		const auto New = std::make_shared<FObjectProbe>();
		FRDGBuilder Destination(RDG), Source(RDG);
		EXPECT(Destination.AllocObject<FGraphInput>(Old, std::make_unique<const unsigned>(1u)));
		const auto* Aligned = Source.AllocObject<FAlignedInput>();
		EXPECT(Aligned && reinterpret_cast<std::uintptr_t>(Aligned) % alignof(FAlignedInput) == 0);
		std::array<const FGraphInput*, 257> Objects{};
		for (unsigned I = 0; I < Objects.size(); ++I)
		{
			auto Arg = std::make_unique<const unsigned>(I + 1);
			Objects[I] = Source.AllocObject<FGraphInput>(New, std::move(Arg));
			EXPECT(!Arg && Objects[I]);
		}
		Destination = std::move(Source);
		EXPECT(!Source && Destination && Old->Released(1) && New->Live == Objects.size());
		EXPECT(Aligned->Bytes.back() == std::byte{});
		auto Unused = std::make_unique<const unsigned>(1u);
		EXPECT(!Source.AllocObject<FGraphInput>(New, std::move(Unused)) && Unused);
		for (unsigned I = 0; I < Objects.size(); ++I)
			EXPECT(Objects[I] == Objects[I]->Address && *Objects[I]->Ordinal == I + 1);
		Destination.Abort();
		Destination.Abort();
		EXPECT(!Destination.AllocObject<FGraphInput>(New, std::move(Unused)) && Unused);
		EXPECT(New->Released(static_cast<unsigned>(Objects.size())));
	}
	{
		const auto Probe = std::make_shared<FObjectProbe>();
		FRDGBuilder Graph(RDG);
		EXPECT(Graph.AllocObject<FGraphInput>(Probe, std::make_unique<const unsigned>(1u)));
		EXPECT(!Graph.AllocObject<FGraphInput>(Probe, std::unique_ptr<const unsigned>{}));
		EXPECT(Graph.HasBuildError() && Probe->Attempts == 2);
		auto Unused = std::make_unique<const unsigned>(2u);
		EXPECT(!Graph.AllocObject<FGraphInput>(Probe, std::move(Unused)) && Unused);
		EXPECT(!Graph.Execute(Tasks) && Probe->Released(2));
	}

	// An invalid re-entrant cancellation cannot invalidate objects still needed
	// by the setup closure or the constructor's partially published result.
	for (bool WithTargets : {false, true})
	{
		FRDGBuilder Graph(RDG);
		const auto Probe = std::make_shared<FObjectProbe>();
		EXPECT(Graph.AllocObject<FGraphInput>(Probe, std::make_unique<const unsigned>(1u)));
		struct FSetupCapture
		{
			std::shared_ptr<FObjectProbe> Observer;
			explicit FSetupCapture(std::shared_ptr<FObjectProbe> In) : Observer(std::move(In)) {}
			~FSetupCapture() { if (Observer->Live != 1) Observer->BadOrder = true; }
		};
		auto Cancel = [&Graph, Watch = std::make_unique<FSetupCapture>(Probe)]
			(IRDGPassBuilder&, const auto&...) -> FRDGExecuteFn
		{
			Graph.Abort();
			if (Watch->Observer->Live != 1) Watch->Observer->BadOrder = true;
			return {};
		};
		if (WithTargets)
		{
			FRDGRenderTargetBindingSlots Slots{};
			Slots[0] = {Graph.CreateTransientTexture({}), ERHILoadOp::Clear};
			EXPECT(!Graph.AddPass("CancelDuringRasterSetup", Slots, std::move(Cancel)));
		}
		else
		{
			EXPECT(!Graph.AddPass("CancelDuringSetup", std::move(Cancel)));
		}
		EXPECT(!Graph && Probe->Released(1));
	}
	{
		FRDGBuilder Graph(RDG);
		const auto Probe = std::make_shared<FObjectProbe>();
		EXPECT(Graph.AllocObject<FGraphInput>(Probe, std::make_unique<const unsigned>(1u)));
		struct FAbortDuringConstruction
		{
			FAbortDuringConstruction(FRDGBuilder& Owner, FObjectProbe& Observer) : Probe(Observer)
			{
				Owner.Abort();
			}
			~FAbortDuringConstruction() { if (Probe.Live != 1) Probe.BadOrder = true; }
			FObjectProbe& Probe;
		};
		EXPECT(!Graph.AllocObject<FAbortDuringConstruction>(Graph, *Probe));
		EXPECT(!Graph && Probe->Released(1));
	}
	enum class EPath { Empty, Abort, PrepareFailure, Culled, RecordFailure, Success };
	for (auto Path : {EPath::Empty, EPath::Abort, EPath::PrepareFailure, EPath::Culled, EPath::RecordFailure, EPath::Success})
	{
		const auto Probe = std::make_shared<FObjectProbe>();
		FRDGBuilder Graph(RDG);
		const auto* Input = Graph.AllocObject<FGraphInput>(Probe, std::make_unique<const unsigned>(1u));
		EXPECT(Input);
		if (Path != EPath::Empty)
		{
			const auto Prepare = std::make_shared<const unsigned>(1u);
			const auto Record = std::make_shared<const unsigned>(1u);
			Probe->PrepareCapture = Prepare;
			Probe->PassCapture = Record;
			EXPECT(Graph.OnSlotReady([=]
			{
				++Probe->Prepared;
				if (!Probe->Live || *Input->Ordinal != *Prepare) Probe->BadOrder = true;
				return Path != EPath::PrepareFailure;
			}));
			EXPECT(Graph.AddPass("Snapshot.Read", [=](IRDGPassBuilder&) -> FRDGExecuteFn
			{
				return [=](const FRDGPassContext&)
				{
					++Probe->Recorded;
					if (!Probe->Live || *Input->Ordinal != *Record) Probe->BadOrder = true;
					if (Path == EPath::RecordFailure) throw std::runtime_error("injected snapshot recording failure");
				};
			}, Path == EPath::Culled ? ERDGPassFlags::None : ERDGPassFlags::NeverCull));
		}
		if (Path == EPath::Abort) Graph.Abort();
		else
		{
			const auto Run = Graph.Execute(Tasks);
			if (Path == EPath::PrepareFailure) EXPECT(!Run);
			else
			{
				EXPECT(Run);
				Tasks.Wait(Run.Task);
				EXPECT(Probe->Released(1)); // Completion alone must suffice, before draining or reusing a slot.
				const bool Failed = Path == EPath::RecordFailure;
				EXPECT(Run.GetStatus() == (Failed ? ERDGSubmitStatus::Failed : ERDGSubmitStatus::Accepted));
				EXPECT(RDG.WaitForSubmissions() == !Failed);
				if (Path == EPath::Culled) EXPECT(RDG.GetLastCompileStats().CulledPassCount == 1);
			}
		}
		EXPECT(!Graph && !Graph.AllocObject<FGraphInput>(Probe, std::make_unique<const unsigned>(2u)));
		EXPECT(Probe->Prepared == unsigned(Path != EPath::Abort && Path != EPath::Empty));
		EXPECT(Probe->Recorded == unsigned(Path == EPath::Success || Path == EPath::RecordFailure));
		EXPECT(Probe->Released(1));
	}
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
		std::vector<std::uint32_t> Mrt2FragSpv;
		std::vector<std::uint32_t> ArrayFragSpv;
		std::vector<std::uint32_t> DepthReadFragSpv;
		std::vector<std::uint32_t> ComputeConsumerFragSpv;

		EXPECT(Compiler->CompileGlslStageToSpirv(KFullscreenVertGlsl, EShaderStageType::Vertex, "FS", FullscreenVertSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KSolidColorFragGlsl, EShaderStageType::Fragment, "Solid", SolidFragSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KSampledSpriteFragGlsl, EShaderStageType::Fragment, "Sprite", SpriteFragSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KMesh3DVertGlsl, EShaderStageType::Vertex, "M3D", Mesh3DVertSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KMesh3DFragGlsl, EShaderStageType::Fragment, "M3D", Mesh3DFragSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KComputeWriteCompGlsl, EShaderStageType::Compute, "CompWrite", ComputeWriteSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KGpuCullCompGlsl, EShaderStageType::Compute, "GpuCull", GpuCullSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KComputeStorageImageGlsl, EShaderStageType::Compute, "StorageImg", StorageImgSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KMrt2FragGlsl, EShaderStageType::Fragment, "Mrt2", Mrt2FragSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KSampledArrayFragGlsl, EShaderStageType::Fragment, "ArraySample", ArrayFragSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KSampledDepthFragGlsl, EShaderStageType::Fragment, "DepthRead", DepthReadFragSpv));
		EXPECT(Compiler->CompileGlslStageToSpirv(KComputeFillFragGlsl, EShaderStageType::Fragment, "CompConsume", ComputeConsumerFragSpv));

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
		const auto ExecuteGraph = [this](FRDGBuilder& Graph)
		{
			EXPECT(Graph);
			const auto Id = Graph.GetGraphId();
			const auto Slot = Graph.GetSlot();
			const auto Execution = Graph.Execute(TaskSystem());
			EXPECT(Execution && Execution.Task.IsValid() && !Graph);
			EXPECT(Execution.GraphId == Id && Execution.Slot == Slot);
			return Execution;
		};
		const auto ExecuteAndWait = [&](FRDGBuilder& Graph)
		{
			const auto Execution = ExecuteGraph(Graph);
			TaskSystem().Wait(Execution.Task);
			EXPECT(Execution.GetStatus() == ERDGSubmitStatus::Accepted);
		};
		{
			FRHIInitDesc InitDesc{};
			InitDesc.FramesInFlight      = KFramesInFlight;
			InitDesc.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
			EXPECT(RHI->Initialize(std::move(InitDesc)));
			EXPECT(RHI->IsInitialized() && RHI->GetSwapchainInfo().Surface == ERHISurfaceStatus::Unsupported && !RHI->HasPresentationSurface());
			EXPECT(!RHI->GetCapabilities().bSupportsDirectSwapchainRender);
			EXPECT(RHI->GetFramesInFlight() == KFramesInFlight);
			// Initialize establishes ownership once. A second owner must never be told
			// that its configuration took effect, even if it happens to match.
			for (const std::size_t Requested : std::array<std::size_t, 3>{ KFramesInFlight, 3, 0 })
			{
				FRHIInitDesc Duplicate{};
				Duplicate.FramesInFlight = Requested;
				Duplicate.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
				EXPECT(!RHI->Initialize(std::move(Duplicate)));
				EXPECT(RHI->IsInitialized() && RHI->GetSwapchainInfo().Surface == ERHISurfaceStatus::Unsupported);
				EXPECT(RHI->GetFramesInFlight() == KFramesInFlight);
				EXPECT(RHI->GetCurrentFrameEpoch() == 0);
			}
			EXPECT(!RHI->BeginFrameSlot(KFramesInFlight));
			EXPECT(RHI->GetDeviceFault() == ERHIDeviceFault::None);
			{
				std::array<FRHISubmitBatch, 4> Batches{};
				Batches[1].Queue = ERHIQueueType::AsyncCompute;
				Batches[3].Queue = ERHIQueueType::AsyncCompute;
				EXPECT(RHI->BeginFrameSlot(0));
				for (auto Dep : {1u, 3u, 4u}) // same queue, self and out-of-range
				{
					Batches[3].WaitBatchIndex = Dep;
					EXPECT(!RHI->SubmitBatches(0, Batches));
				}
				Batches[3].WaitBatchIndex = 2;
				Batches[1].WaitBatchIndex = 2; // future producer
				const auto InvalidDependency = RHI->SubmitBatches(0, Batches);
				EXPECT(InvalidDependency.Status == ERHISubmitStatus::Rejected);
				Batches[1].WaitBatchIndex = 0;
				EXPECT(RHI->GetCurrentFrameEpoch() == 0);
				EXPECT(InvalidDependency.Presentation == ERHIPresentationResult::NotRequested);
				if (RHI->GetCapabilities().bSupportsAsyncComputeBatches)
				{
					for (std::size_t I = 0; I < 64; ++I)
					{
						const auto Slot = I % KFramesInFlight;
						EXPECT(RHI->BeginFrameSlot(Slot));
						EXPECT(RHI->SubmitBatches(Slot, Batches));
						EXPECT(!RHI->SubmitBatches(Slot, Batches));
					}
					EXPECT(RHI->BeginFrameSlot(1));
					EXPECT(RHI->GetCompletedFrameEpoch() == RHI->GetCurrentFrameEpoch());
				}
				EXPECT(RHI->WaitIdle());
				EXPECT(RHI->GetCounters().ValidationErrors == 0);
			}

			TestTextureTransfers(*RHI);
			EXPECT(RDG->Initialize(WorkerPool()));
			EXPECT(RDG->IsInitialized() && RDG->GetSlotCount() == KFramesInFlight);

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
				CompDesc.ComputeShader             = FRHIShaderBytecode::FromSpirV(ComputeWriteSpv);
				CompDesc.Layout.PushConstantBytes         = sizeof(std::uint32_t);
				CompDesc.Layout.StorageBufferBindingCount = 1;
				CompDesc.DebugName                 = "CompWritePSO";
				FRHIComputePipelineHandle CompPso  = RDG->GetOrCreateComputePipeline(CompDesc);
				EXPECT(CompPso.IsValid());
				EXPECT(RDG->GetOrCreateComputePipeline(CompDesc) == CompPso); // cache hit
				EXPECT(RDG->GetCachedComputePipelineCount() == 1);
				CheckRhiRequestValidation(*RHI, *RDG, CompDesc);

				// Pipeline cache save & reload + corrupt rejection
				std::vector<std::byte> CacheBlob;
				EXPECT(RHI->SavePipelineCacheBytes(CacheBlob));
				EXPECT(!CacheBlob.empty());
				FRHIPipelineCacheStats CacheStats{};
				RHI->GetPipelineCacheStats(CacheStats);
				EXPECT(CacheStats.bCacheValid && CacheStats.CreatedPipelineCount > 0);
				EXPECT(CacheStats.LastSavedBytes == CacheBlob.size());
				const auto Rejections = CacheStats.RejectedLoadCount;
				EXPECT(RHI->LoadPipelineCacheBytes(CacheBlob));
				std::vector<std::byte> Corrupt = CacheBlob;
				Corrupt.front() ^= std::byte{ 1 };
				EXPECT(!RHI->LoadPipelineCacheBytes(Corrupt));
				Corrupt = CacheBlob;
				Corrupt.back() ^= std::byte{ 1 };
				EXPECT(!RHI->LoadPipelineCacheBytes(Corrupt));
				Corrupt.pop_back();
				EXPECT(!RHI->LoadPipelineCacheBytes(Corrupt));
				RHI->GetPipelineCacheStats(CacheStats);
				EXPECT(CacheStats.bCacheValid && CacheStats.RejectedLoadCount == Rejections + 3);
				EXPECT(CacheStats.LastLoadedBytes == CacheBlob.size());
				EXPECT(RHI->LoadPipelineCacheBytes(CacheBlob));

				// AsyncCompute queue execution
				IRHICommandList* AsyncCmd = RHI->AcquireAsyncComputeCommandList();
				EXPECT(AsyncCmd != nullptr);
				AsyncCmd->Begin();
				AsyncCmd->BindComputePipeline(CompPso);
				AsyncCmd->BindStorageBuffer(0, OutBuf);
				const std::uint32_t Bias = 7u;
				AsyncCmd->PushConstants(0, std::as_bytes(std::span(&Bias, 1)));
				AsyncCmd->Dispatch(4, 1, 1);
				const auto AsyncCmdResult = AsyncCmd->End();

				FRHIQueuePoint AsyncPoint{};
				EXPECT(RHI->SubmitAsyncCompute(AsyncCmdResult.Handle, AsyncPoint));
				EXPECT(AsyncPoint.IsValid());
				const auto WaitStart = std::chrono::steady_clock::now();
				while (!RHI->IsQueuePointComplete(AsyncPoint))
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
				EXPECT(RHI->WaitIdle());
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
			EXPECT(RHI->UploadTextureBlocking(SpriteTex, std::as_bytes(std::span(WhitePixels))));

			FRHIGraphicsPipelineDesc SpritePsoDesc{};
			SpritePsoDesc.VertexShader               = FRHIShaderBytecode::FromSpirV(FullscreenVertSpv);
			SpritePsoDesc.FragmentShader             = FRHIShaderBytecode::FromSpirV(SpriteFragSpv);
			SpritePsoDesc.Targets = {1, {ERHIFormat::R8G8B8A8_UNorm}, ERHIFormat::Unknown};
			SpritePsoDesc.Layout.PushConstantBytes          = 16;
			SpritePsoDesc.Layout.SampledTextureBindingCount = 1;
			SpritePsoDesc.ColorBlendModes[0]         = ERHIBlendModeType::AlphaBlend;
			SpritePsoDesc.bDepthTest                 = false;
			SpritePsoDesc.bDepthWrite                = false;
			SpritePsoDesc.CullMode                   = ERHICullMode::None;
			SpritePsoDesc.DebugName                  = "Sprite2D";
			FRHIPipelineHandle SpritePso             = RDG->GetOrCreateGraphicsPipeline(SpritePsoDesc);
			EXPECT(SpritePso.IsValid());
			{
				// Vary only disabled state and unused color targets. A cache miss here
				// would rebuild the same pipeline once per request.
				const auto Before = RDG->GetCachedPipelineCount();
				FRHIPipelineCacheStats Stats{};
				RHI->GetPipelineCacheStats(Stats);
				const auto Builds = Stats.CreatedPipelineCount;
				unsigned Hits = 0;
				constexpr unsigned Variations = 128;
				for (unsigned N = 1; N <= Variations; ++N)
				{
					auto Equivalent = SpritePsoDesc;
					Equivalent.StencilFront.CompareMask = N;
					Equivalent.StencilBack.WriteMask = N;
					Equivalent.DepthBiasConstant = static_cast<float>(N);
					Equivalent.DepthBiasSlope = -static_cast<float>(N);
					Equivalent.Targets.ColorFormats.back() = ERHIFormat::R16G16B16A16_SFloat;
					Equivalent.ColorBlendModes.back() = ERHIBlendModeType::Additive;
					Hits += RDG->GetOrCreateGraphicsPipeline(Equivalent) == SpritePso;
				}
				const auto Growth = RDG->GetCachedPipelineCount() - Before;
				std::printf("RDG PSO inactive variants=%u hits=%u cache_growth=%zu\n", Variations, Hits, Growth);
				EXPECT(Hits == Variations && Growth == 0);
				RHI->GetPipelineCacheStats(Stats);
				EXPECT(Stats.CreatedPipelineCount == Builds);

				auto Distinct = SpritePsoDesc;
				Distinct.ColorBlendModes[0] = ERHIBlendModeType::Opaque;
				const auto Opaque = RDG->GetOrCreateGraphicsPipeline(Distinct);
				EXPECT(Opaque.IsValid() && Opaque != SpritePso);
				Distinct.bDepthBias = true;
				EXPECT(RDG->GetOrCreateGraphicsPipeline(Distinct) == Opaque); // no depth attachment
				Distinct.Targets.DepthFormat = ERHIFormat::D32_SFloat;
				Distinct.bDepthTest = true;
				Distinct.DepthBiasConstant = 1.0f;
				const auto Biased = RDG->GetOrCreateGraphicsPipeline(Distinct);
				EXPECT(Biased.IsValid() && Biased != Opaque);
				Distinct.DepthBiasSlope = -0.0f;
				EXPECT(RDG->GetOrCreateGraphicsPipeline(Distinct) == Biased);
				Distinct.DepthBiasConstant = 2.0f;
				const auto MoreBias = RDG->GetOrCreateGraphicsPipeline(Distinct);
				EXPECT(MoreBias.IsValid() && MoreBias != Biased);
				Distinct.DepthBiasConstant = std::numeric_limits<float>::infinity();
				EXPECT(!RDG->GetOrCreateGraphicsPipeline(Distinct).IsValid());
				Distinct = SpritePsoDesc;
				Distinct.DepthCompareOp = static_cast<ERHICompareOp>(0xFF);
				EXPECT(!RDG->GetOrCreateGraphicsPipeline(Distinct).IsValid());
				Distinct = SpritePsoDesc;
				Distinct.Targets.ColorFormats[0] = ERHIFormat::R32_UInt;
				EXPECT(!RDG->GetOrCreateGraphicsPipeline(Distinct).IsValid()); // integer blend
				Distinct.Targets.ColorFormats[0] = ERHIFormat::Unknown;
				EXPECT(!RDG->GetOrCreateGraphicsPipeline(Distinct).IsValid());
				Distinct = SpritePsoDesc;
				Distinct.Targets.ColorAttachmentCount = KMaxRHIColorAttachments + 1;
				EXPECT(!RDG->GetOrCreateGraphicsPipeline(Distinct).IsValid());
				EXPECT(RDG->GetCachedPipelineCount() == Before + 3);
				RHI->GetPipelineCacheStats(Stats);
				EXPECT(Stats.CreatedPipelineCount == Builds + 3);

				FRHIGraphicsPipelineDesc DepthOnly{};
				DepthOnly.VertexShader = SpritePsoDesc.VertexShader;
				DepthOnly.Targets = {1, {ERHIFormat::R8G8B8A8_UNorm}, ERHIFormat::D32_SFloat};
				EXPECT(!RDG->GetOrCreateGraphicsPipeline(DepthOnly).IsValid()); // missing fragment
				DepthOnly.Targets.ColorAttachmentCount = 0;
				const auto DepthPso = RDG->GetOrCreateGraphicsPipeline(DepthOnly);
				EXPECT(DepthPso.IsValid());
				DepthOnly.Targets.ColorFormats[0] = ERHIFormat::Unknown;
				DepthOnly.ColorBlendModes[0] = ERHIBlendModeType::Additive;
				EXPECT(RDG->GetOrCreateGraphicsPipeline(DepthOnly) == DepthPso);
				DepthOnly.Targets.DepthFormat = ERHIFormat::Unknown;
				EXPECT(!RDG->GetOrCreateGraphicsPipeline(DepthOnly).IsValid());
			}

			FRHIGraphicsPipelineDesc UIOverlayPsoDesc = SpritePsoDesc;
			UIOverlayPsoDesc.FragmentShader             = FRHIShaderBytecode::FromSpirV(SolidFragSpv);
			UIOverlayPsoDesc.Layout.SampledTextureBindingCount = 0;
			UIOverlayPsoDesc.DebugName                  = "UIOverlay";
			FRHIPipelineHandle UIOverlayPso             = RDG->GetOrCreateGraphicsPipeline(UIOverlayPsoDesc);
			EXPECT(UIOverlayPso.IsValid());

			{
				(void)TaskSystem().Advance(FrameIndex++);
				std::size_t RenderSlot = 0;
				{
					FRDGBuilder Graph(*RDG);
					EXPECT(Graph);
					RenderSlot = Graph.GetSlot();

					FRDGTextureHandle Canvas = Graph.ImportRenderTarget("Canvas2D");
					EXPECT(Canvas.IsValid());
					FRDGTextureHandle ExtSprite = Graph.ImportExternalTexture(
						"SpriteTex", SpriteTex, SpriteTexDesc, ERHITextureState::ShaderRead);
					EXPECT(ExtSprite.IsValid());

					// Pass 1: 2D Sprite fills canvas with opaque red (255, 0, 0, 255)
					EXPECT(Graph.AddPass("Sprite2D.Pass",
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
								Ctx.CommandList.PushConstants(0, std::as_bytes(std::span(&Tint, 1)));
								Ctx.CommandList.Draw(3);
								Ctx.CommandList.EndRendering();
							};
						}));

					// Pass 2: Declarative UI overlay on right half with scissor + 50% alpha green
					EXPECT(Graph.AddPass("UI.OverlayPass",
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
								Ctx.CommandList.PushConstants(0, std::as_bytes(std::span(&UiColor, 1)));
								Ctx.CommandList.Draw(3);
								Ctx.CommandList.EndRendering();
							};
						}));

					ExecuteAndWait(Graph);
				}

				// Read back Canvas2D and verify left pixel == red, right pixel == blended red+green
				std::uint32_t          OutW = 0, OutH = 0;
				std::vector<std::byte> Pixels;
				EXPECT(RDG->ReadbackRenderTarget("Canvas2D", RenderSlot, OutW, OutH, Pixels));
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
				const auto BlockingUploads = RHI->GetCounters().BlockingUploads;
				const Tests::FRdgMesh3DVF Factory;
				FVertexInputLayout Layout{};
				EXPECT(Factory.BuildInputLayout({}, EVertexFactoryPassType::Default, Layout));

				FRHIGraphicsPipelineDesc FwdDesc{};
				FwdDesc.VertexShader      = FRHIShaderBytecode::FromSpirV(Mesh3DVertSpv);
				FwdDesc.FragmentShader    = FRHIShaderBytecode::FromSpirV(Mesh3DFragSpv);
				FwdDesc.VertexBindings    = Layout.Bindings;
				FwdDesc.VertexAttributes  = Layout.Attributes;
				FwdDesc.Targets = {1, {ERHIFormat::R8G8B8A8_UNorm}, ERHIFormat::D32_SFloat};
				FwdDesc.Layout.PushConstantBytes = 16;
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

				(void)TaskSystem().Advance(FrameIndex++);
				std::size_t RenderSlot = 0;
				{
					FRDGBuilder Graph(*RDG);
					EXPECT(Graph);
					RenderSlot = Graph.GetSlot();

					FRDGTextureHandle Color = Graph.ImportRenderTarget("Canvas2D");
					FRDGTextureHandle Depth = Graph.CreateTransientTexture(DepthDesc);
					EXPECT(Color.IsValid() && Depth.IsValid());

					Tests::FTriangleBuffers Inputs{};
					EXPECT(Tests::AddTriangleUpload(Graph.View(), Inputs));
					EXPECT(Graph.AddPass("Forward3D.Draw",
						[Color, Depth, FwdPso, Inputs, Factory](IRDGPassBuilder& Pass) -> FRDGExecuteFn
						{
							EXPECT(Pass.WriteTexture(Color));
							EXPECT(Inputs.Read(Pass));
							EXPECT(Pass.WriteTexture(Depth)); // derives DepthStencilAttachment
							return [Color, Depth, FwdPso, Inputs, Factory](const FRDGPassContext& Ctx)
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
								const auto Geom = Inputs.Resolve(Ctx);
								EXPECT(Factory.BindStreams(Ctx.CommandList, Geom));
								const float Blue[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
								Ctx.CommandList.PushConstants(0, std::as_bytes(std::span(&Blue, 1)));
								Ctx.CommandList.DrawIndexed(Geom.IndexCount);
								Ctx.CommandList.EndRendering();
							};
						}));

					ExecuteAndWait(Graph);
				}

				std::uint32_t          OutW = 0, OutH = 0;
				std::vector<std::byte> Pixels;
				EXPECT(RDG->ReadbackRenderTarget("Canvas2D", RenderSlot, OutW, OutH, Pixels));
				EXPECT(std::to_integer<std::uint8_t>(Pixels[0]) < 10
					&& std::to_integer<std::uint8_t>(Pixels[1]) < 10
					&& std::to_integer<std::uint8_t>(Pixels[2]) > 240);

				// ── 2d. PC GPU-Driven contract: Compute Cull -> IndirectRead -> DrawIndexedIndirect(Count)
				FRHIComputePipelineDesc CullDesc{};
				CullDesc.ComputeShader             = FRHIShaderBytecode::FromSpirV(GpuCullSpv);
				CullDesc.Layout.StorageBufferBindingCount = 2;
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

				(void)TaskSystem().Advance(FrameIndex++);
				std::size_t RenderSlot2 = 0;
				{
					FRDGBuilder Graph(*RDG);
					EXPECT(Graph);
					RenderSlot2 = Graph.GetSlot();

					FRDGTextureHandle Color  = Graph.ImportRenderTarget("Canvas2D");
					FRDGTextureHandle Depth  = Graph.CreateTransientTexture(DepthDesc);
					FRDGBufferHandle  ArgBuf = Graph.CreateTransientBuffer(IndirectArgDesc);
					FRDGBufferHandle  CntBuf = Graph.CreateTransientBuffer(IndirectCntDesc);
					EXPECT(ArgBuf.IsValid() && CntBuf.IsValid());

					Tests::FTriangleBuffers Inputs{};
					EXPECT(Tests::AddTriangleUpload(Graph.View(), Inputs));

					// Compute writes indirect command + draw count
					EXPECT(Graph.AddPass("GPUDriven.Cull",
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
						}));

					// Graphics reads IndirectRead and draws green via DrawIndexedIndirectCount (or Indirect)
					const bool bIndirectCount = RHI->GetCapabilities().bDrawIndirectCount;
					EXPECT(Graph.AddPass("GPUDriven.Draw",
						[Color, Depth, ArgBuf, CntBuf, FwdPso, Inputs, bIndirectCount,
							Factory](IRDGPassBuilder& Pass) -> FRDGExecuteFn
						{
							EXPECT(Pass.ReadBuffer(ArgBuf, ERHIBufferState::IndirectRead));
							EXPECT(Pass.ReadBuffer(CntBuf, ERHIBufferState::IndirectRead));
							EXPECT(Inputs.Read(Pass));
							EXPECT(Pass.WriteTexture(Color));
							EXPECT(Pass.WriteTexture(Depth));
							return [Color, Depth, ArgBuf, CntBuf, FwdPso, Inputs, bIndirectCount,
								Factory](const FRDGPassContext& Ctx)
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
								const auto Geom = Inputs.Resolve(Ctx);
								EXPECT(Factory.BindStreams(Ctx.CommandList, Geom));
								const float Green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
								Ctx.CommandList.PushConstants(0, std::as_bytes(std::span(&Green, 1)));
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
						}));

					ExecuteAndWait(Graph);
				}

				EXPECT(RDG->ReadbackRenderTarget("Canvas2D", RenderSlot2, OutW, OutH, Pixels));
				EXPECT(std::to_integer<std::uint8_t>(Pixels[0]) < 10
					&& std::to_integer<std::uint8_t>(Pixels[1]) > 240
					&& std::to_integer<std::uint8_t>(Pixels[2]) < 10);

				EXPECT(RHI->GetCounters().BlockingUploads == BlockingUploads);
			}

			// ── 2e. Same-state consecutive StorageWrite WAW barrier & transient reuse ───────
			{
				FRHIComputePipelineDesc ImgCompDesc{};
				ImgCompDesc.ComputeShader            = FRHIShaderBytecode::FromSpirV(StorageImgSpv);
				ImgCompDesc.Layout.PushConstantBytes        = 16;
				ImgCompDesc.Layout.StorageImageBindingCount = 1;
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

				// Run 3 graphs to verify transient pool reuse + consecutive StorageWrite WAW barrier
				std::size_t UavSlot = 0;
				for (int Round = 0; Round < 3; ++Round)
				{
					(void)TaskSystem().Advance(FrameIndex++);
					{
						FRDGBuilder Graph(*RDG);
						EXPECT(Graph);

						UavSlot = Graph.GetSlot();
						FRDGTextureHandle Target = Graph.ImportRenderTarget("UavTarget");
						FRDGTextureHandle Temp   = Graph.CreateTransientTexture(UavDesc);
						EXPECT(Target.IsValid() && Temp.IsValid());

						// Clear to 0 via ColorAttachment
						EXPECT(Graph.AddPass("Clear",
							[Target, Temp](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.WriteTexture(Target, ERHITextureState::ColorAttachment));
								EXPECT(Pass.WriteTexture(Temp, ERHITextureState::ColorAttachment));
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
							}));

						// Two consecutive StorageWrite compute passes (+0.25 red, then +0.50 red -> 0.75)
						EXPECT(Graph.AddPass("AddQuarter",
							[Target, ImgPso](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.WriteTexture(Target, ERHITextureState::StorageWrite));
								return [Target, ImgPso](const FRDGPassContext& Ctx)
								{
									Ctx.CommandList.BindComputePipeline(ImgPso);
									Ctx.CommandList.BindStorageTexture(0, Ctx.GetRHITexture(Target));
									const float Delta[4] = { 0.25f, 0.0f, 0.0f, 0.0f };
									Ctx.CommandList.PushConstants(0, std::as_bytes(std::span(&Delta, 1)));
									Ctx.CommandList.Dispatch(W / 8, H / 8, 1);
								};
							}));

						EXPECT(Graph.AddPass("AddHalf",
							[Target, ImgPso](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.WriteTexture(Target, ERHITextureState::StorageWrite));
								return [Target, ImgPso](const FRDGPassContext& Ctx)
								{
									Ctx.CommandList.BindComputePipeline(ImgPso);
									Ctx.CommandList.BindStorageTexture(0, Ctx.GetRHITexture(Target));
									const float Delta[4] = { 0.50f, 0.0f, 0.0f, 0.0f };
									Ctx.CommandList.PushConstants(0, std::as_bytes(std::span(&Delta, 1)));
									Ctx.CommandList.Dispatch(W / 8, H / 8, 1);
								};
							}));

						ExecuteAndWait(Graph);
					}
				}

				EXPECT(RDG->GetTransientStats().TextureReuses >= 1);

				std::uint32_t          OutW = 0, OutH = 0;
				std::vector<std::byte> Pixels;
				EXPECT(RDG->ReadbackRenderTarget("UavTarget", UavSlot, OutW, OutH, Pixels));
				const std::uint8_t Red = std::to_integer<std::uint8_t>(Pixels[0]);
				EXPECT(Red >= 180 && Red <= 205); // ~0.75 * 255 = 191
			}

			// ── 2f. Builder lifetime, overlapping declarations, cancellation and stale handles
			{
				// Independent declarations can be moved and executed out of declaration order.
				{
					FRDGBuilder Original(*RDG);
					FRDGBuilder Nested(*RDG);
					EXPECT(Original && Nested && Nested.GetGraphId() > Original.GetGraphId());
					EXPECT(Nested.GetSlot() != Original.GetSlot());
					FRDGBuilder Moved = std::move(Original);
					EXPECT(!Original && Moved);
					(void)TaskSystem().Advance(FrameIndex++);
					const auto First = ExecuteGraph(Nested);
					const auto Second = ExecuteGraph(Moved);
					EXPECT(First.Task != Second.Task && First.GraphId > Second.GraphId);
					TaskSystem().Wait(Second.Task);
					TaskSystem().Wait(First.Task);
					EXPECT(RDG->WaitForSubmissions());
				}

				// Cancellation consumes a logical slot but neither advances Tasks nor submits work.
				{
					const auto CpuTick = TaskSystem().Frame();
					const auto Before = RHI->GetCurrentFrameEpoch();
					FRDGBuilder Independent;
					EXPECT(!Independent);
					Independent = FRDGBuilder(*RDG);
					EXPECT(Independent);
					const auto AbortedId = Independent.GetGraphId();
					const auto AbortedSlot = Independent.GetSlot();
					Independent.Abort();
					EXPECT(!Independent && RHI->GetCurrentFrameEpoch() == Before);

					FRDGBuilder Next(*RDG);
					EXPECT(Next && Next.GetGraphId() > AbortedId);
					EXPECT(Next.GetSlot() == (AbortedSlot + 1) % RDG->GetSlotCount());
					ExecuteAndWait(Next);
					EXPECT(TaskSystem().Frame() == CpuTick && RHI->GetCurrentFrameEpoch() == Before + 1);
					EXPECT(RDG->WaitForSubmissions());
				}

				// Scope exit without Execute() must auto-abort so the next graph succeeds.
				{
					(void)TaskSystem().Advance(FrameIndex++);
					FRDGBuilder Invalid(*RDG);
					EXPECT(Invalid && Invalid.AddPass("InvalidCommand", [](IRDGPassBuilder& Pass) -> FRDGExecuteFn
					{
						Pass.SetFlags(ERDGPassFlags::NeverCull);
						return [](const FRDGPassContext& Context) { Context.CommandList.Draw(3); };
					}));
					const auto Failed = ExecuteGraph(Invalid);
					TaskSystem().Wait(Failed.Task);
					EXPECT(Failed.GetFailure().Stage == ERDGFailureStage::Recording);
					EXPECT(Failed.GetFailure().PassIndex == 0);
					EXPECT(Failed.GetFailure().RecordingError != ERHIRecordingError::None);
					EXPECT(Failed.GetStatus() == ERDGSubmitStatus::Failed);
					EXPECT(!RDG->WaitForSubmissions());

					(void)TaskSystem().Advance(FrameIndex++);
					{
						FRDGBuilder Abandoned(*RDG);
						EXPECT(Abandoned);
						EXPECT(Abandoned.AddPass("AbandonedNoOp",
							[](IRDGPassBuilder&) -> FRDGExecuteFn
							{
								return [](const FRDGPassContext&) {};
							}));
						// Intentionally leave scope without calling Execute().
					}
					EXPECT(Failed.GetStatus() == ERDGSubmitStatus::Failed);

					(void)TaskSystem().Advance(FrameIndex++);
					FRDGBuilder FollowUp(*RDG);
					ExecuteAndWait(FollowUp);
				}

				// Stale handle inside pass setup must fault the frame and abort submit
				{
					FRDGTextureHandle   StaleHandle{ 0, 99999 };
					(void)TaskSystem().Advance(FrameIndex++);
					FRDGBuilder Graph(*RDG);
					EXPECT(Graph);
					EXPECT(!Graph.SetPresentSource(StaleHandle));
					EXPECT(!Graph.AddPass("BadStalePass",
						[StaleHandle](IRDGPassBuilder& Pass) -> FRDGExecuteFn
						{
							EXPECT(!Pass.ReadTexture(StaleHandle));
							EXPECT(Pass.HasError());
							return [](const FRDGPassContext&) {};
						}));
					EXPECT(Graph.HasBuildError());
					EXPECT(!Graph.Execute(TaskSystem()));
					EXPECT(!Graph);
				}
			}

			// ── 2g. Batch 1 RHI features: MRT (2 color targets + independent blend), Texture2DArray
			//        per-mip/layer rendering, DepthReadOnly + Stencil, MSAA 4x + Resolve, LineList + DepthClamp
			{
				// (i) MRT: render simultaneously to two RTs (RT0 opaque red, RT1 alpha-blended green over blue)
				FRHITextureDesc MrtDesc{};
				MrtDesc.Width  = W;
				MrtDesc.Height = H;
				MrtDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
				MrtDesc.Usage  = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
				EXPECT(RDG->CreateOrResizeRenderTarget("MrtRT0", MrtDesc));
				EXPECT(RDG->CreateOrResizeRenderTarget("MrtRT1", MrtDesc));

				FRHIGraphicsPipelineDesc MrtPsoDesc{};
				MrtPsoDesc.VertexShader          = FRHIShaderBytecode::FromSpirV(FullscreenVertSpv);
				MrtPsoDesc.FragmentShader        = FRHIShaderBytecode::FromSpirV(Mrt2FragSpv);
				MrtPsoDesc.Targets.ColorAttachmentCount  = 2;
				MrtPsoDesc.Targets.ColorFormats[0]       = ERHIFormat::R8G8B8A8_UNorm;
				MrtPsoDesc.Targets.ColorFormats[1]       = ERHIFormat::R8G8B8A8_UNorm;
				MrtPsoDesc.ColorBlendModes[0]    = ERHIBlendModeType::Opaque;
				MrtPsoDesc.ColorBlendModes[1]    = ERHIBlendModeType::AlphaBlend;
				MrtPsoDesc.Targets.DepthFormat           = ERHIFormat::Unknown;
				MrtPsoDesc.Layout.PushConstantBytes     = 32;
				MrtPsoDesc.bDepthTest            = false;
				MrtPsoDesc.bDepthWrite           = false;
				MrtPsoDesc.CullMode              = ERHICullMode::None;
				MrtPsoDesc.DebugName             = "Mrt2PSO";
				if (!RHI->GetCapabilities().bIndependentBlend)
				{
					EXPECT(!RDG->GetOrCreateGraphicsPipeline(MrtPsoDesc).IsValid());
					MrtPsoDesc.ColorBlendModes[1] = ERHIBlendModeType::Opaque;
				}
				FRHIPipelineHandle MrtPso        = RDG->GetOrCreateGraphicsPipeline(MrtPsoDesc);
				EXPECT(MrtPso.IsValid());

				(void)TaskSystem().Advance(FrameIndex++);
				std::size_t RenderSlotMrt = 0;
				{
					FRDGBuilder Graph(*RDG);
					EXPECT(Graph);
					RenderSlotMrt = Graph.GetSlot();
					FRDGTextureHandle RT0 = Graph.ImportRenderTarget("MrtRT0");
					FRDGTextureHandle RT1 = Graph.ImportRenderTarget("MrtRT1");
					EXPECT(Graph.AddPass("Mrt.ClearRT1",
						[RT1](IRDGPassBuilder& Pass) -> FRDGExecuteFn
						{
							EXPECT(Pass.WriteTexture(RT1, ERHITextureState::ColorAttachment));
							return [RT1](const FRDGPassContext& Ctx)
							{
								FRHIRenderingColorAttachment Att{};
								Att.Texture    = Ctx.GetRHITexture(RT1);
								Att.LoadOp     = ERHILoadOp::Clear;
								Att.StoreOp    = ERHIStoreOp::Store;
								Att.ClearValue = { 0.0f, 0.0f, 1.0f, 1.0f };
								FRHIRenderingInfo Info{};
								Info.RenderArea       = { W, H };
								Info.ColorAttachments = std::span(&Att, 1);
								Ctx.CommandList.BeginRendering(Info);
								Ctx.CommandList.EndRendering();
							};
						}));
					EXPECT(Graph.AddPass("Mrt.DrawBoth",
						[RT0, RT1, MrtPso](IRDGPassBuilder& Pass) -> FRDGExecuteFn
						{
							EXPECT(Pass.WriteTexture(RT0, ERHITextureState::ColorAttachment));
							EXPECT(Pass.WriteTexture(RT1, ERHITextureState::ColorAttachment));
							return [RT0, RT1, MrtPso](const FRDGPassContext& Ctx)
							{
								std::array<FRHIRenderingColorAttachment, 2> Atts{};
								Atts[0].Texture    = Ctx.GetRHITexture(RT0);
								Atts[0].LoadOp     = ERHILoadOp::Clear;
								Atts[0].StoreOp    = ERHIStoreOp::Store;
								Atts[0].ClearValue = { 0.0f, 0.0f, 0.0f, 1.0f };
								Atts[1].Texture    = Ctx.GetRHITexture(RT1);
								Atts[1].LoadOp     = ERHILoadOp::Load;
								Atts[1].StoreOp    = ERHIStoreOp::Store;
								FRHIRenderingInfo Info{};
								Info.RenderArea       = { W, H };
								Info.ColorAttachments = Atts;
								Ctx.CommandList.BeginRendering(Info);
								Ctx.CommandList.BindPipeline(MrtPso);
								const float Colors[8] = {
									1.0f, 0.0f, 0.0f, 1.0f, // RT0: red (opaque)
									0.0f, 1.0f, 0.0f, 0.5f, // RT1: 50% green over blue
								};
								Ctx.CommandList.PushConstants(0, std::as_bytes(std::span(&Colors, 1)));
								Ctx.CommandList.Draw(3);
								Ctx.CommandList.EndRendering();
							};
						}));
					ExecuteAndWait(Graph);
				}

				std::uint32_t OutW = 0, OutH = 0;
				std::vector<std::byte> Pixels;
				EXPECT(RDG->ReadbackRenderTarget("MrtRT0", RenderSlotMrt, OutW, OutH, Pixels));
				EXPECT(std::to_integer<std::uint8_t>(Pixels[0]) > 240 && std::to_integer<std::uint8_t>(Pixels[1]) < 10);
				EXPECT(RDG->ReadbackRenderTarget("MrtRT1", RenderSlotMrt, OutW, OutH, Pixels));
				EXPECT(std::to_integer<std::uint8_t>(Pixels[1]) > 110 && std::to_integer<std::uint8_t>(Pixels[1]) < 145
					&& std::to_integer<std::uint8_t>(Pixels[2]) > 110 && std::to_integer<std::uint8_t>(Pixels[2]) < 145);

				// (ii) Texture2DArray (3 layers, 2 mips) -> render into layer 2 mip 1 -> sample into Canvas2D
				FRHITextureDesc ArrDesc{};
				ArrDesc.Width       = W;
				ArrDesc.Height      = H;
				ArrDesc.MipLevels   = 2;
				ArrDesc.ArrayLayers = 3;
				ArrDesc.Dimension   = ERHITextureDimension::Texture2DArray;
				ArrDesc.Format      = ERHIFormat::R8G8B8A8_UNorm;
				ArrDesc.Usage       = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled;

				FRHIGraphicsPipelineDesc ArrSamplePsoDesc{};
				ArrSamplePsoDesc.VertexShader               = FRHIShaderBytecode::FromSpirV(FullscreenVertSpv);
				ArrSamplePsoDesc.FragmentShader             = FRHIShaderBytecode::FromSpirV(ArrayFragSpv);
				ArrSamplePsoDesc.Targets = {1, {ERHIFormat::R8G8B8A8_UNorm}, ERHIFormat::Unknown};
				ArrSamplePsoDesc.Layout.PushConstantBytes          = 16;
				ArrSamplePsoDesc.Layout.SampledTextureBindingCount = 1;
				ArrSamplePsoDesc.bDepthTest                 = false;
				ArrSamplePsoDesc.bDepthWrite                = false;
				ArrSamplePsoDesc.CullMode                   = ERHICullMode::None;
				ArrSamplePsoDesc.DebugName                  = "ArraySamplePSO";
				FRHIPipelineHandle ArrSamplePso             = RDG->GetOrCreateGraphicsPipeline(ArrSamplePsoDesc);
				EXPECT(ArrSamplePso.IsValid());

				(void)TaskSystem().Advance(FrameIndex++);
				std::size_t RenderSlotArr = 0;
				{
					FRDGBuilder Graph(*RDG);
					EXPECT(Graph);
					RenderSlotArr = Graph.GetSlot();
					FRDGTextureHandle ArrTex = Graph.CreateTransientTexture(ArrDesc);
					FRDGTextureHandle OutRT  = Graph.ImportRenderTarget("Canvas2D");
					EXPECT(Graph.AddPass("Array.RenderSlice2Mip1",
						[ArrTex](IRDGPassBuilder& Pass) -> FRDGExecuteFn
						{
							EXPECT(Pass.WriteTexture(ArrTex, ERHITextureState::ColorAttachment));
							return [ArrTex](const FRDGPassContext& Ctx)
							{
								FRHIRenderingColorAttachment Att{};
								Att.Texture    = Ctx.GetRHITexture(ArrTex);
								Att.MipLevel   = 1;
								Att.ArrayLayer = 2;
								Att.LoadOp     = ERHILoadOp::Clear;
								Att.StoreOp    = ERHIStoreOp::Store;
								Att.ClearValue = { 0.0f, 1.0f, 1.0f, 1.0f }; // cyan
								FRHIRenderingInfo Info{};
								Info.RenderArea       = { W / 2, H / 2 };
								Info.ColorAttachments = std::span(&Att, 1);
								Ctx.CommandList.BeginRendering(Info);
								Ctx.CommandList.EndRendering();
							};
						}));
					EXPECT(Graph.AddPass("Array.SampleSlice2Mip1",
						[ArrTex, OutRT, ArrSamplePso](IRDGPassBuilder& Pass) -> FRDGExecuteFn
						{
							EXPECT(Pass.ReadTexture(ArrTex, ERHITextureState::ShaderRead));
							EXPECT(Pass.WriteTexture(OutRT, ERHITextureState::ColorAttachment));
							return [ArrTex, OutRT, ArrSamplePso](const FRDGPassContext& Ctx)
							{
								FRHIRenderingColorAttachment Att{};
								Att.Texture    = Ctx.GetRHITexture(OutRT);
								Att.LoadOp     = ERHILoadOp::Clear;
								Att.StoreOp    = ERHIStoreOp::Store;
								FRHIRenderingInfo Info{};
								Info.RenderArea       = { W, H };
								Info.ColorAttachments = std::span(&Att, 1);
								Ctx.CommandList.BeginRendering(Info);
								Ctx.CommandList.BindPipeline(ArrSamplePso);
								Ctx.CommandList.BindSampledTexture(0, Ctx.GetRHITexture(ArrTex),
									ERHISamplerType::NearestClamp);
								const float Pc[4] = { 2.0f, 1.0f, 0.0f, 0.0f };
								Ctx.CommandList.PushConstants(0, std::as_bytes(std::span(&Pc, 1)));
								Ctx.CommandList.Draw(3);
								Ctx.CommandList.EndRendering();
							};
						}));
					ExecuteAndWait(Graph);
				}
				EXPECT(RDG->ReadbackRenderTarget("Canvas2D", RenderSlotArr, OutW, OutH, Pixels));
				EXPECT(std::to_integer<std::uint8_t>(Pixels[0]) < 10
					&& std::to_integer<std::uint8_t>(Pixels[1]) > 240
					&& std::to_integer<std::uint8_t>(Pixels[2]) > 240);

				// (iii) DepthReadOnly + Stencil (D24_UNorm_S8_UInt): clear depth=0.5 & stencil=7, then
				//       draw with stencil Equal(7) + DepthReadOnly while sampling the depth buffer in fragment shader
				FRHITextureDesc DsDesc{};
				DsDesc.Width  = W;
				DsDesc.Height = H;
				DsDesc.Format = ERHIFormat::D24_UNorm_S8_UInt;
				DsDesc.Usage  = ERHITextureUsage::DepthStencilAttachment | ERHITextureUsage::Sampled;

				FRHIGraphicsPipelineDesc DepthReadPsoDesc{};
				DepthReadPsoDesc.VertexShader               = FRHIShaderBytecode::FromSpirV(FullscreenVertSpv);
				DepthReadPsoDesc.FragmentShader             = FRHIShaderBytecode::FromSpirV(DepthReadFragSpv);
				DepthReadPsoDesc.Targets = {1, {ERHIFormat::R8G8B8A8_UNorm}, ERHIFormat::D24_UNorm_S8_UInt};
				DepthReadPsoDesc.Layout.SampledTextureBindingCount = 1;
				DepthReadPsoDesc.bDepthTest                 = true;
				DepthReadPsoDesc.bDepthWrite                = false;
				DepthReadPsoDesc.DepthCompareOp             = ERHICompareOp::Always;
				DepthReadPsoDesc.bStencilTest               = true;
				DepthReadPsoDesc.StencilFront.CompareOp     = ERHICompareOp::Equal;
				DepthReadPsoDesc.StencilBack.CompareOp      = ERHICompareOp::Equal;
				DepthReadPsoDesc.CullMode                   = ERHICullMode::None;
				DepthReadPsoDesc.DebugName                  = "DepthReadStencilPSO";
				FRHIPipelineHandle DepthReadPso             = RDG->GetOrCreateGraphicsPipeline(DepthReadPsoDesc);
				EXPECT(DepthReadPso.IsValid());

				(void)TaskSystem().Advance(FrameIndex++);
				std::size_t RenderSlotDs = 0;
				{
					FRDGBuilder Graph(*RDG);
					EXPECT(Graph);
					RenderSlotDs = Graph.GetSlot();
					FRDGTextureHandle DsTex = Graph.CreateTransientTexture(DsDesc);
					FRDGTextureHandle OutRT = Graph.ImportRenderTarget("Canvas2D");
					EXPECT(Graph.AddPass("DS.Seed",
						[DsTex](IRDGPassBuilder& Pass) -> FRDGExecuteFn
						{
							EXPECT(Pass.WriteTexture(DsTex, ERHITextureState::DepthStencilAttachment));
							return [DsTex](const FRDGPassContext& Ctx)
							{
								FRHIRenderingDepthAttachment DAtt{};
								DAtt.Texture        = Ctx.GetRHITexture(DsTex);
								DAtt.LoadOp         = ERHILoadOp::Clear;
								DAtt.StoreOp        = ERHIStoreOp::Store;
								DAtt.ClearDepth     = 0.5f;
								DAtt.StencilLoadOp  = ERHILoadOp::Clear;
								DAtt.StencilStoreOp = ERHIStoreOp::Store;
								DAtt.ClearStencil   = 7u;
								FRHIRenderingInfo Info{};
								Info.RenderArea      = { W, H };
								Info.DepthAttachment = &DAtt;
								Ctx.CommandList.BeginRendering(Info);
								Ctx.CommandList.EndRendering();
							};
						}));
					EXPECT(Graph.AddPass("DS.ReadOnlyAndStencilTest",
						[DsTex, OutRT, DepthReadPso](IRDGPassBuilder& Pass) -> FRDGExecuteFn
						{
							EXPECT(Pass.ReadTexture(DsTex, ERHITextureState::DepthReadOnly));
							EXPECT(Pass.WriteTexture(OutRT, ERHITextureState::ColorAttachment));
							return [DsTex, OutRT, DepthReadPso](const FRDGPassContext& Ctx)
							{
								FRHIRenderingColorAttachment CAtt{};
								CAtt.Texture    = Ctx.GetRHITexture(OutRT);
								CAtt.LoadOp     = ERHILoadOp::Clear;
								CAtt.StoreOp    = ERHIStoreOp::Store;
								CAtt.ClearValue = { 0.0f, 0.0f, 0.0f, 1.0f };
								FRHIRenderingDepthAttachment DAtt{};
								DAtt.Texture        = Ctx.GetRHITexture(DsTex);
								DAtt.LoadOp         = ERHILoadOp::Load;
								DAtt.StoreOp        = ERHIStoreOp::DontCare;
								DAtt.StencilLoadOp  = ERHILoadOp::Load;
								DAtt.StencilStoreOp = ERHIStoreOp::DontCare;
								DAtt.bReadOnly      = true;
								FRHIRenderingInfo Info{};
								Info.RenderArea       = { W, H };
								Info.ColorAttachments = std::span(&CAtt, 1);
								Info.DepthAttachment  = &DAtt;
								Ctx.CommandList.BeginRendering(Info);
								Ctx.CommandList.BindPipeline(DepthReadPso);
								Ctx.CommandList.SetStencilReference(7u);
								Ctx.CommandList.BindSampledTexture(0, Ctx.GetRHITexture(DsTex),
									ERHISamplerType::NearestClamp);
								Ctx.CommandList.Draw(3);
								Ctx.CommandList.EndRendering();
							};
						}));
					ExecuteAndWait(Graph);
				}
				EXPECT(RDG->ReadbackRenderTarget("Canvas2D", RenderSlotDs, OutW, OutH, Pixels));
				const std::uint8_t DepthGray = std::to_integer<std::uint8_t>(Pixels[0]);
				if (!(DepthGray >= 115 && DepthGray <= 140))
				{
					std::fprintf(stderr, "DepthReadOnly diagnostic: DepthGray=%u (RGBA=%u,%u,%u,%u)\n",
						DepthGray,
						std::to_integer<std::uint8_t>(Pixels[0]),
						std::to_integer<std::uint8_t>(Pixels[1]),
						std::to_integer<std::uint8_t>(Pixels[2]),
						std::to_integer<std::uint8_t>(Pixels[3]));
				}
				EXPECT(DepthGray >= 115 && DepthGray <= 140); // 0.5 * 255 = 127

				// (iv) MSAA 4x + hardware Resolve + LineList + DepthClamp pipeline creation
				if ((RHI->GetCapabilities().SupportedSampleCountsMask & 4u) != 0u)
				{
					FRHITextureDesc MsaaDesc{};
					MsaaDesc.Width       = W;
					MsaaDesc.Height      = H;
					MsaaDesc.Format      = ERHIFormat::R8G8B8A8_UNorm;
					MsaaDesc.Usage       = ERHITextureUsage::ColorAttachment;
					MsaaDesc.SampleCount = ERHISampleCount::Count4;

					// Even a TransferSrc image must be resolved before a staging read.
					auto UnresolvedDesc = MsaaDesc;
					UnresolvedDesc.Usage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
					const auto Unresolved = RHI->CreateTexture(UnresolvedDesc);
					if (Unresolved.IsValid())
					{
						const auto Reads = RHI->GetCounters().Readbacks;
						EXPECT(!RHI->ReadbackTexture(Unresolved, OutW, OutH, Pixels, ERHITextureState::ColorAttachment));
						EXPECT(!OutW && !OutH && Pixels.empty() && RHI->GetCounters().Readbacks == Reads);
						RHI->DestroyTexture(Unresolved);
					}

					FRHIGraphicsPipelineDesc MsaaPsoDesc{};
					MsaaPsoDesc.VertexShader      = FRHIShaderBytecode::FromSpirV(FullscreenVertSpv);
					MsaaPsoDesc.FragmentShader    = FRHIShaderBytecode::FromSpirV(SolidFragSpv);
					MsaaPsoDesc.Targets = {1, {ERHIFormat::R8G8B8A8_UNorm}, ERHIFormat::Unknown};
					MsaaPsoDesc.Layout.PushConstantBytes = 16;
					MsaaPsoDesc.bDepthTest        = false;
					MsaaPsoDesc.bDepthWrite       = false;
					MsaaPsoDesc.CullMode          = ERHICullMode::None;
					MsaaPsoDesc.Targets.SampleCount       = ERHISampleCount::Count4;
					MsaaPsoDesc.bDepthClamp       = RHI->GetCapabilities().bDepthClamp;
					MsaaPsoDesc.DebugName         = "Msaa4xPSO";
					FRHIPipelineHandle MsaaPso    = RDG->GetOrCreateGraphicsPipeline(MsaaPsoDesc);
					EXPECT(MsaaPso.IsValid());

					FRHIGraphicsPipelineDesc LinePsoDesc = MsaaPsoDesc;
					LinePsoDesc.Targets.SampleCount              = ERHISampleCount::Count1;
					LinePsoDesc.Topology                 = ERHIPrimitiveTopology::LineList;
					LinePsoDesc.PolygonMode              = ERHIPolygonMode::Wireframe;
					LinePsoDesc.DebugName                = "LineWirePSO";
					EXPECT(RDG->GetOrCreateGraphicsPipeline(LinePsoDesc).IsValid());

					(void)TaskSystem().Advance(FrameIndex++);
					std::size_t RenderSlotMsaa = 0;
					{
						FRDGBuilder Graph(*RDG);
						EXPECT(Graph);
						RenderSlotMsaa = Graph.GetSlot();
						FRDGTextureHandle MsaaTex = Graph.CreateTransientTexture(MsaaDesc);
						FRDGTextureHandle OutRT   = Graph.ImportRenderTarget("Canvas2D");
						EXPECT(Graph.AddPass("MSAA4x.Resolve",
							[MsaaTex, OutRT, MsaaPso](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.WriteTexture(MsaaTex, ERHITextureState::ColorAttachment));
								EXPECT(Pass.WriteTexture(OutRT, ERHITextureState::ColorAttachment));
								return [MsaaTex, OutRT, MsaaPso](const FRDGPassContext& Ctx)
								{
									FRHIRenderingColorAttachment CAtt{};
									CAtt.Texture        = Ctx.GetRHITexture(MsaaTex);
									CAtt.ResolveTexture = Ctx.GetRHITexture(OutRT);
									CAtt.LoadOp         = ERHILoadOp::Clear;
									CAtt.StoreOp        = ERHIStoreOp::DontCare;
									CAtt.ClearValue     = { 0.0f, 0.0f, 0.0f, 1.0f };
									FRHIRenderingInfo Info{};
									Info.RenderArea       = { W, H };
									Info.ColorAttachments = std::span(&CAtt, 1);
									Ctx.CommandList.BeginRendering(Info);
									Ctx.CommandList.BindPipeline(MsaaPso);
									const float Yellow[4] = { 1.0f, 1.0f, 0.0f, 1.0f };
									Ctx.CommandList.PushConstants(0, std::as_bytes(std::span(&Yellow, 1)));
									Ctx.CommandList.Draw(3);
									Ctx.CommandList.EndRendering();
								};
							}));
						ExecuteAndWait(Graph);
					}
					EXPECT(RDG->ReadbackRenderTarget("Canvas2D", RenderSlotMsaa, OutW, OutH, Pixels));
					EXPECT(std::to_integer<std::uint8_t>(Pixels[0]) > 240
						&& std::to_integer<std::uint8_t>(Pixels[1]) > 240
						&& std::to_integer<std::uint8_t>(Pixels[2]) < 10);
				}
			}

			// ── 2h. Batch 2.5 Two-Phase RDG: Dead-pass culling, VMA intra-frame memory aliasing,
			//        >64 passes (80 passes), and RDG AsyncCompute cross-queue timeline synchronization
			{
				// (i) Dead-pass culling + VMA intra-frame aliasing:
				//     - 3 dead passes writing only to unconsumed transient textures -> MUST be culled
				//     - 4 sequential non-overlapping large transient textures (256x256) -> MUST alias into
				//       a heap strictly smaller than their unaliased sum
				FRHITextureDesc AliasDesc{};
				AliasDesc.Width  = 256;
				AliasDesc.Height = 256;
				AliasDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
				AliasDesc.Usage  = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled;

				std::atomic<int> DeadPassRan{ 0 };
				(void)TaskSystem().Advance(FrameIndex++);
				{
					FRDGBuilder Graph(*RDG);
					EXPECT(Graph);

					// Dead chain: 3 passes whose transient outputs never reach any external RT
					FRDGTextureHandle Dead0 = Graph.CreateTransientTexture(AliasDesc);
					FRDGTextureHandle Dead1 = Graph.CreateTransientTexture(AliasDesc);
					EXPECT(Graph.AddPass("DeadPass0",
						[Dead0, &DeadPassRan](IRDGPassBuilder& Pass) -> FRDGExecuteFn
						{
							EXPECT(Pass.WriteTexture(Dead0, ERHITextureState::ColorAttachment));
							return [&DeadPassRan](const FRDGPassContext&) { DeadPassRan.fetch_add(1); };
						}));
					EXPECT(Graph.AddPass("DeadPass1",
						[Dead0, Dead1, &DeadPassRan](IRDGPassBuilder& Pass) -> FRDGExecuteFn
						{
							EXPECT(Pass.ReadTexture(Dead0, ERHITextureState::ShaderRead));
							EXPECT(Pass.WriteTexture(Dead1, ERHITextureState::ColorAttachment));
							return [&DeadPassRan](const FRDGPassContext&) { DeadPassRan.fetch_add(1); };
						}));
					EXPECT(Graph.AddPass("DeadPass2",
						[Dead1, &DeadPassRan](IRDGPassBuilder& Pass) -> FRDGExecuteFn
						{
							EXPECT(Pass.WriteTexture(Dead1, ERHITextureState::ColorAttachment));
							return [&DeadPassRan](const FRDGPassContext&) { DeadPassRan.fetch_add(1); };
						}));

					// Live sequential chain A -> B -> C -> D -> OutRT: lifetimes [0,1], [1,2], [2,3], [3,4]
					// Non-overlapping pairs (A & C, B & D) MUST alias inside the VMA heap!
					FRDGTextureHandle ChainA = Graph.CreateTransientTexture(AliasDesc);
					FRDGTextureHandle ChainB = Graph.CreateTransientTexture(AliasDesc);
					FRDGTextureHandle ChainC = Graph.CreateTransientTexture(AliasDesc);
					FRDGTextureHandle ChainD = Graph.CreateTransientTexture(AliasDesc);
					FRDGTextureHandle OutRT  = Graph.ImportRenderTarget("Canvas2D");

					const auto AddClearAndSample = [&](const char* Name, FRDGTextureHandle InTex,
						FRDGTextureHandle DstTex, std::uint32_t DstW, std::uint32_t DstH)
					{
						EXPECT(Graph.AddPass(Name,
							[InTex, DstTex, DstW, DstH](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								if (InTex.IsValid())
								{
									EXPECT(Pass.ReadTexture(InTex, ERHITextureState::ShaderRead));
								}
								EXPECT(Pass.WriteTexture(DstTex, ERHITextureState::ColorAttachment));
								return [DstTex, DstW, DstH](const FRDGPassContext& Ctx)
								{
									FRHIRenderingColorAttachment Att{};
									Att.Texture    = Ctx.GetRHITexture(DstTex);
									Att.LoadOp     = ERHILoadOp::Clear;
									Att.StoreOp    = ERHIStoreOp::Store;
									Att.ClearValue = { 0.2f, 0.4f, 0.8f, 1.0f };
									FRHIRenderingInfo Info{};
									Info.RenderArea       = { DstW, DstH };
									Info.ColorAttachments = std::span(&Att, 1);
									Ctx.CommandList.BeginRendering(Info);
									Ctx.CommandList.EndRendering();
								};
							}));
					};
					AddClearAndSample("Alias.A", {}, ChainA, 256, 256);
					AddClearAndSample("Alias.B", ChainA, ChainB, 256, 256);
					AddClearAndSample("Alias.C", ChainB, ChainC, 256, 256);
					AddClearAndSample("Alias.D", ChainC, ChainD, 256, 256);
					AddClearAndSample("Alias.Out", ChainD, OutRT, W, H);

					ExecuteAndWait(Graph);
				}
				EXPECT(DeadPassRan.load() == 0);
				const FRDGCompileStats OptStats = RDG->GetLastCompileStats();
				EXPECT(OptStats.DeclaredPassCount == 8 && OptStats.CulledPassCount == 3
					&& OptStats.ExecutedPassCount == 5);
				EXPECT(OptStats.UnaliasedTransientBytes > 0
					&& OptStats.AliasedHeapBytes < OptStats.UnaliasedTransientBytes);

				// (ii) >64 passes dynamic DAG (80 passes in one frame, proving old 64-pass ceiling is gone)
				(void)TaskSystem().Advance(FrameIndex++);
				{
					FRDGBuilder Graph(*RDG);
					EXPECT(Graph);
					FRDGTextureHandle OutRT = Graph.ImportRenderTarget("Canvas2D");
					for (int p = 0; p < 80; ++p)
					{
						EXPECT(Graph.AddPass("HeavyPass",
							[OutRT](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.WriteTexture(OutRT, ERHITextureState::ColorAttachment));
								return [](const FRDGPassContext&) {};
							}));
					}
					ExecuteAndWait(Graph);
				}
				EXPECT(RDG->GetLastCompileStats().ExecutedPassCount == 80);

				// (iii) RDG AsyncCompute pass -> timeline-synced Graphics consumer pass -> pixel readback
				FRHIComputePipelineDesc AsyncCompDesc{};
				AsyncCompDesc.ComputeShader             = FRHIShaderBytecode::FromSpirV(ComputeWriteSpv);
				AsyncCompDesc.Layout.PushConstantBytes         = sizeof(std::uint32_t);
				AsyncCompDesc.Layout.StorageBufferBindingCount = 1;
				AsyncCompDesc.DebugName                 = "RDGAsyncCompPSO";
				FRHIComputePipelineHandle AsyncCompPso  = RDG->GetOrCreateComputePipeline(AsyncCompDesc);
				EXPECT(AsyncCompPso.IsValid());

				FRHIGraphicsPipelineDesc ConsumePsoDesc{};
				ConsumePsoDesc.VertexShader              = FRHIShaderBytecode::FromSpirV(FullscreenVertSpv);
				ConsumePsoDesc.FragmentShader            = FRHIShaderBytecode::FromSpirV(ComputeConsumerFragSpv);
				ConsumePsoDesc.Targets = {1, {ERHIFormat::R8G8B8A8_UNorm}, ERHIFormat::Unknown};
				ConsumePsoDesc.Layout.StorageBufferBindingCount = 1;
				ConsumePsoDesc.bDepthTest                = false;
				ConsumePsoDesc.bDepthWrite               = false;
				ConsumePsoDesc.CullMode                  = ERHICullMode::None;
				ConsumePsoDesc.DebugName                 = "RDGAsyncConsumePSO";
				FRHIPipelineHandle ConsumePso            = RDG->GetOrCreateGraphicsPipeline(ConsumePsoDesc);
				EXPECT(ConsumePso.IsValid());

				FRHIBufferDesc SharedBufDesc{};
				SharedBufDesc.SizeBytes = 64 * sizeof(std::uint32_t);
				SharedBufDesc.Usage     = ERHIBufferUsage::Storage;
				SharedBufDesc.Memory    = ERHIMemoryUsage::GpuOnly;

				(void)TaskSystem().Advance(FrameIndex++);
				std::size_t RenderSlotAsync = 0;
				{
					FRDGBuilder Graph(*RDG);
					EXPECT(Graph);
					RenderSlotAsync = Graph.GetSlot();
					FRDGBufferHandle  AsyncBuf = Graph.CreateTransientBuffer(SharedBufDesc);
					FRDGTextureHandle OutRT    = Graph.ImportRenderTarget("Canvas2D");

					// Values[10] = 10 * 3 + 170 = 200 -> red channel ~= 200
					EXPECT(Graph.AddPass("RDG.AsyncComputeProducer",
						[AsyncBuf, AsyncCompPso](IRDGPassBuilder& Pass) -> FRDGExecuteFn
						{
							EXPECT(Pass.WriteBuffer(AsyncBuf, ERHIBufferState::StorageReadWrite));
							return [AsyncBuf, AsyncCompPso](const FRDGPassContext& Ctx)
							{
								Ctx.CommandList.BindComputePipeline(AsyncCompPso);
								Ctx.CommandList.BindStorageBuffer(0, Ctx.GetRHIBuffer(AsyncBuf));
								const std::uint32_t Bias = 170u;
								Ctx.CommandList.PushConstants(0, std::as_bytes(std::span(&Bias, 1)));
								Ctx.CommandList.Dispatch(4, 1, 1);
							};
						},
						ERDGPassFlags::AsyncCompute));

					EXPECT(Graph.AddPass("RDG.GraphicsConsumer",
						[AsyncBuf, OutRT, ConsumePso](IRDGPassBuilder& Pass) -> FRDGExecuteFn
						{
							EXPECT(Pass.ReadBuffer(AsyncBuf, ERHIBufferState::ShaderRead));
							EXPECT(Pass.WriteTexture(OutRT, ERHITextureState::ColorAttachment));
							return [AsyncBuf, OutRT, ConsumePso](const FRDGPassContext& Ctx)
							{
								FRHIRenderingColorAttachment CAtt{};
								CAtt.Texture    = Ctx.GetRHITexture(OutRT);
								CAtt.LoadOp     = ERHILoadOp::Clear;
								CAtt.StoreOp    = ERHIStoreOp::Store;
								FRHIRenderingInfo Info{};
								Info.RenderArea       = { W, H };
								Info.ColorAttachments = std::span(&CAtt, 1);
								Ctx.CommandList.BeginRendering(Info);
								Ctx.CommandList.BindPipeline(ConsumePso);
								Ctx.CommandList.BindStorageBuffer(0, Ctx.GetRHIBuffer(AsyncBuf));
								Ctx.CommandList.Draw(3);
								Ctx.CommandList.EndRendering();
							};
						}));

					ExecuteAndWait(Graph);
				}
				const FRDGCompileStats AsyncStats = RDG->GetLastCompileStats();
				if (RHI->GetCapabilities().bSupportsAsyncComputeBatches)
				{
					EXPECT(AsyncStats.AsyncComputePassCount == 1 && AsyncStats.SubmitBatchCount == 2);
				}

				std::uint32_t          OutW = 0, OutH = 0;
				std::vector<std::byte> Pixels;
				EXPECT(RDG->ReadbackRenderTarget("Canvas2D", RenderSlotAsync, OutW, OutH, Pixels));
				const std::uint8_t AsyncRed = std::to_integer<std::uint8_t>(Pixels[0]);
				EXPECT(AsyncRed >= 195 && AsyncRed <= 205); // 200
			}

			// ── 2i. Review checklist regression coverage ────────────────────────────────────
			//     (1) Dead-pass culling MUST NOT be defeated by WAR edges (dead pass reading a live
			//         resource that is subsequently overwritten by a live pass stays culled);
			//     (2) Recording consumes a frozen packet after its producer has reused the source storage;
			//     (3) Multi-frame pipelined AsyncCompute + Graphics without per-frame Wait exercises
			//         per-slot async pools, cross-queue >4 batch waits, `ActiveSlot`-free GPU timing
			//         readback & exact timing pass-name alignment (no AsyncCompute name shift);
			//     (4) Same-state consecutive `ColorAttachment` writes (LoadOp::Clear -> LoadOp::Load)
			//         emit proper WAW/RAW barriers;
			//     (5) `ImportRenderTarget(Name, InitialState)` preserves previous frame contents;
			//     (6) Concurrent parallel worker PSO cache lookup/creation + SPIR-V collision guard;
			//     (7) Aliasing heap actual memory type mask validation + out-of-range slot returns invalid.
			{
				// (1) WAR-edge culling precision
				{
					FRHITextureDesc TexDesc{};
					TexDesc.Width  = 32;
					TexDesc.Height = 32;
					TexDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
					TexDesc.Usage  = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled;

					std::atomic<int> WarDeadRan{ 0 };
					(void)TaskSystem().Advance(FrameIndex++);
					{
						FRDGBuilder Graph(*RDG);
						EXPECT(Graph);
						FRDGTextureHandle SharedLive = Graph.CreateTransientTexture(TexDesc);
						FRDGTextureHandle DeadOut    = Graph.CreateTransientTexture(TexDesc);
						FRDGTextureHandle OutRT      = Graph.ImportRenderTarget("Canvas2D");

						// Pass 0 writes SharedLive
						EXPECT(Graph.AddPass("War.LiveWrite0",
							[SharedLive](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.WriteTexture(SharedLive, ERHITextureState::ColorAttachment));
								return [](const FRDGPassContext&) {};
							}));
						// Pass 1 (DEAD): reads SharedLive and writes only DeadOut
						EXPECT(Graph.AddPass("War.DeadReader",
							[SharedLive, DeadOut, &WarDeadRan](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.ReadTexture(SharedLive, ERHITextureState::ShaderRead));
								EXPECT(Pass.WriteTexture(DeadOut, ERHITextureState::ColorAttachment));
								return [&WarDeadRan](const FRDGPassContext&) { WarDeadRan.fetch_add(1); };
							}));
						// Pass 2 (LIVE): overwrites SharedLive (creating a WAR edge from Pass 2 -> Pass 1
						// if WAR were mistakenly included in culling!) and writes OutRT
						EXPECT(Graph.AddPass("War.LiveOverwrite",
							[SharedLive, OutRT](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.WriteTexture(SharedLive, ERHITextureState::ColorAttachment));
								EXPECT(Pass.WriteTexture(OutRT, ERHITextureState::ColorAttachment));
								return [](const FRDGPassContext&) {};
							}));

						ExecuteAndWait(Graph);
					}
					EXPECT(WarDeadRan.load() == 0);
					const FRDGCompileStats WarStats = RDG->GetLastCompileStats();
					EXPECT(WarStats.DeclaredPassCount == 3 && WarStats.CulledPassCount == 1
						&& WarStats.ExecutedPassCount == 2);
				}

				// (2) Freeze a parallel extraction, reuse its storage, then record from the snapshot.
				{
					using FPacket = std::array<std::uint32_t, 32>;
					FPacket Source{};
					(void)TaskSystem().Advance(FrameIndex++);
					const auto Producer = TaskSystem().ParallelFor("Test.Extract", Source.size(), 4,
						[&Source](FTaskBuilder& B)
						{
							const auto Out = B.WriteSpan(Source);
							return [Out](std::size_t Begin, std::size_t End)
							{
								for (auto I = Begin; I < End; ++I)
									Out[I] = 0xCAFE0000u + static_cast<std::uint32_t>(I);
							};
						});
					EXPECT(Producer.IsValid());
					TaskSystem().Wait(Producer);

					FRHIBufferDesc Desc{};
					Desc.SizeBytes = sizeof(FPacket);
					Desc.Usage = ERHIBufferUsage::TransferDst | ERHIBufferUsage::TransferSrc;
					struct FOutput
					{
						IRHI& Device;
						FRHIBufferHandle Buffer;
						~FOutput() { if (Buffer.IsValid()) Device.DestroyResources({}, { &Buffer, 1 }); }
					} Output{ *RHI, RHI->CreateBuffer(Desc) };
					EXPECT(Output.Buffer.IsValid());
					FRDGBuilder Graph(*RDG);
					EXPECT(Graph);
					const auto Dst = Graph.ImportExternalBuffer("Frozen", Output.Buffer, Desc, ERHIBufferState::Undefined);
					const auto Dead = Graph.CreateTransientBuffer(Desc);
					const auto* Packet = Graph.AllocObject<FPacket>(Source);
					EXPECT(Packet && Packet != &Source);
					EXPECT(Graph.AddPass("Frozen.Dead", [Dead](IRDGPassBuilder& Pass) -> FRDGExecuteFn
					{
						EXPECT(Pass.WriteBuffer(Dead, ERHIBufferState::TransferDst));
						return [](const FRDGPassContext&) { throw std::runtime_error("culled pass recorded"); };
					}));
					for (std::size_t I = 0; I < Packet->size(); ++I)
					{
						EXPECT(Graph.AddPass("Frozen.Read", [Dst, Packet, I](IRDGPassBuilder& Pass) -> FRDGExecuteFn
						{
							EXPECT(Pass.WriteBuffer(Dst, ERHIBufferState::TransferDst));
							return [Dst, Packet, I](const FRDGPassContext& Ctx)
							{
								Ctx.CommandList.FillBuffer(Ctx.GetRHIBuffer(Dst), I * sizeof(std::uint32_t),
									sizeof(std::uint32_t), (*Packet)[I]);
							};
						}));
					}

					// Only the graph owns the immutable packet when the simulation moves on.
					Source.fill(0xDEADBEEFu);
					(void)TaskSystem().Advance(FrameIndex++);
					ExecuteAndWait(Graph);
					EXPECT(RDG->WaitForSubmissions());
					const auto Stats = RDG->GetLastCompileStats();
					EXPECT(Stats.CulledPassCount == 1 && Stats.ExecutedPassCount == Source.size());
					FPacket Readback{};
					EXPECT(RHI->ReadbackBuffer(Output.Buffer, std::as_writable_bytes(std::span(Readback))));
					for (std::size_t I = 0; I < Readback.size(); ++I)
						EXPECT(Readback[I] == 0xCAFE0000u + static_cast<std::uint32_t>(I));
				}

				// (3) Multi-frame pipelined AsyncCompute + Graphics + >4 cross-queue waits + GPU timing alignment
				{
					FRHIComputePipelineDesc AsyncCompDesc{};
					AsyncCompDesc.ComputeShader             = FRHIShaderBytecode::FromSpirV(ComputeWriteSpv);
					AsyncCompDesc.Layout.PushConstantBytes         = sizeof(std::uint32_t);
					AsyncCompDesc.Layout.StorageBufferBindingCount = 1;
					AsyncCompDesc.DebugName                 = "PipelinedAsyncPSO";
					const FRHIComputePipelineHandle AsyncPso = RDG->GetOrCreateComputePipeline(AsyncCompDesc);
					EXPECT(AsyncPso.IsValid());

					FRHIGraphicsPipelineDesc ConsumeDesc{};
					ConsumeDesc.VertexShader              = FRHIShaderBytecode::FromSpirV(FullscreenVertSpv);
					ConsumeDesc.FragmentShader            = FRHIShaderBytecode::FromSpirV(ComputeConsumerFragSpv);
					ConsumeDesc.Targets = {1, {ERHIFormat::R8G8B8A8_UNorm}, ERHIFormat::Unknown};
					ConsumeDesc.Layout.StorageBufferBindingCount = 1;
					ConsumeDesc.bDepthTest                = false;
					ConsumeDesc.bDepthWrite               = false;
					ConsumeDesc.CullMode                  = ERHICullMode::None;
					ConsumeDesc.DebugName                 = "PipelinedConsumePSO";
					const FRHIPipelineHandle ConsumePso   = RDG->GetOrCreateGraphicsPipeline(ConsumeDesc);
					EXPECT(ConsumePso.IsValid());

					FRHIBufferDesc BufDesc{};
					BufDesc.SizeBytes = 64 * sizeof(std::uint32_t);
					BufDesc.Usage     = ERHIBufferUsage::Storage;
					BufDesc.Memory    = ERHIMemoryUsage::GpuOnly;

					// Submit 6 back-to-back pipelined frames (NO per-frame Wait!) exercising Slot 0/1
					// concurrency, per-slot async command pools, 5 cross-queue async->graphics waits,
					// and `RDG.ReadGpuTimings` reading strictly its own slot without `ActiveSlot` races.
					std::array<FRDGExecution, 6> Executions{};
					for (auto& Execution : Executions)
					{
						(void)TaskSystem().Advance(FrameIndex++);
						FRDGBuilder Graph(*RDG);
						EXPECT(Graph);

						std::array<FRDGBufferHandle, 5> AsyncBufs{};
						for (int k = 0; k < 5; ++k)
						{
							AsyncBufs[k] = Graph.CreateTransientBuffer(BufDesc);
							const FRDGBufferHandle B = AsyncBufs[k];
							const std::uint32_t Bias = static_cast<std::uint32_t>(100 + k * 10);
							EXPECT(Graph.AddPass("Pipelined.AsyncProd",
								[B, AsyncPso, Bias](IRDGPassBuilder& Pass) -> FRDGExecuteFn
								{
									EXPECT(Pass.WriteBuffer(B, ERHIBufferState::StorageReadWrite));
									return [B, AsyncPso, Bias](const FRDGPassContext& Ctx)
									{
										Ctx.CommandList.BindComputePipeline(AsyncPso);
										Ctx.CommandList.BindStorageBuffer(0, Ctx.GetRHIBuffer(B));
										Ctx.CommandList.PushConstants(0, std::as_bytes(std::span(&Bias, 1)));
										Ctx.CommandList.Dispatch(4, 1, 1);
									};
								},
								ERDGPassFlags::AsyncCompute));
						}

						FRDGTextureHandle OutRT = Graph.ImportRenderTarget("Canvas2D");
						EXPECT(Graph.AddPass("Pipelined.GfxConsume",
							[AsyncBufs, OutRT, ConsumePso](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								for (const FRDGBufferHandle B : AsyncBufs)
								{
									EXPECT(Pass.ReadBuffer(B, ERHIBufferState::ShaderRead));
								}
								EXPECT(Pass.WriteTexture(OutRT, ERHITextureState::ColorAttachment));
								return [B = AsyncBufs[4], OutRT, ConsumePso](const FRDGPassContext& Ctx)
								{
									FRHIRenderingColorAttachment Att{};
									Att.Texture = Ctx.GetRHITexture(OutRT);
									Att.LoadOp  = ERHILoadOp::Clear;
									Att.StoreOp = ERHIStoreOp::Store;
									FRHIRenderingInfo Info{};
									Info.RenderArea       = { W, H };
									Info.ColorAttachments = std::span(&Att, 1);
									Ctx.CommandList.BeginRendering(Info);
									Ctx.CommandList.BindPipeline(ConsumePso);
									Ctx.CommandList.BindStorageBuffer(0, Ctx.GetRHIBuffer(B));
									Ctx.CommandList.Draw(3);
									Ctx.CommandList.EndRendering();
								};
							}));
						Execution = ExecuteGraph(Graph);
					}
					for (const auto& Execution : Executions) TaskSystem().Wait(Execution.Task);
					EXPECT(RDG->WaitForSubmissions());

					// Verify GPU timings never report an AsyncCompute pass name (1:1 aligned to Graphics passes).
					std::vector<FRDGPassGpuTiming> Timings;
					if (RDG->GetLastGraphGpuTimings(Timings))
					{
						for (const FRDGPassGpuTiming& T : Timings)
						{
							EXPECT(T.PassName == "Pipelined.GfxConsume");
						}
					}
				}

				// (4) Same-state consecutive ColorAttachment writes + (5) ImportRenderTarget history preservation
				{
					FRHITextureDesc HistDesc{};
					HistDesc.Width  = 32;
					HistDesc.Height = 32;
					HistDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
					HistDesc.Usage  = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
					EXPECT(RDG->CreateOrResizeRenderTarget("HistoryRT", HistDesc));

					// Frame A on Slot S: Pass 1 clears HistoryRT to red (1,0,0); Pass 2 loads HistoryRT
					// and draws nothing on top -> verifies same-state ColorAttachment barrier.
					(void)TaskSystem().Advance(FrameIndex++);
					std::size_t HistSlot = 0;
					{
						FRDGBuilder Graph(*RDG);
						EXPECT(Graph);
						HistSlot = Graph.GetSlot();
						FRDGTextureHandle Hist = Graph.ImportRenderTarget("HistoryRT", ERHITextureState::Undefined);
						EXPECT(Graph.AddPass("Hist.ClearRed",
							[Hist](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.WriteTexture(Hist, ERHITextureState::ColorAttachment));
								return [Hist](const FRDGPassContext& Ctx)
								{
									FRHIRenderingColorAttachment Att{};
									Att.Texture    = Ctx.GetRHITexture(Hist);
									Att.LoadOp     = ERHILoadOp::Clear;
									Att.StoreOp    = ERHIStoreOp::Store;
									Att.ClearValue = { 0.85f, 0.15f, 0.10f, 1.0f };
									FRHIRenderingInfo Info{};
									Info.RenderArea       = { 32, 32 };
									Info.ColorAttachments = std::span(&Att, 1);
									Ctx.CommandList.BeginRendering(Info);
									Ctx.CommandList.EndRendering();
								};
							}));
						EXPECT(Graph.AddPass("Hist.LoadPreserve",
							[Hist](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.WriteTexture(Hist, ERHITextureState::ColorAttachment));
								return [Hist](const FRDGPassContext& Ctx)
								{
									FRHIRenderingColorAttachment Att{};
									Att.Texture = Ctx.GetRHITexture(Hist);
									Att.LoadOp  = ERHILoadOp::Load;
									Att.StoreOp = ERHIStoreOp::Store;
									FRHIRenderingInfo Info{};
									Info.RenderArea       = { 32, 32 };
									Info.ColorAttachments = std::span(&Att, 1);
									Ctx.CommandList.BeginRendering(Info);
									Ctx.CommandList.EndRendering();
								};
							}));
						ExecuteAndWait(Graph);
					}

					// Advance one dummy frame on the OTHER slot so the next frame wraps back to `HistSlot`.
					(void)TaskSystem().Advance(FrameIndex++);
					{
						FRDGBuilder Graph(*RDG);
						EXPECT(Graph);
						ExecuteAndWait(Graph);
					}

					// Frame B back on `HistSlot`: import HistoryRT with `InitialState = ColorAttachment`
					// and LoadOp::Load -> previous frame's red pixels MUST survive intact!
					(void)TaskSystem().Advance(FrameIndex++);
					{
						FRDGBuilder Graph(*RDG);
						EXPECT(Graph);
						EXPECT(Graph.GetSlot() == HistSlot);
						FRDGTextureHandle Hist = Graph.ImportRenderTarget(
							"HistoryRT", ERHITextureState::ColorAttachment);
						EXPECT(Graph.AddPass("Hist.CrossFrameLoad",
							[Hist](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.WriteTexture(Hist, ERHITextureState::ColorAttachment));
								return [Hist](const FRDGPassContext& Ctx)
								{
									FRHIRenderingColorAttachment Att{};
									Att.Texture = Ctx.GetRHITexture(Hist);
									Att.LoadOp  = ERHILoadOp::Load;
									Att.StoreOp = ERHIStoreOp::Store;
									FRHIRenderingInfo Info{};
									Info.RenderArea       = { 32, 32 };
									Info.ColorAttachments = std::span(&Att, 1);
									Ctx.CommandList.BeginRendering(Info);
									Ctx.CommandList.EndRendering();
								};
							}));
						ExecuteAndWait(Graph);
					}

					std::uint32_t          HW = 0, HH = 0;
					std::vector<std::byte> HistPixels;
					EXPECT(RDG->ReadbackRenderTarget("HistoryRT", HistSlot, HW, HH, HistPixels));
					EXPECT(HW == 32 && HH == 32);
					EXPECT(std::to_integer<std::uint8_t>(HistPixels[0]) > 200);
					EXPECT(std::to_integer<std::uint8_t>(HistPixels[1]) < 55);
					EXPECT(RDG->DestroyRenderTarget("HistoryRT"));
				}

				// (6) Parallel worker PSO cache thread-safety + (7) Out-of-range RT slot check
				{
					std::uint32_t InvalidW = 1, InvalidH = 1;
					std::vector<std::byte> InvalidPixels(1);
					EXPECT(!RDG->ReadbackRenderTarget("Canvas2D", KFramesInFlight + 3, InvalidW, InvalidH, InvalidPixels));
					EXPECT(!InvalidW && !InvalidH && InvalidPixels.empty());

					(void)TaskSystem().Advance(FrameIndex++);
					std::array<std::atomic<std::uint32_t>, 8> RecordedIds{};
					{
						FRDGBuilder Graph(*RDG);
						EXPECT(Graph);
						FRDGTextureHandle OutRT = Graph.ImportRenderTarget("Canvas2D");
						for (std::size_t i = 0; i < 8; ++i)
						{
							EXPECT(Graph.AddPass("Par.PsoLookup",
								[OutRT, &RDG, &FullscreenVertSpv, &SpriteFragSpv, &RecordedIds, i](
									IRDGPassBuilder& Pass) -> FRDGExecuteFn
								{
									EXPECT(Pass.WriteTexture(OutRT, ERHITextureState::ColorAttachment));
									return [&RDG, &FullscreenVertSpv, &SpriteFragSpv, &RecordedIds, i](
										const FRDGPassContext&)
									{
										FRHIGraphicsPipelineDesc PsoDesc{};
										PsoDesc.VertexShader               = FRHIShaderBytecode::FromSpirV(FullscreenVertSpv);
										PsoDesc.FragmentShader             = FRHIShaderBytecode::FromSpirV(SpriteFragSpv);
										PsoDesc.Targets = {1, {ERHIFormat::R8G8B8A8_UNorm}, ERHIFormat::Unknown};
										PsoDesc.Layout.PushConstantBytes          = 16;
										PsoDesc.Layout.SampledTextureBindingCount = 1;
										PsoDesc.bDepthTest                 = false;
										PsoDesc.bDepthWrite                = false;
										PsoDesc.CullMode                   = ERHICullMode::None;
										PsoDesc.DebugName                  = "ParallelCachedPSO";
										const FRHIPipelineHandle H = RDG->GetOrCreateGraphicsPipeline(PsoDesc);
										RecordedIds[i].store(H.IsValid() ? H.Index + 1u : 0u,
											std::memory_order_release);
									};
								}));
						}
						ExecuteAndWait(Graph);
					}
					const std::uint32_t FirstId = RecordedIds[0].load();
					EXPECT(FirstId != 0u);
					for (std::size_t i = 1; i < 8; ++i)
					{
						EXPECT(RecordedIds[i].load() == FirstId);
					}
				}
			}

			EXPECT(RHI->GetCounters().ValidationErrors == 0);

			CheckGraphObjects(*RDG, TaskSystem());
			// An outstanding declaration is cancelled by service shutdown, even
			// when the caller still owns its closed builder.
			{
				const auto Probe = std::make_shared<FObjectProbe>();
				FRDGBuilder Pending(*RDG);
				EXPECT(Pending.AllocObject<FGraphInput>(Probe, std::make_unique<const unsigned>(1u)));
				RDG->Shutdown();
				EXPECT(!Pending && !Pending.AllocObject<FGraphInput>(Probe, std::make_unique<const unsigned>(2u)));
				EXPECT(Probe->Released(1));
			}
			EXPECT(RHI->GetCounters().ValidationErrors == 0);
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
				EXPECT(RHI->IsInitialized() && RHI->HasPresentationSurface());
				EXPECT(RHI->GetSwapchainExtent().Width > 0 && RHI->GetSwapchainExtent().Height > 0);

				// Measure actual owner-thread round trips, without acquire, submit, GPU work or vsync.
				{
					const auto Extent = RHI->GetSwapchainExtent();
					std::array<double, 64> Samples{};
					for (auto& Microseconds : Samples)
					{
						const auto Start = std::chrono::steady_clock::now();
						EXPECT(RHI->Resize(Extent.Width, Extent.Height));
						Microseconds = std::chrono::duration<double, std::micro>(
							std::chrono::steady_clock::now() - Start).count();
					}
					std::sort(Samples.begin(), Samples.end());
					std::printf("RHI window unchanged resize us n=64 p50=%.2f p95=%.2f max=%.2f\n",
						Samples[31], Samples[60], Samples.back());
				}
				// An invalid blit must fail before acquiring a native image. Retrying the slot
				// must still work and a rejected request must not poison a healthy device.
				EXPECT(!RHI->AcquireSwapchainTexture(0).IsValid());
				EXPECT(RHI->BeginFrameSlot(0));
				FRHITextureDesc BadPresent{};
				BadPresent.Width = BadPresent.Height = 16;
				BadPresent.Format = ERHIFormat::R8G8B8A8_UNorm;
				BadPresent.Usage = ERHITextureUsage::ColorAttachment;
				const auto InvalidSource = RHI->CreateTexture(BadPresent);
				EXPECT(InvalidSource.IsValid());
				auto* RetryList = RHI->AcquireCommandList(0, 0);
				EXPECT(RetryList);
				RetryList->Begin();
				const auto RetryListResult = RetryList->End();
				const auto RetryHandle = RetryListResult.Handle;
				std::array<FRHISubmitBatch, 2> Output{};
				Output[0].CommandLists = { &RetryHandle, 1 };
				Output[0].Present = { ERHIPresentMode::Blit, InvalidSource };
				const auto BeforeRetry = RHI->GetCurrentFrameEpoch();
				EXPECT(!RHI->SubmitBatches(0, Output)); // A graphics batch follows the output.
				const auto One = std::span{ Output }.first(1);
				const auto BadBlit = RHI->SubmitBatches(0, One); // Missing TransferSrc.
				EXPECT(BadBlit.Status == ERHISubmitStatus::Rejected && !BadBlit.Frame.IsValid());
				EXPECT(RetryList->GetRecordingResult().Executable && RHI->GetCurrentFrameEpoch() == BeforeRetry);
				EXPECT(BadBlit.Presentation == ERHIPresentationResult::Failed);
				EXPECT(RHI->GetDeviceFault() == ERHIDeviceFault::None);
				Output[0].Present = { ERHIPresentMode::Direct, InvalidSource };
				EXPECT(!RHI->SubmitBatches(0, One));
				Output[0].Present = { ERHIPresentMode::None, InvalidSource };
				EXPECT(!RHI->SubmitBatches(0, One));
				Output[0].Present = {};
				const auto Retried = RHI->SubmitBatches(0, One);
				EXPECT(Retried && Retried.Presentation == ERHIPresentationResult::NotRequested);
				EXPECT(Retried.Frame.IsValid() && Retried.Frame.Epoch == BeforeRetry + 1);
				EXPECT(RHI->GetCurrentFrameEpoch() == BeforeRetry + 1);

				// Acquisition alone never requests output. Discard consumes the
				// semaphore on a tracked submission, without presenting garbage.
				for (int Attempt = 0; Attempt < 4; ++Attempt)
				{
					EXPECT(RHI->BeginFrameSlot(0));
					const auto Swap = RHI->AcquireSwapchainTexture(0);
					EXPECT(Swap.IsValid());
					EXPECT(!RHI->SubmitBatches(0, {}));
					FRHISubmitBatch NoDraw{};
					NoDraw.Present = { ERHIPresentMode::Direct, Swap };
					const auto EmptyDirect = RHI->SubmitBatches(0, { &NoDraw, 1 });
					RHI->ReleaseSwapchainTexture(0);
					EXPECT(!EmptyDirect && EmptyDirect.Presentation == ERHIPresentationResult::Failed);
					EXPECT(!RHI->SubmitBatches(0, {}));
					EXPECT(!RHI->AcquireCommandList(0, 0));
				}
				// Identical dimensions do not mean the old image can be acquired again.
				// Alternate single-slot reuse and cross-slot reuse well beyond the image count.
				const auto CancelExtent = RHI->GetSwapchainExtent();
				const auto CancelStart = std::chrono::steady_clock::now();
				constexpr std::size_t KCancelledFrames = 32;
				for (std::size_t Attempt = 0; Attempt < KCancelledFrames; ++Attempt)
				{
					const auto Slot = Attempt < KCancelledFrames / 2 ? 0 : Attempt % KFramesInFlight;
					EXPECT(RHI->BeginFrameSlot(Slot));
					const auto Swap = RHI->AcquireSwapchainTexture(Slot);
					if (!Swap.IsValid())
					{
						std::fprintf(stderr, "RHI discard + same-size resize lost acquisition at %zu\n", Attempt);
					}
					EXPECT(Swap.IsValid());
					EXPECT(RHI->AcquireSwapchainTexture(Slot) == Swap);
					RHI->ReleaseSwapchainTexture(Slot);
					EXPECT(RHI->Resize(CancelExtent.Width, CancelExtent.Height));
					EXPECT(RHI->GetSwapchainExtent() == CancelExtent);
					EXPECT(RHI->IsFrameEpochComplete(Retried.Frame));
					EXPECT(RHI->GetDeviceFault() == ERHIDeviceFault::None);
				}
				std::printf("RHI discarded plus same-size resize frames=%zu elapsed_ms=%.3f\n",
					KCancelledFrames, std::chrono::duration<double, std::milli>(
						std::chrono::steady_clock::now() - CancelStart).count());
				EXPECT(RHI->GetCounters().ValidationErrors == 0);
				EXPECT(!RHI->Initialize({}));
				EXPECT(RHI->IsInitialized() && RHI->HasPresentationSurface());
				RHI->DestroyTexture(InvalidSource);

				EXPECT(RDG->Initialize(WorkerPool()));

				FRHITextureDesc PresentRT{};
				PresentRT.Width  = RHI->GetSwapchainExtent().Width;
				PresentRT.Height = RHI->GetSwapchainExtent().Height;
				PresentRT.Format = ERHIFormat::R8G8B8A8_UNorm;
				PresentRT.Usage  = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
				EXPECT(RDG->CreateOrResizeRenderTarget("SwapSrc", PresentRT));

				// Declaring the same logical slots repeatedly must not admit them or acquire an image.
				{
					const auto LiveTextures = [&]
					{
						FRHIResourceInspectStats Stats{};
						RHI->GetResourceInspectStats(Stats);
						return Stats.LiveTextureCount;
					};
					const auto Baseline = LiveTextures();
					const auto Epoch = RHI->GetCurrentFrameEpoch();
					std::array<FRDGBuilder, KFramesInFlight + 1> Drafts{};
					for (auto& Draft : Drafts)
					{
						Draft = FRDGBuilder(*RDG);
						EXPECT(Draft);
						const auto Swap = Draft.ImportSwapchainTexture();
						EXPECT(Swap.IsValid() && Draft.ImportSwapchainTexture() == Swap);
						EXPECT(Draft.GetTextureExtent(Swap) == Draft.GetSwapchainExtent());
						EXPECT(Draft.GetTextureFormat(Swap) == Draft.GetSwapchainFormat());
						EXPECT(LiveTextures() == Baseline);
					}
					EXPECT(Drafts.front().GetSlot() == Drafts.back().GetSlot());
					for (auto& Draft : Drafts) Draft.Abort();
					EXPECT(LiveTextures() == Baseline && RHI->GetCurrentFrameEpoch() == Epoch);
					for (std::size_t Slot = 0; Slot < KFramesInFlight; ++Slot)
					{
						EXPECT(!RHI->AcquireSwapchainTexture(Slot).IsValid());
					}

					(void)TaskSystem().Advance(FrameIndex++);
					FRDGBuilder Unused(*RDG);
					const auto Slot = Unused.GetSlot();
					EXPECT(Unused && Unused.ImportSwapchainTexture().IsValid());
					const auto UnusedExecution = Unused.Execute(TaskSystem());
					EXPECT(!UnusedExecution && UnusedExecution.GetSubmitResult().Status == ERHISubmitStatus::NotSubmitted);
					EXPECT(!RHI->AcquireSwapchainTexture(Slot).IsValid());
					EXPECT(LiveTextures() == Baseline && RHI->GetCurrentFrameEpoch() == Epoch);

					// The physical image is unavailable at declaration. Exercise conflicting
					// aliases with a persistent image while a logical direct target exists.
					FRDGBuilder Conflict(*RDG);
					EXPECT(Conflict && Conflict.ImportSwapchainTexture().IsValid());
					const auto Physical = RHI->CreateTexture(PresentRT);
					EXPECT(Physical.IsValid() && Conflict.ImportRenderTarget("SwapSrc").IsValid());
					EXPECT(Conflict.ImportExternalTexture("Original", Physical, PresentRT, ERHITextureState::Undefined).IsValid());
					auto Different = PresentRT;
					++Different.Width;
					EXPECT(!Conflict.ImportExternalTexture("Conflict", Physical, Different,
						ERHITextureState::Undefined).IsValid() && Conflict.HasBuildError());
					const auto ConflictExecution = Conflict.Execute(TaskSystem());
					EXPECT(!ConflictExecution && ConflictExecution.GetSubmitResult().Status == ERHISubmitStatus::NotSubmitted);
					RHI->DestroyTexture(Physical);
					EXPECT(LiveTextures() == Baseline && RHI->GetCurrentFrameEpoch() == Epoch);
					FRDGBuilder Retry(*RDG);
					EXPECT(Retry && Retry.GetSlot() == Slot && Retry.ImportSwapchainTexture().IsValid());
					Retry.Abort();
					EXPECT(RHI->GetDeviceFault() == ERHIDeviceFault::None);
				}
				const auto AddIndependentCompute = [](FRDGBuilder& Graph)
				{
					EXPECT(Graph.AddPass("IndependentCompute", [](IRDGPassBuilder&) -> FRDGExecuteFn
					{
						return [](const FRDGPassContext&) {};
					}, ERDGPassFlags::AsyncCompute | ERDGPassFlags::NeverCull));
				};
				const auto RenderOneWindowedFrame = [&](float R, float G, float B, bool bOverlap = false)
				{
					(void)TaskSystem().Advance(FrameIndex++);
					FRDGExecution Execution{};
					{
						FRDGBuilder Graph(*RDG);
						EXPECT(Graph);

						FRDGTextureHandle Src = Graph.ImportRenderTarget("SwapSrc");
						EXPECT(Src.IsValid());
						EXPECT(Graph.SetPresentSource(Src));
						if (R > 0.15f) AddIndependentCompute(Graph);
						if (bOverlap)
						{
							EXPECT(Graph.AddPass("SlowRecording", [](IRDGPassBuilder&) -> FRDGExecuteFn
							{
								return [](const FRDGPassContext&) { std::this_thread::sleep_for(std::chrono::milliseconds(25)); };
							}, ERDGPassFlags::NeverCull));
						}
						const FRHIExtent2D Ext = Graph.GetTextureExtent(Src);
						EXPECT(Graph.AddPass("WindowClear",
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
							}));

						Execution = ExecuteGraph(Graph);
					}
					if (!bOverlap)
					{
						TaskSystem().Wait(Execution.Task);
						EXPECT(Execution.GetStatus() == ERDGSubmitStatus::Accepted);
					}
					return Execution;
				};

				{
					(void)TaskSystem().Advance(FrameIndex++);
					FRDGBuilder Empty(*RDG);
					EXPECT(Empty);
					const auto Src = Empty.CreateTransientTexture(PresentRT);
					EXPECT(Src.IsValid() && Empty.SetPresentSource(Src));
					EXPECT(!Empty.Execute(TaskSystem()));
				}
				// Present 3 normal frames (offscreen RT -> present blit path)
				RenderOneWindowedFrame(0.1f, 0.3f, 0.7f);
				RenderOneWindowedFrame(0.2f, 0.5f, 0.6f);
				RenderOneWindowedFrame(0.3f, 0.7f, 0.5f);

				// Direct-swapchain rendering path (zero extra full-screen blit, ideal for mobile TBDR / 2D)
				{
					const auto RecordDirect = [&](FRDGBuilder& Graph, float R, float G, float B)
					{
						FRDGTextureHandle Swap = Graph.ImportSwapchainTexture();
						EXPECT(Swap.IsValid());
						// Mutually exclusive with SetPresentSource on the same frame
						EXPECT(!Graph.SetPresentSource(Swap));
						if (R > 0.5f) AddIndependentCompute(Graph);
						const FRHIExtent2D Ext = Graph.GetTextureExtent(Swap);
						EXPECT(Ext.Width > 0 && Ext.Height > 0);
						EXPECT(Graph.GetSwapchainFormat() != ERHIFormat::Unknown);
						EXPECT(Graph.AddPass("DirectSwapchainClear",
							[Swap, Ext, R, G, B](IRDGPassBuilder& Pass) -> FRDGExecuteFn
							{
								EXPECT(Pass.WriteTexture(Swap, ERHITextureState::ColorAttachment));
								return [Swap, Ext, R, G, B](const FRDGPassContext& Ctx)
								{
									FRHIRenderingColorAttachment Att{};
									Att.Texture    = Ctx.GetRHITexture(Swap);
									Att.LoadOp     = ERHILoadOp::Clear;
									Att.StoreOp    = ERHIStoreOp::Store;
									Att.ClearValue = { R, G, B, 1.0f };
									FRHIRenderingInfo Info{};
									Info.RenderArea       = Ext;
									Info.ColorAttachments = std::span(&Att, 1);
									Ctx.CommandList.BeginRendering(Info);
									Ctx.CommandList.EndRendering();
								};
							}));
					};
					const auto RenderDirectSwapchainFrame = [&](float R, float G, float B)
					{
						(void)TaskSystem().Advance(FrameIndex++);
						FRDGBuilder Graph(*RDG);
						EXPECT(Graph);
						RecordDirect(Graph, R, G, B);
						ExecuteAndWait(Graph);
					};
					// A following direct frame must not overtake an earlier blit still being recorded.
					const auto Blit = RenderOneWindowedFrame(0.3f, 0.1f, 0.6f, true);
					RenderDirectSwapchainFrame(0.8f, 0.2f, 0.4f);
					TaskSystem().Wait(Blit.Task);
					EXPECT(RDG->WaitForSubmissions());
					RenderDirectSwapchainFrame(0.2f, 0.8f, 0.6f);

					// Nine submissions share one application tick. Keep all eight direct declarations
					// open together and let execution order acquisition after the preceding presentation.
					const auto Before = RHI->GetCurrentFrameEpoch();
					const auto SlowBlit = RenderOneWindowedFrame(0.25f, 0.5f, 0.75f, true);
					const auto CpuTick = TaskSystem().Frame();
					FRDGGraphInspectSnapshot Initial;
					EXPECT(RDG->GetLastCompiledGraphSnapshot(Initial));
					EXPECT(Initial.GraphId == SlowBlit.GraphId && Initial.Slot == SlowBlit.Slot);
					auto PriorId = Initial.GraphId;
					auto PriorSlot = Initial.Slot;
					constexpr std::size_t KDirectGraphs = 8;
					std::array<FRDGBuilder, KDirectGraphs> Graphs{};
					for (std::size_t I = 0; I < KDirectGraphs; ++I)
					{
						auto& Graph = Graphs[I];
						Graph = FRDGBuilder(*RDG);
						EXPECT(Graph && Graph.GetGraphId() > PriorId);
						EXPECT(Graph.GetSlot() == (PriorSlot + 1) % RDG->GetSlotCount());
						PriorId = Graph.GetGraphId();
						PriorSlot = Graph.GetSlot();
						RecordDirect(Graph, I % 2 ? 0.8f : 0.2f, 0.4f, 0.6f);
						// Recording starts after acquire, before this graph can submit. Observing on
						// the driver after Execute instead would race this graph's submission.
						EXPECT(Graph.AddPass("ObservePriorPresentation",
							[Expected = Before + I + 1, Device = &*RHI](IRDGPassBuilder&) -> FRDGExecuteFn
							{
								return [Expected, Device](const FRDGPassContext&)
								{
									EXPECT(Device->GetCurrentFrameEpoch() == Expected);
								};
							}, ERDGPassFlags::NeverCull));
					}
					std::array<FRDGExecution, KDirectGraphs> Executions{};
					for (std::size_t I = 0; I < KDirectGraphs; ++I) Executions[I] = ExecuteGraph(Graphs[I]);
					TaskSystem().Wait(SlowBlit.Task);
					for (const auto& Execution : Executions) TaskSystem().Wait(Execution.Task);
					EXPECT(RDG->WaitForSubmissions());
					EXPECT(TaskSystem().Frame() == CpuTick);
					EXPECT(RHI->GetCurrentFrameEpoch() == Before + KDirectGraphs + 1);

					// A later offscreen submission and a rejection must not change per-graph results.
					FRDGBuilder Offscreen(*RDG);
					const auto Later = ExecuteGraph(Offscreen);
					TaskSystem().Wait(Later.Task);
					EXPECT(Later.GetSubmitResult() && Later.GetSubmitResult().Presentation == ERHIPresentationResult::NotRequested);
					EXPECT(RHI->SubmitBatches(KFramesInFlight, {}).Status == ERHISubmitStatus::Rejected);
					std::size_t Presented = 0;
					for (std::size_t I = KDirectGraphs + 1; I-- > 0; )
					{
						const auto Outcome = (I ? Executions[I - 1] : SlowBlit).GetSubmitResult();
						EXPECT(Outcome && Outcome.Frame.IsValid() && Outcome.Frame.Epoch == Before + I + 1);
						const auto Result = Outcome.Presentation;
						EXPECT(Result == ERHIPresentationResult::Presented || Result == ERHIPresentationResult::ResizeNeeded
							|| (I == 0 && Result == ERHIPresentationResult::TimedOut));
						if (Result == ERHIPresentationResult::Presented) ++Presented;
					}
					std::printf("RDG window graphs=%zu presented=%zu cpu_tick=%llu\n",
						KDirectGraphs + 1, Presented, static_cast<unsigned long long>(CpuTick));
					EXPECT(Presented > 0 && RHI->GetDeviceFault() == ERHIDeviceFault::None);
					EXPECT(RHI->GetCounters().ValidationErrors == 0);
				}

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
				const auto Hidden = RenderOneWindowedFrame(0.5f, 0.2f, 0.2f);
				EXPECT(Hidden.GetSubmitResult().Presentation == ERHIPresentationResult::Suspended);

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
				EXPECT(RHI->GetCounters().ValidationErrors == 0);

				RDG->Shutdown();
				RHI->ShutdownDevice();
			}
			else
			{
				std::puts("No display device; skipped windowed presentation sub-test.");
			}
		}

		// ═══════════════════════════════════════════════════════════════════════════════════════════
		// 9. Vulkan 1.1 Transparent Fallback (Forced VkRenderPass + VkFramebuffer + Legacy Sync +
		//    Capability Masking + Mobile TBDR Transient Attachments) on REAL GPU with 0 Validation Errors!
		// ═══════════════════════════════════════════════════════════════════════════════════════════
		{
			auto CVars = GetCVarRegistry();
			EXPECT(CVars);
			IConsoleVariable* ForceRP   = CVars->Find("r.RHI.ForceRenderPassFallback");
			IConsoleVariable* ForceSync = CVars->Find("r.RHI.ForceLegacySync");
			IConsoleVariable* NoBind    = CVars->Find("r.RHI.DisableBindless");
			IConsoleVariable* NoBda     = CVars->Find("r.RHI.DisableBufferDeviceAddress");
			IConsoleVariable* NoAsync   = CVars->Find("r.RHI.DisableAsyncCompute");
			EXPECT(ForceRP != nullptr && ForceSync != nullptr && NoBind != nullptr
				&& NoBda != nullptr && NoAsync != nullptr);

			ForceRP->SetInt(1);
			ForceSync->SetInt(1);
			NoBind->SetInt(1);
			NoBda->SetInt(1);
			NoAsync->SetInt(1);

			FRHIInitDesc MobileSimInit{};
			MobileSimInit.FramesInFlight      = KFramesInFlight;
			MobileSimInit.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
			EXPECT(RHI->Initialize(std::move(MobileSimInit)));
			EXPECT(RHI->IsInitialized());

			const FRHICapabilities& Caps = RHI->GetCapabilities();
			EXPECT(!Caps.bNativeRenderingScopes);
			EXPECT(!Caps.bFineGrainedBarriers);
			EXPECT(!Caps.bBindless);
			FRHIComputePipelineDesc Unavailable{};
			Unavailable.ComputeShader = FRHIShaderBytecode::FromSpirV(ComputeWriteSpv);
			FRHIPipelineCacheStats ResetStats{};
			RHI->GetPipelineCacheStats(ResetStats);
			EXPECT(ResetStats.CreatedPipelineCount == 0 && ResetStats.RejectedLoadCount == 0);
			EXPECT(ResetStats.LastLoadedBytes == 0 && ResetStats.LastSavedBytes == 0);
			Unavailable.Layout.bUseBindless = true;
			EXPECT(!RHI->CreateComputePipeline(Unavailable).IsValid());
			EXPECT(!Caps.bBufferDeviceAddress);
			const FRHIBufferDesc Addressed{256, ERHIBufferUsage::Storage | ERHIBufferUsage::DeviceAddress};
			EXPECT(!RHI->CreateBuffer(Addressed).IsValid());
			EXPECT(!RHI->GetBufferMemoryRequirements(Addressed).SizeBytes);
			EXPECT(!Caps.bSupportsAsyncComputeBatches);

			EXPECT(RDG->Initialize(WorkerPool()));

			// Compile shaders and create MRT + MSAA/Transient + Depth graphics pipelines under VkRenderPass fallback!
			FRHIGraphicsPipelineDesc SolidPipeDesc{};
			SolidPipeDesc.VertexShader  = FRHIShaderBytecode::FromSpirV(FullscreenVertSpv);
			SolidPipeDesc.FragmentShader= FRHIShaderBytecode::FromSpirV(SolidFragSpv);
			SolidPipeDesc.Targets = {1, {ERHIFormat::R8G8B8A8_UNorm}, ERHIFormat::D32_SFloat};
			SolidPipeDesc.Layout.PushConstantBytes = 16;
			SolidPipeDesc.bDepthTest    = true;
			SolidPipeDesc.bDepthWrite   = true;
			SolidPipeDesc.DepthCompareOp = ERHICompareOp::Always;
			SolidPipeDesc.CullMode      = ERHICullMode::None;
			const FRHIPipelineHandle FallbackSolidPipe = RDG->GetOrCreateGraphicsPipeline(SolidPipeDesc);
			EXPECT(FallbackSolidPipe.IsValid());

			FRHIGraphicsPipelineDesc MrtPipeDesc{};
			MrtPipeDesc.VertexShader         = FRHIShaderBytecode::FromSpirV(FullscreenVertSpv);
			MrtPipeDesc.FragmentShader       = FRHIShaderBytecode::FromSpirV(Mrt2FragSpv);
			MrtPipeDesc.Targets.ColorAttachmentCount = 2;
			MrtPipeDesc.Targets.ColorFormats[0]      = ERHIFormat::R8G8B8A8_UNorm;
			MrtPipeDesc.Targets.ColorFormats[1]      = ERHIFormat::R8G8B8A8_UNorm;
			MrtPipeDesc.Targets.DepthFormat          = ERHIFormat::Unknown;
			MrtPipeDesc.Layout.PushConstantBytes    = 32;
			MrtPipeDesc.bDepthTest           = false;
			MrtPipeDesc.bDepthWrite          = false;
			MrtPipeDesc.CullMode             = ERHICullMode::None;
			const FRHIPipelineHandle FallbackMrtPipe = RDG->GetOrCreateGraphicsPipeline(MrtPipeDesc);
			EXPECT(FallbackMrtPipe.IsValid());

			FRHITextureDesc OutDesc{};
			OutDesc.Width  = 64;
			OutDesc.Height = 64;
			OutDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
			OutDesc.Usage  = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
			EXPECT(RDG->CreateOrResizeRenderTarget("FallbackOut0", OutDesc));
			EXPECT(RDG->CreateOrResizeRenderTarget("FallbackOut1", OutDesc));

			// Frame 1: Render with Transient on-chip Depth + MRT + MSAA resolve under VkRenderPass + Legacy Barriers!
			(void)TaskSystem().Advance(FrameIndex++);
			std::size_t RenderSlot = 0;
			{
				FRDGBuilder Graph(*RDG);
				EXPECT(Graph);
				RenderSlot = Graph.GetSlot();

				FRDGTextureHandle Out0 = Graph.ImportRenderTarget("FallbackOut0");
				FRDGTextureHandle Out1 = Graph.ImportRenderTarget("FallbackOut1");

				FRHITextureDesc TransientDepthDesc{};
				TransientDepthDesc.Width  = 64;
				TransientDepthDesc.Height = 64;
				TransientDepthDesc.Format = ERHIFormat::D32_SFloat;
				TransientDepthDesc.Usage  = ERHITextureUsage::DepthStencilAttachment | ERHITextureUsage::Transient;
				FRDGTextureHandle TransientDepth = Graph.CreateTransientTexture(TransientDepthDesc);
				EXPECT(TransientDepth.IsValid());

				EXPECT(Graph.AddPass("Fallback.DepthColorPass",
					[Out0, TransientDepth, FallbackSolidPipe](IRDGPassBuilder& Pass) -> FRDGExecuteFn
					{
						EXPECT(Pass.WriteTexture(Out0, ERHITextureState::ColorAttachment));
						EXPECT(Pass.WriteTexture(TransientDepth, ERHITextureState::DepthStencilAttachment));
						return [Out0, TransientDepth, FallbackSolidPipe](const FRDGPassContext& Ctx)
						{
							FRHIRenderingColorAttachment ColorAtt{};
							ColorAtt.Texture    = Ctx.GetRHITexture(Out0);
							ColorAtt.LoadOp     = ERHILoadOp::Clear;
							ColorAtt.StoreOp    = ERHIStoreOp::Store;
							ColorAtt.ClearValue = { 0.0f, 0.0f, 0.0f, 1.0f };

							FRHIRenderingDepthAttachment DepthAtt{};
							DepthAtt.Texture    = Ctx.GetRHITexture(TransientDepth);
							DepthAtt.LoadOp     = ERHILoadOp::Clear;
							DepthAtt.StoreOp    = ERHIStoreOp::DontCare;
							DepthAtt.ClearDepth = 1.0f;

							FRHIRenderingInfo Info{};
							Info.RenderArea       = { 64, 64 };
							Info.ColorAttachments = std::span(&ColorAtt, 1);
							Info.DepthAttachment  = &DepthAtt;
							Ctx.CommandList.BeginRendering(Info);
							Ctx.CommandList.BindPipeline(FallbackSolidPipe);
							const float Color[4] = { 0.25f, 0.50f, 0.75f, 1.0f };
							Ctx.CommandList.PushConstants(0, std::as_bytes(std::span(&Color, 1)));
							Ctx.CommandList.Draw(3);
							Ctx.CommandList.EndRendering();
						};
					}));

				EXPECT(Graph.AddPass("Fallback.MrtPass",
					[Out0, Out1, FallbackMrtPipe](IRDGPassBuilder& Pass) -> FRDGExecuteFn
					{
						EXPECT(Pass.WriteTexture(Out0, ERHITextureState::ColorAttachment));
						EXPECT(Pass.WriteTexture(Out1, ERHITextureState::ColorAttachment));
						return [Out0, Out1, FallbackMrtPipe](const FRDGPassContext& Ctx)
						{
							FRHIRenderingColorAttachment Atts[2]{};
							Atts[0].Texture = Ctx.GetRHITexture(Out0);
							Atts[0].LoadOp  = ERHILoadOp::Clear;
							Atts[0].StoreOp = ERHIStoreOp::Store;
							Atts[1].Texture = Ctx.GetRHITexture(Out1);
							Atts[1].LoadOp  = ERHILoadOp::Clear;
							Atts[1].StoreOp = ERHIStoreOp::Store;

							FRHIRenderingInfo Info{};
							Info.RenderArea       = { 64, 64 };
							Info.ColorAttachments = std::span(Atts, 2);
							Ctx.CommandList.BeginRendering(Info);
							Ctx.CommandList.BindPipeline(FallbackMrtPipe);
							const float Colors[8] = { 0.90f, 0.10f, 0.20f, 1.0f, 0.10f, 0.80f, 0.30f, 1.0f };
							Ctx.CommandList.PushConstants(0, std::as_bytes(std::span(&Colors, 1)));
							Ctx.CommandList.Draw(3);
							Ctx.CommandList.EndRendering();
						};
					}));

				ExecuteAndWait(Graph);
			}

			std::uint32_t W = 0, H = 0;
			std::vector<std::byte> Pixels;
			EXPECT(RDG->ReadbackRenderTarget("FallbackOut0", RenderSlot, W, H, Pixels));
			EXPECT(W == 64 && H == 64 && Pixels.size() == 64u * 64u * 4u);
			const std::size_t Mid = (32u * 64u + 32u) * 4u;
			EXPECT(std::to_integer<int>(Pixels[Mid + 0]) > 210); // ~0.90 R
			EXPECT(std::to_integer<int>(Pixels[Mid + 1]) < 45);  // ~0.10 G

			EXPECT(RDG->ReadbackRenderTarget("FallbackOut1", RenderSlot, W, H, Pixels));
			EXPECT(std::to_integer<int>(Pixels[Mid + 1]) > 185); // ~0.80 G
			EXPECT(std::to_integer<int>(Pixels[Mid + 2]) > 55);  // ~0.30 B

			// Reset CVars back to default
			ForceRP->SetInt(0);
			ForceSync->SetInt(0);
			NoBind->SetInt(0);
			NoBda->SetInt(0);
			NoAsync->SetInt(0);

			EXPECT(RHI->GetCounters().ValidationErrors == 0);
			RDG->Shutdown();
			RHI->ShutdownDevice();
		}

		std::puts("RHI + ShaderCompiler + RDG integration tests PASSED.");
		return 0;
	}
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FRHIRDGTestApp)
