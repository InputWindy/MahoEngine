// Copyright (c) 2026 Maho Engine contributors.
#include <Config/IConfig.h>
#include <EntryPoint.h>
#include <RHI/IRHI.h>
#include <RHI/RHIDeferredDestroy.h>
#include <Runtime/EngineBase.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <Window/IWindow.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <limits>
#include <thread>
#include <type_traits>
#include <vector>

namespace
{
using namespace Maho;
using T = ERHITextureState;
using U = ERHITextureUsage;
using B = ERHIBufferUsage;
using F = ERHIFormat;
using M = ERHIMemoryUsage;
using L = ERHILoadOp;
using C = IRHICommandList;

static_assert(!std::is_destructible_v<IRHICommandList>);
static_assert(!std::is_destructible_v<IRHIPassCommands>);

#define REQUIRE(X) do { if (!(X)) { std::fprintf(stderr, "RHI validation failed at %d: %s\n", __LINE__, #X); return false; } } while (false)

bool CheckRecording(IRHI& R, bool Valid, auto Record)
{
	const auto Errors = R.GetCounters().ValidationErrors;
	REQUIRE(R.BeginFrameSlot(0));
	auto* List = R.AcquireCommandList(0, 0);
	REQUIRE(List);
	List->Begin();
	Record(*List);
	const auto ListResult = List->End();
	REQUIRE(ListResult.Executable == Valid);
	REQUIRE((ListResult.Error == ERHIRecordingError::None) == Valid);
	REQUIRE(R.GetCounters().ValidationErrors == Errors);
	return true;
}

bool CheckIntegerClears(IRHI& R)
{
	// Largest float below 2^32, a fractional component and the lower bound.
	constexpr FRHIClearColor Valid{4294967040.0f, 1.5f, 0.0f, 0.0f};
	constexpr std::array Invalid{
		FRHIClearColor{-0.5f},
		FRHIClearColor{0, std::numeric_limits<float>::quiet_NaN()},
		FRHIClearColor{0, 0, 4294967296.0f},
		FRHIClearColor{0, 0, 0, std::numeric_limits<float>::infinity()}};
	REQUIRE(IsValidColorClear(F::R16G16B16A16_SFloat, Invalid.front()));
	for (const auto Format : {F::R32_UInt, F::R32G32_UInt})
	{
		// Check every channel even on devices without this render target format.
		REQUIRE(IsValidColorClear(Format, Valid));
		for (const auto& Value : Invalid) REQUIRE(!IsValidColorClear(Format, Value));

		FRHITextureDesc Desc{4, 4, 1, Format, U::ColorAttachment};
		if (!R.GetTextureMemoryRequirements(Desc).SizeBytes) continue;
		const auto Single = R.CreateTexture(Desc);
		REQUIRE(Single.IsValid());
		const auto Check = [&](FRHITextureHandle Target, L Load, FRHIClearColor Value, bool Accepted)
		{
			ERHIRecordingError Error{};
			return CheckRecording(R, Accepted, [&](C& Q) {
				Q.TransitionTexture(Target, T::Undefined, T::ColorAttachment);
				FRHIRenderingColorAttachment A{Target, Load};
				A.ClearValue = Value;
				if (Target != Single)
				{
					Q.TransitionTexture(Single, T::Undefined, T::ColorAttachment);
					A.ResolveTexture = Single;
				}
				Q.BeginRendering({{4, 4}, {&A, 1}});
				Error = Q.GetRecordingResult().Error;
				if (Error == ERHIRecordingError::None) Q.EndRendering();
			}) && Error == (Accepted ? ERHIRecordingError::None : ERHIRecordingError::InvalidArgument);
		};
		REQUIRE(Check(Single, L::Clear, Valid, true));
		for (const auto& Value : Invalid) REQUIRE(Check(Single, L::Clear, Value, false));
		REQUIRE(Check(Single, L::Load, Invalid[1], true));
		REQUIRE(Check(Single, L::DontCare, Invalid[2], true));

		Desc.SampleCount = ERHISampleCount::Count4;
		if (R.GetTextureMemoryRequirements(Desc).SizeBytes)
		{
			const auto MSAA = R.CreateTexture(Desc);
			REQUIRE(MSAA.IsValid());
			REQUIRE(Check(MSAA, L::Clear, Valid, true));
			REQUIRE(Check(MSAA, L::Clear, Invalid.front(), false));
			REQUIRE(Check(MSAA, L::DontCare, Invalid.back(), true));
			R.DestroyTexture(MSAA);
		}
		R.DestroyTexture(Single);
	}
	return true;
}

bool CheckCommands(IRHI& R)
{
	const FRHIBufferDesc Desc{256, B::TransferSrc | B::TransferDst, M::GpuOnly};
	const auto Buffer = R.CreateBuffer(Desc);
	const auto Color = R.CreateTexture({16, 16, 1, F::R8G8B8A8_UNorm, U::ColorAttachment | U::TransferDst});
	const auto Depth = R.CreateTexture({16, 16, 1, F::D32_SFloat, U::DepthStencilAttachment | U::Sampled});
	const auto Src = R.CreateTexture({16, 16, 1, F::R32_UInt, U::TransferSrc});
	const auto Dst = R.CreateTexture({16, 16, 1, F::R32_UInt, U::TransferDst});
	REQUIRE(Buffer.IsValid() && Color.IsValid() && Depth.IsValid() && Src.IsValid() && Dst.IsValid());
	REQUIRE(CheckRecording(R, true, [&](C& Q) { Q.CopyBuffer(Buffer, Buffer, 64, 0, 64); }));
	REQUIRE(CheckRecording(R, false, [&](C& Q) { Q.CopyBuffer(Buffer, Buffer, 64, 32, 0); }));
	REQUIRE(CheckRecording(R, false, [&](C& Q) { Q.TransitionTexture(Color, T::Undefined, T::ShaderRead); }));
	REQUIRE(CheckRecording(R, false, [&](C& Q) { Q.TransitionTexture(Depth, T::ColorAttachment, T::ShaderRead); }));
	REQUIRE(CheckRecording(R, false, [&](C& Q) {
		Q.TransitionTexture(Depth, T::Undefined, T::DepthReadOnly);
		FRHIRenderingDepthAttachment D{Depth, L::Clear};
		D.bReadOnly = true;
		Q.BeginRendering({{16, 16}, {}, &D});
		Q.EndRendering();
	}));
	REQUIRE(CheckRecording(R, false, [](C& Q) { Q.SetViewport(0, 0, 1000000, 1000000); }));
	REQUIRE(CheckRecording(R, false, [](C& Q) { Q.SetViewport(0, std::numeric_limits<float>::quiet_NaN(), 16, 16); }));
	REQUIRE(CheckRecording(R, true, [](C& Q) { Q.SetViewport(0, 16, 16, -16); }));
	const auto Blit = [&](C& Q, FRHITextureHandle Target, bool Linear)
	{
		Q.TransitionTexture(Src, T::Undefined, T::TransferSrc);
		Q.TransitionTexture(Target, T::Undefined, T::TransferDst);
		Q.BlitTexture(Src, Target, Linear);
	};
	REQUIRE(CheckRecording(R, true, [&](C& Q) { Blit(Q, Dst, false); }));
	REQUIRE(CheckRecording(R, false, [&](C& Q) { Blit(Q, Dst, true); }));
	REQUIRE(CheckRecording(R, false, [&](C& Q) { Blit(Q, Color, false); }));
	auto Req = R.GetBufferMemoryRequirements(Desc);
	if (Req.SizeBytes && Req.HeapClass != ERHIHeapClass::Standalone)
	{
		const auto Offset = ((Req.SizeBytes + Req.Alignment - 1) / Req.Alignment) * Req.Alignment;
		Req.SizeBytes += Offset;
		const auto Heap = R.CreateAliasingHeap(Req);
		const auto A = R.CreateAliasedBuffer(Heap, 0, Desc);
		const auto Alias = R.CreateAliasedBuffer(Heap, 0, Desc);
		const auto Adjacent = R.CreateAliasedBuffer(Heap, Offset, Desc);
		REQUIRE(A.IsValid() && Alias.IsValid() && Adjacent.IsValid());
		REQUIRE(CheckRecording(R, false, [&](C& Q) { Q.CopyBuffer(A, Alias, 64, 0, 32); }));
		REQUIRE(CheckRecording(R, true, [&](C& Q) { Q.CopyBuffer(A, Adjacent, 64, 0, 32); }));
		const std::array Placed{A, Alias, Adjacent};
		R.DestroyResources({}, Placed);
		R.DestroyAliasingHeap(Heap);
	}
	REQUIRE(R.BeginFrameSlot(0));
	auto* Q = R.AcquireCommandList(0, 0);
	REQUIRE(Q);
	Q->Begin();
	Q->FillBuffer(Buffer, 0, 256, 77);
	Q->FillBuffer(Buffer, 16, 0, 99);
	const auto QResult = Q->End();
	REQUIRE(QResult.Executable);
	const auto Handle = QResult.Handle;
	const FRHISubmitBatch Batch{ERHIQueueType::Graphics, {&Handle, 1}};
	REQUIRE(R.SubmitBatches(0, {&Batch, 1}));
	std::array<std::uint32_t, 64> Out{};
	REQUIRE(R.ReadbackBuffer(Buffer, std::as_writable_bytes(std::span(Out))));
	REQUIRE(std::all_of(Out.begin(), Out.end(), [](auto V) { return V == 77; }));
	REQUIRE(R.WaitIdle());
	for (bool Transfer : {false, true})
	{
		const auto Host = R.CreateBuffer({256, Transfer ? B::TransferSrc : B::Uniform, M::CpuToGpu});
		REQUIRE(Host.IsValid() && R.WriteHostBuffer(Host, std::as_bytes(std::span(Out))));
		const auto Reads = R.GetCounters().Readbacks;
		std::array<std::uint32_t, 64> Result{};
		REQUIRE(R.ReadbackBuffer(Host, std::as_writable_bytes(std::span(Result))) == Transfer);
		REQUIRE(R.GetCounters().Readbacks == Reads + (Transfer ? 1 : 0));
		if (Transfer) REQUIRE(Result == Out);
		R.DestroyBuffer(Host);
	}
	const std::array Textures{Color, Depth, Src, Dst};
	R.DestroyResources(Textures, {&Buffer, 1});
	return true;
}

bool CheckAddresses(IRHI& R)
{
	for (const bool Request : {false, true})
	{
		const FRHIBufferDesc Desc{256, Request ? B::Storage | B::DeviceAddress : B::Storage, M::GpuOnly};
		const auto Buffer = R.CreateBuffer(Desc);
		const auto Req = R.GetBufferMemoryRequirements(Desc);
		if (Request && !R.GetCapabilities().bBufferDeviceAddress)
		{
			REQUIRE(!Buffer.IsValid() && Req.SizeBytes == 0);
			continue;
		}
		REQUIRE(Buffer.IsValid() && Req.SizeBytes);
		REQUIRE((R.GetBufferDeviceAddress(Buffer) != 0) == Request);
		R.DestroyBuffer(Buffer);
		REQUIRE(!R.GetBufferDeviceAddress(Buffer));
		if (Req.HeapClass != ERHIHeapClass::Standalone)
		{
			const auto Heap = R.CreateAliasingHeap(Req);
			const auto Placed = R.CreateAliasedBuffer(Heap, 0, Desc);
			REQUIRE(Placed.IsValid() && (R.GetBufferDeviceAddress(Placed) != 0) == Request);
			R.DestroyBuffer(Placed);
			R.DestroyAliasingHeap(Heap);
		}
	}
	return true;
}

bool CheckParameterCommands(IRHI& R, const IShaderCompiler& Compiler)
{
	// Deliberately use the direct RHI path. Validate independent bytecode and
	// active layouts with different constant ranges in a single command list.
	std::vector<std::uint32_t> Vert, Frag, Comp;
	REQUIRE(Compiler.CompileGlslToSpirv(R"(#version 450
void main() {
	vec2 p = vec2((gl_VertexIndex << 1)&2, gl_VertexIndex & 2);
	gl_Position = vec4(p*2.0-1.0, 0.0, 1.0);
})", false, Vert, "Bindings.Vertex"));
	REQUIRE(Compiler.CompileGlslToSpirv(R"(#version 450
layout(push_constant) uniform Push { vec4 Color; };
layout(location=0) out vec4 Result;
void main() { Result = Color; })", true, Frag, "Bindings.Fragment"));
	REQUIRE(Compiler.CompileGlslStageToSpirv(R"(#version 450
layout(local_size_x=1) in;
layout(push_constant) uniform Push { float Green; };
layout(set=0, binding=20, rgba8) uniform writeonly image2D Unused;
layout(set=0, binding=21, rgba8) uniform writeonly image2D Target;
void main() { imageStore(Target, ivec2(0), vec4(0.0, Green, 0.0, 1.0)); })",
		EShaderStageType::Compute, "Bindings.Compute", Comp));

	FRHIGraphicsPipelineDesc G{};
	G.Targets = {1, {ERHIFormat::R8G8B8A8_UNorm}};
	G.VertexShader = FRHIShaderBytecode::FromSpirV(Vert);
	G.FragmentShader = FRHIShaderBytecode::FromSpirV(Frag);
	G.Layout.PushConstantBytes = 16;
	G.CullMode = ERHICullMode::None;
	G.bDepthTest = G.bDepthWrite = false;
	G.Targets.DepthFormat = F::D24_UNorm_S8_UInt;
	G.bStencilTest = true;
	G.StencilFront.CompareOp = G.StencilBack.CompareOp = ERHICompareOp::Equal;
	const auto Graphics = R.CreateGraphicsPipeline(G);
	FRHIComputePipelineDesc CS{};
	CS.ComputeShader = FRHIShaderBytecode::FromSpirV(Comp);
	CS.Layout.PushConstantBytes = 4;
	// A shared material layout can reserve unused slots. This optimized variant
	// reads only slot 1, so a missing slot 0 needs no fake descriptor.
	CS.Layout.StorageImageBindingCount = 1;
	REQUIRE(!R.CreateComputePipeline(CS).IsValid());
	CS.Layout.StorageImageBindingCount = 2;
	const auto Compute = R.CreateComputePipeline(CS);
	REQUIRE(Graphics.IsValid() && Compute.IsValid());

	const auto Color = R.CreateTexture({16, 16, 1, F::R8G8B8A8_UNorm, U::ColorAttachment | U::TransferSrc});
	const auto Depth = R.CreateTexture({16, 16, 1, G.Targets.DepthFormat, U::DepthStencilAttachment});
	const auto Mips = R.CreateTexture({2, 2, 2, F::R8G8B8A8_UNorm, U::Storage | U::TransferSrc});
	const auto Dest = R.CreateBuffer({4, B::TransferDst | B::TransferSrc});
	const auto Mapped = R.CreateBuffer({12, B::TransferDst, M::GpuToCpu});
	REQUIRE(Mapped.IsValid());
	const FRHIDispatchIndirectCommand Groups{1, 1, 1};
	const auto Args = R.CreateBuffer({sizeof(Groups), B::Indirect, M::CpuToGpu});
	REQUIRE(Color.IsValid() && Depth.IsValid() && Mips.IsValid() && Dest.IsValid() && Args.IsValid());
	REQUIRE(R.WriteHostBuffer(Args, std::as_bytes(std::span(&Groups, 1))));

	const std::array Red{1.f, 0.f, 0.f, 1.f};
	const auto Bytes = std::as_bytes(std::span(Red));
	REQUIRE(CheckRecording(R, false, [&](C& Q) { Q.PushConstants(0, Bytes); }));
	REQUIRE(CheckRecording(R, false, [&](C& Q) { Q.SetStencilReference(7); }));
	for (const auto Offset : {1u, 4u, UINT32_MAX - 3})
		REQUIRE(CheckRecording(R, false, [&](C& Q) {
			Q.BindPipeline(Graphics);
			Q.PushConstants(Offset, Bytes);
		}));
	REQUIRE(CheckRecording(R, false, [&](C& Q) {
		Q.BindPipeline(Graphics);
		Q.PushConstants(0, Bytes.first(3));
	}));
	REQUIRE(CheckRecording(R, false, [&](C& Q) {
		Q.BindPipeline(Graphics);
		Q.BindComputePipeline(Compute);
		Q.PushConstants(0, Bytes); // The compute range is only 4 bytes.
	}));
	REQUIRE(CheckRecording(R, false, [&](C& Q) {
		Q.BindComputePipeline(Compute);
		Q.BindStorageTexture(1, Mips, 2);
	}));
	REQUIRE(CheckRecording(R, false, [&](C& Q) {
		Q.BindComputePipeline(Compute);
		Q.DispatchIndirect(Args, 4);
	}));
	REQUIRE(CheckRecording(R, false, [&](C& Q) {
		Q.BindComputePipeline(Compute);
		Q.PushConstants(0, Bytes.first(4));
		Q.Dispatch(1); // no descriptors after first bind
	}));
	REQUIRE(CheckRecording(R, false, [&](C& Q) {
		Q.BindComputePipeline(Compute);
		Q.BindStorageTexture(0, Mips, 1);
		Q.PushConstants(0, Bytes.first(4));
		Q.Dispatch(1); // the wrong slot is populated
	}));
	REQUIRE(CheckRecording(R, false, [&](C& Q) {
		Q.TransitionTexture(Mips, T::Undefined, T::StorageWrite);
		Q.BindComputePipeline(Compute);
		Q.BindStorageTexture(1, Mips, 1);
		Q.PushConstants(0, Bytes.first(4));
		Q.Dispatch(1);
		Q.BindComputePipeline(Compute);
		Q.PushConstants(0, Bytes.first(4));
		Q.DispatchIndirect(Args); // must not reuse the previous descriptor set
	}));

	const auto Begin = [&](C& Q)
	{
		Q.TransitionTexture(Color, T::Undefined, T::ColorAttachment);
		Q.TransitionTexture(Depth, T::Undefined, T::DepthStencilAttachment);
		FRHIRenderingColorAttachment A{Color, L::Clear};
		FRHIRenderingDepthAttachment D{Depth, L::Clear};
		D.StencilLoadOp = L::Clear;
		D.ClearStencil = 7;
		Q.BeginRendering({{16, 16}, {&A, 1}, &D});
		Q.BindPipeline(Graphics);
		Q.PushConstants(0, Bytes);
	};
	REQUIRE(CheckRecording(R, false, [&](C& Q) {
		Begin(Q);
		Q.Draw(3); // missing reference
		Q.EndRendering();
	}));
	REQUIRE(CheckRecording(R, false, [&](C& Q) {
		Begin(Q);
		Q.SetStencilReference(7);
		Q.BindPipeline(Graphics);
		Q.Draw(3); // binding resets the reference
		Q.EndRendering();
	}));

	// Only the bytes after the binding offset count. Check exact end, one
	// past end, and an index + count that would wrap in 32-bit arithmetic.
	const auto Indices = R.CreateBuffer({17, B::Index});
	REQUIRE(Indices.IsValid());
	for (const bool Wide : {false, true})
	{
		const std::uint32_t Available = Wide ? 3u : 6u;
		for (const auto First : {Available - 2u, Available - 1u, UINT32_MAX})
		{
			REQUIRE(CheckRecording(R, First == Available - 2u, [&](C& Q) {
				Begin(Q);
				Q.SetStencilReference(7);
				Q.BindIndexBuffer(Indices, 4, Wide);
				Q.DrawIndexed(2, 1, First);
				Q.EndRendering();
			}));
		}
	}
	R.DestroyBuffer(Indices);

	std::vector<std::uint32_t> WithInput;
	REQUIRE(Compiler.CompileGlslToSpirv(R"(#version 450
layout(location=0) in vec2 Position;
void main() { gl_Position = vec4(Position, 0.0, 1.0); })", false, WithInput, "Bindings.WithInput"));
	FRHIVertexBinding Stream{3, 8};
	FRHIVertexAttribute Position{0, 3, ERHIVertexFormat::Float2};
	G.VertexShader = FRHIShaderBytecode::FromSpirV(WithInput);
	G.VertexBindings = {&Stream, 1};
	G.VertexAttributes = {&Position, 1};
	const auto Input = R.CreateGraphicsPipeline(G);
	const auto Vertices = R.CreateBuffer({24, B::Vertex});
	REQUIRE(Input.IsValid() && Vertices.IsValid());
	Stream.Binding = Position.Binding = KMaxVertexBindings;
	REQUIRE(!R.CreateGraphicsPipeline(G).IsValid());
	for (const auto Slot : {0u, 3u, KMaxVertexBindings})
	{
		REQUIRE(CheckRecording(R, Slot == 3, [&](C& Q) {
			Q.BindVertexBuffer(Slot, Vertices);
			Begin(Q);
			Q.BindPipeline(Input);
			Q.SetStencilReference(7);
			Q.PushConstants(0, Bytes);
			Q.Draw(3);
			Q.EndRendering();
		}));
	}

	REQUIRE(R.BeginFrameSlot(0));
	auto* List = R.AcquireCommandList(0, 0);
	REQUIRE(List);
	List->Begin();
	Begin(*List);
	List->SetScissor(0, 0, 8, 16);
	List->SetStencilReference(7);
	List->Draw(3);
	List->SetScissor(8, 0, 8, 16);
	List->SetStencilReference(6);
	List->Draw(3);
	List->EndRendering();
	List->TransitionTexture(Color, T::ColorAttachment, T::TransferSrc);
	List->TransitionTexture(Mips, T::Undefined, T::StorageWrite);
	List->BindComputePipeline(Compute);
	List->BindStorageTexture(1, Mips, 1);
	List->PushConstants(0, Bytes.first(4));
	List->DispatchIndirect(Args);
	List->TransitionTexture(Mips, T::StorageWrite, T::TransferSrc);
	List->CopyTextureToBuffer(Mips, Dest, {.MipLevel = 1});
	List->CopyTextureToBuffer(Mips, Mapped, {.MipLevel = 1});
	List->FillBuffer(Mapped, 4, 4, 0xa5a5a5a5);
	List->BufferBarrier(Dest, ERHIBufferState::TransferDst, ERHIBufferState::TransferSrc);
	List->CopyBuffer(Dest, Mapped, 4, 0, 8);
	const auto Result = List->End();
	REQUIRE(Result.Executable);
	const FRHISubmitBatch Batch{ERHIQueueType::Graphics, {&Result.Handle, 1}};
	REQUIRE(R.SubmitBatches(0, {&Batch, 1}));

	std::vector<std::byte> Pixels;
	std::uint32_t W = 0, H = 0;
	REQUIRE(R.ReadbackTexture(Color, W, H, Pixels));
	REQUIRE(W == 16 && H == 16 && Pixels.size() == W * H * 4);
	for (std::uint32_t Y = 0; Y < H; ++Y)
		for (std::uint32_t X = 0; X < W; ++X)
			REQUIRE(std::to_integer<int>(Pixels[(Y * W + X) * 4]) == (X < 8 ? 255 : 0));
	std::array<std::uint8_t, 4> Mip{};
	REQUIRE(R.ReadbackBuffer(Dest, std::as_writable_bytes(std::span(Mip))));
	REQUIRE(Mip[0] == 0 && Mip[1] == 255 && Mip[2] == 0 && Mip[3] == 255);
	REQUIRE(R.WaitIdle());
	std::array<std::uint8_t, 12> Copy{};
	const auto Before = R.GetCounters().Readbacks;
	REQUIRE(R.ReadbackBuffer(Mapped, std::as_writable_bytes(std::span(Copy))));
	REQUIRE(R.GetCounters().Readbacks == Before);
	for (std::size_t I = 0; I < 4; ++I)
		REQUIRE(Copy[I] == Mip[I] && Copy[I + 4] == 0xa5 && Copy[I + 8] == Mip[I]);
	R.DestroyBuffer(Mapped);
	R.DestroyPipeline(Graphics);
	R.DestroyPipeline(Input);
	R.DestroyBuffer(Vertices);
	R.DestroyComputePipeline(Compute);
	R.DestroyResources(std::array{Color, Depth, Mips}, std::array{Dest, Args});
	return true;
}

bool CheckIndirect(IRHI& R, const IShaderCompiler& Compiler)
{
	const auto& Caps = R.GetCapabilities();
	REQUIRE(Caps.MaxIndirectDrawCount && (Caps.bMultiDrawIndirect || Caps.MaxIndirectDrawCount == 1));
	REQUIRE(Caps.MinUniformBufferOffsetAlignment && Caps.MinStorageBufferOffsetAlignment);
	REQUIRE(Caps.MaxUniformBufferRange >= 16 && Caps.MaxStorageBufferRange >= 48);
	REQUIRE(Caps.MaxComputeWorkGroupInvocations);
	for (std::size_t I = 0; I < 3; ++I)
		REQUIRE(Caps.MaxComputeWorkGroupCount[I] && Caps.MaxComputeWorkGroupSize[I]);

	// Two padded command records. The count words occupy the prefix and the
	// inter-record gap. The second draw ends at the exact end of the binding.
	std::vector<std::uint32_t> Compute, Vertex, Fragment;
	REQUIRE(Compiler.CompileGlslStageToSpirv(R"(#version 450
layout(local_size_x=1) in;
layout(std140, set=0, binding=0) uniform Options { uvec4 Control; };
layout(std430, set=0, binding=12) writeonly buffer Table { uint Words[]; };
void main() {
	uint i = gl_GlobalInvocationID.x;
	uint base = i * 6u;
	Words[base] = Control.x - i;
	Words[base+1] = 3u;
	Words[base+2] = 1u;
	Words[base+3] = 0u;
	Words[base+4] = Control.y == 0u ? i*3u : 0u;
	Words[base+5] = Control.y * i;
})", EShaderStageType::Compute, "Indirect.Generate", Compute));
	REQUIRE(Compiler.CompileGlslToSpirv(R"(#version 450
layout(location=0) flat out uint Slot;
void main() {
	vec2 v[3] = vec2[3](vec2(-0.5,-1), vec2(0.5,-1), vec2(0,1));
	Slot = uint(gl_VertexIndex / 3 + gl_InstanceIndex);
	gl_Position = vec4(v[gl_VertexIndex % 3] + vec2(float(Slot)-0.5,0),0,1);
})", false, Vertex, "Indirect.Vertex"));
	REQUIRE(Compiler.CompileGlslToSpirv(R"(#version 450
layout(location=0) flat in uint Slot;
layout(location=0) out vec4 Result;
void main() { Result = Slot == 0u ? vec4(1,0,0,1) : vec4(0,1,0,1); })",
		true, Fragment, "Indirect.Fragment"));

	FRHIComputePipelineDesc CS{};
	CS.ComputeShader = FRHIShaderBytecode::FromSpirV(Compute);
	CS.Layout.UniformBindingCount = CS.Layout.StorageBufferBindingCount = 1;
	const auto Generate = R.CreateComputePipeline(CS);
	FRHIGraphicsPipelineDesc G{};
	G.Targets = {1, {F::R8G8B8A8_UNorm}};
	G.VertexShader = FRHIShaderBytecode::FromSpirV(Vertex);
	G.FragmentShader = FRHIShaderBytecode::FromSpirV(Fragment);
	G.CullMode = ERHICullMode::None;
	const auto Draw = R.CreateGraphicsPipeline(G);
	REQUIRE(Generate.IsValid() && Draw.IsValid());

	const std::uint32_t Count = (std::min)(Caps.MaxIndirectDrawCount, 2u);
	const std::array Control{Count, Caps.bDrawIndirectFirstInstance ? 1u : 0u, 0u, 0u};
	const std::array IndexData{0u, 1u, 2u};
	const FRHIDispatchIndirectCommand Groups{Count, 1, 1};
	const auto UniformStart = (std::max)(Caps.MinUniformBufferOffsetAlignment, std::uint64_t{16});
	const auto TableStart = (std::max)(Caps.MinStorageBufferOffsetAlignment, std::uint64_t{4});
	const auto Commands = TableStart + 4;
	const auto Color = R.CreateTexture({16, 16, 1, F::R8G8B8A8_UNorm, U::ColorAttachment | U::TransferSrc});
	const auto Options = R.CreateBuffer({UniformStart + sizeof(Control), B::Uniform, M::CpuToGpu});
	const auto Table = R.CreateBuffer({TableStart + 48, B::Storage | B::Indirect, M::GpuOnly});
	const auto Indices = R.CreateBuffer({sizeof(IndexData), B::Index, M::CpuToGpu});
	const auto Args = R.CreateBuffer({4 + sizeof(Groups), B::Indirect, M::CpuToGpu});
	REQUIRE(Color.IsValid() && Options.IsValid() && Table.IsValid() && Args.IsValid() && Indices.IsValid());
	REQUIRE(R.WriteHostBuffer(Options, std::as_bytes(std::span(Control)), UniformStart));
	REQUIRE(R.WriteHostBuffer(Indices, std::as_bytes(std::span(IndexData))));
	REQUIRE(R.WriteHostBuffer(Args, std::as_bytes(std::span(&Groups, 1)), 4));
	const auto Bind = [&](C& Q)
	{
		Q.BindComputePipeline(Generate);
		Q.BindUniformBuffer(0, Options, UniformStart);
		Q.BindStorageBuffer(0, Table, TableStart, 48);
	};
	REQUIRE(CheckRecording(R, false, [&](C& Q) { Bind(Q); Q.BindUniformBuffer(0, Options, UniformStart, 17); }));
	REQUIRE(CheckRecording(R, false, [&](C& Q) { Bind(Q); Q.BindStorageBuffer(0, Table, TableStart, 49); }));
	if (Caps.MinUniformBufferOffsetAlignment > 1)
		REQUIRE(CheckRecording(R, false, [&](C& Q) { Bind(Q); Q.BindUniformBuffer(0, Options, 1, 16); }));
	if (Caps.MinStorageBufferOffsetAlignment > 1)
		REQUIRE(CheckRecording(R, false, [&](C& Q) { Bind(Q); Q.BindStorageBuffer(0, Table, 1, 48); }));
	for (const auto Offset : {std::uint64_t{1}, std::uint64_t{8}, UINT64_MAX - 3})
		REQUIRE(CheckRecording(R, false, [&](C& Q) { Bind(Q); Q.DispatchIndirect(Args, Offset); }));
	REQUIRE(CheckRecording(R, false, [&](C& Q) { Bind(Q); Q.DispatchIndirect(Indices); }));
	for (std::size_t Axis = 0; Axis < 3; ++Axis)
	{
		std::array Dimensions{1u, 1u, 1u};
		Dimensions[Axis] = Caps.MaxComputeWorkGroupCount[Axis];
		const auto Record = [&](C& Q)
		{
			Bind(Q);
			Q.Dispatch(Dimensions[0], Dimensions[1], Dimensions[2]);
		};
		REQUIRE(CheckRecording(R, true, Record)); // Record only, never execute the limit.
		if (Dimensions[Axis] == UINT32_MAX) continue;
		++Dimensions[Axis];
		REQUIRE(CheckRecording(R, false, Record));
		Dimensions[(Axis + 1) % 3] = 0;
		REQUIRE(CheckRecording(R, false, Record)); // a zero axis must not hide an oversized one
	}

	const auto Begin = [&](C& Q)
	{
		Q.TransitionTexture(Color, T::Undefined, T::ColorAttachment);
		FRHIRenderingColorAttachment Attachment{Color, L::Clear};
		Q.BeginRendering({{16, 16}, {&Attachment, 1}});
		Q.BindPipeline(Draw);
		Q.BindIndexBuffer(Indices);
	};
	const auto Reject = [&](auto Issue)
	{
		return CheckRecording(R, false, [&](C& Q) { Begin(Q); Issue(Q); Q.EndRendering(); });
	};
	for (const auto Stride : {0u, 16u, 21u})
	{
		REQUIRE(Reject([&](C& Q) { Q.DrawIndexedIndirect(Table, Commands, 1, Stride); }));
		REQUIRE(Reject([&](C& Q) { Q.DrawIndexedIndirectCount(Table, Commands, Table, TableStart, 1, Stride); }));
	}
	REQUIRE(Reject([&](C& Q) { Q.DrawIndexedIndirect(Options, 0, 1); }));
	REQUIRE(Reject([&](C& Q) { Q.DrawIndexedIndirect(Table, Commands + 1, 1); }));
	REQUIRE(Reject([&](C& Q) { Q.DrawIndexedIndirect(Table, Commands + 28, 1); }));
	REQUIRE(Reject([&](C& Q) { Q.DrawIndexedIndirect(Table, UINT64_MAX - 3, 1); }));
	REQUIRE(Reject([&](C& Q) { Q.DrawIndexedIndirect(Table, Commands, UINT32_MAX, UINT32_MAX - 3); }));
	REQUIRE(Reject([&](C& Q) { Q.DrawIndexedIndirectCount(Table, Commands, Options, 0, 1); }));
	REQUIRE(Reject([&](C& Q) { Q.DrawIndexedIndirectCount(Table, Commands, Table, TableStart + 48, 1); }));
	REQUIRE(Reject([&](C& Q) { Q.DrawIndexedIndirectCount(Table, Commands, Table, 2, 1); }));
	REQUIRE(Reject([&](C& Q) { Q.DrawIndexedIndirectCount(Table, Commands, Table, TableStart, 2, 28); }));
	if (!Caps.bDrawIndirectCount)
		REQUIRE(Reject([&](C& Q) { Q.DrawIndexedIndirectCount(Table, Commands, Table, TableStart, 1); }));

	REQUIRE(R.BeginFrameSlot(0));
	auto* Q = R.AcquireCommandList(0, 0);
	REQUIRE(Q);
	Q->Begin();
	Bind(*Q);
	Q->DispatchIndirect(Args, 4);
	Q->BufferBarrier(Table, ERHIBufferState::StorageReadWrite, ERHIBufferState::IndirectRead);
	Begin(*Q);
	for (std::uint32_t Row = 0; Row < 2; ++Row)
	{
		Q->SetScissor(0, static_cast<std::int32_t>(Row) * 8, 16, 8);
		if (Caps.bDrawIndirectCount)
			Q->DrawIndexedIndirectCount(Table, Commands, Table, TableStart + (Count > 1 ? Row * 24 : 0), Count, 24);
		else
			Q->DrawIndexedIndirect(Table, Commands, Row == 0 ? Count : 1u, 24);
	}
	Q->EndRendering();
	Q->TransitionTexture(Color, T::ColorAttachment, T::TransferSrc);
	const auto Recording = Q->End();
	REQUIRE(Recording.Executable);
	const FRHISubmitBatch Batch{ERHIQueueType::Graphics, {&Recording.Handle, 1}};
	REQUIRE(R.SubmitBatches(0, {&Batch, 1}));
	std::vector<std::byte> Pixels;
	std::uint32_t W = 0, H = 0;
	REQUIRE(R.ReadbackTexture(Color, W, H, Pixels));
	REQUIRE(W == 16 && H == 16 && Pixels.size() == W * H * 4);
	for (const auto Y : {6u, 9u})
	{
		const auto Left = 4 * (Y * W + 4), Right = 4 * (Y * W + 12);
		REQUIRE(Pixels[Left] == std::byte{255} && Pixels[Left + 1] == std::byte{0});
		REQUIRE(Pixels[Right] == std::byte{0});
		REQUIRE(std::to_integer<int>(Pixels[Right + 1]) == (Y == 6 && Count == 2 ? 255 : 0));
	}
	R.DestroyResources({&Color, 1}, std::array{Options, Table, Args, Indices});
	R.DestroyComputePipeline(Generate);
	R.DestroyPipeline(Draw);
	return true;
}

bool CheckRawStages(IRHI& R, const IShaderCompiler& Compiler)
{
	const auto Errors = R.GetCounters().ValidationErrors;
	std::vector<std::uint32_t> Vertex, Fragment, Compute;
	REQUIRE(Compiler.CompileGlslToSpirv(R"(#version 450
void main() { gl_Position = vec4(0.0, 0.0, 0.0, 1.0); })", false, Vertex, "Stages.Vertex"));
	FRHIGraphicsPipelineDesc G{};
	G.Targets = {1, {ERHIFormat::R8G8B8A8_UNorm}};
	G.VertexShader = FRHIShaderBytecode::FromSpirV(Vertex);
	G.Targets.DepthFormat = F::Unknown;
	G.Layout.StorageBufferBindingCount = 1;
	G.Layout.StorageImageBindingCount = 1;
	const auto FragmentStage = [&](std::string_view Source, bool Supported)
	{
		REQUIRE(Compiler.CompileGlslToSpirv(Source, true, Fragment, "Stages.Fragment"));
		G.FragmentShader = FRHIShaderBytecode::FromSpirV(Fragment);
		const auto Pipeline = R.CreateGraphicsPipeline(G);
		REQUIRE(Pipeline.IsValid() == Supported);
		if (Supported) R.DestroyPipeline(Pipeline);
		return true;
	};
	REQUIRE(FragmentStage(R"(#version 450
layout(location=0) out vec4 Color;
layout(std430, set=0,binding=12) readonly buffer Data { vec4 A; vec4 B[]; };
layout(set=0,binding=20,rgba8) readonly uniform image2D InputImage;
void main() { Color = A + B[0] + imageLoad(InputImage, ivec2(0)); })", true));
	REQUIRE(FragmentStage(R"(#version 450
layout(location=0) out vec4 Color;
layout(std430,set=0,binding=12) buffer Data { vec4 A; vec4 B[]; };
void main() { B[0] = A; Color = A; })", false));
	REQUIRE(FragmentStage(R"(#version 450
layout(location=0) out vec4 Color;
layout(set=0,binding=20,rgba8) writeonly uniform image2D OutputImage;
void main() { Color = vec4(1.); imageStore(OutputImage, ivec2(0), Color); })", false));

	// One extended format that remains legal even without the whole-family feature.
	REQUIRE(Compiler.CompileGlslStageToSpirv(R"(#version 450
layout(local_size_x=1) in;
layout(set=0,binding=20,rg32ui) writeonly uniform uimage2D OutputImage;
void main() { imageStore(OutputImage, ivec2(0), uvec4(1)); })", EShaderStageType::Compute,
		"Stages.StorageFormat", Compute));
	FRHIComputePipelineDesc CS{};
	CS.ComputeShader = FRHIShaderBytecode::FromSpirV(Compute);
	CS.Layout.StorageImageBindingCount = 1;
	const auto ImagePipeline = R.CreateComputePipeline(CS);
	REQUIRE(ImagePipeline.IsValid());
	const auto Mismatch = R.CreateTexture({4, 4, 1, F::R32_UInt, U::Storage});
	REQUIRE(Mismatch.IsValid());
	REQUIRE(CheckRecording(R, false, [&](C& Q) {
		Q.BindComputePipeline(ImagePipeline);
		Q.BindStorageTexture(0, Mismatch);
	}));
	R.DestroyTexture(Mismatch);
	R.DestroyComputePipeline(ImagePipeline);

	// Fixed LocalSize without an overriding WorkgroupSize decoration.
	// Remove only that decoration to exercise this encoding independently
	// of the compiler's duplicate vector constant.
	std::size_t Local = 0;
	for (std::size_t I = 5; I < Compute.size();)
	{
		const auto Length = Compute[I] >> 16;
		const auto Op = Compute[I] & 0xffffu;
		REQUIRE(Length && Length <= Compute.size() - I);
		if (Op == 16 && Length == 6 && Compute[I + 2] == 17) Local = I + 3;
		if (Op == 71 && Length == 4 && Compute[I + 2] == 11 && Compute[I + 3] == 25)
		{
			Compute.erase(Compute.begin() + I, Compute.begin() + I + Length);
			continue;
		}
		I += Length;
	}
	REQUIRE(Local);
	CS.ComputeShader = FRHIShaderBytecode::FromSpirV(Compute);
	const auto Valid = R.CreateComputePipeline(CS);
	REQUIRE(Valid.IsValid());
	R.DestroyComputePipeline(Valid);
	for (std::size_t Dim = 0; Dim < 3; ++Dim)
	{
		const auto& Caps = R.GetCapabilities();
		const auto Limit = (std::min)(Caps.MaxComputeWorkGroupInvocations, Caps.MaxComputeWorkGroupSize[Dim]);
		REQUIRE(Limit && Limit < UINT32_MAX);
		Compute[Local + Dim] = Limit;
		const auto AtLimit = R.CreateComputePipeline(CS);
		REQUIRE(AtLimit.IsValid());
		R.DestroyComputePipeline(AtLimit);
		for (auto Invalid : {0u, Limit + 1})
		{
			Compute[Local + Dim] = Invalid;
			REQUIRE(!R.CreateComputePipeline(CS).IsValid());
		}
		Compute[Local + Dim] = 1;
	}
	Compute[Local] = Compute[Local + 1] = 65536;
	REQUIRE(!R.CreateComputePipeline(CS).IsValid());

	// No staging copy on this path. The only synchronization before the
	// mapped read is observing this very submission's queue point.
	for (const bool Address : {false, true})
	{
		if (Address && !R.GetCapabilities().bBufferDeviceAddress) continue;
		const auto Source = Address ? R"(#version 450
#extension GL_EXT_buffer_reference : require
layout(local_size_x=1) in;
layout(buffer_reference, std430, buffer_reference_align=4) buffer Data { uint Value; };
layout(push_constant) uniform Push { Data Target; };
void main() { Target.Value = 1234u; })" : R"(#version 450
layout(local_size_x=1) in;
layout(std430,set=0,binding=12) writeonly buffer Data { uint Value; };
void main() { Value = 1234u; })";
		REQUIRE(Compiler.CompileGlslStageToSpirv(Source, EShaderStageType::Compute, "Stages.Readback", Compute));
		CS.ComputeShader = FRHIShaderBytecode::FromSpirV(Compute);
		CS.Layout = {};
		if (Address) CS.Layout.PushConstantBytes = sizeof(std::uint64_t);
		else CS.Layout.StorageBufferBindingCount = 1;
		const auto Pipeline = R.CreateComputePipeline(CS);
		const auto Output = R.CreateBuffer({4, Address ? B::Storage | B::DeviceAddress : B::Storage, M::GpuToCpu});
		REQUIRE(Pipeline.IsValid() && Output.IsValid());
		auto* List = R.AcquireAsyncComputeCommandList();
		REQUIRE(List);
		List->Begin();
		List->BindComputePipeline(Pipeline);
		if (Address)
		{
			const auto Location = R.GetBufferDeviceAddress(Output);
			REQUIRE(Location);
			List->PushConstants(0, std::as_bytes(std::span(&Location, 1)));
		}
		else List->BindStorageBuffer(0, Output);
		List->Dispatch(1);
		const auto Recording = List->End();
		FRHIQueuePoint Point{};
		REQUIRE(Recording.Executable && R.SubmitAsyncCompute(Recording.Handle, Point));
		const auto Until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!R.IsQueuePointComplete(Point))
			REQUIRE(R.GetDeviceFault() == ERHIDeviceFault::None && std::chrono::steady_clock::now() < Until);
		std::uint32_t Value = 0;
		const auto Before = R.GetCounters().Readbacks;
		REQUIRE(R.ReadbackBuffer(Output, std::as_writable_bytes(std::span(&Value, 1))));
		REQUIRE(R.GetCounters().Readbacks == Before && Value == 1234);
		R.DestroyBuffer(Output);
		R.DestroyComputePipeline(Pipeline);
	}
	REQUIRE(R.WaitIdle() && R.GetCounters().ValidationErrors == Errors);
	return true;
}

bool CheckDepth(IRHI& R, const IShaderCompiler& Compiler, F Format)
{
	std::vector<std::uint32_t> Vert, Frag, Compute;
	REQUIRE(Compiler.CompileGlslToSpirv(R"(#version 450
void main(){
    vec2 p = vec2((gl_VertexIndex << 1)&2, gl_VertexIndex & 2);
    gl_Position = vec4(p*2.0-1.0, 0.0, 1.0);
})", false, Vert, "Validation.Vertex"));
	REQUIRE(Compiler.CompileGlslToSpirv(R"(#version 450
layout(set=0,binding=4) uniform sampler2D src;
layout(location=0) out vec4 color;
void main(){color = vec4(texture(src, vec2(0.5)).rrr, 1.0);})", true, Frag, "Validation.Fragment"));
	REQUIRE(Compiler.CompileGlslStageToSpirv(R"(#version 450
layout(local_size_x=1) in;
layout(set=0,binding=4) uniform sampler2D src;
layout(std430,set=0,binding=12) buffer Result { uint data; };
void main(){data = uint(round(texelFetch(src,ivec2(8),0).r*255.0));})", EShaderStageType::Compute, "Validation.Compute", Compute));
	FRHIGraphicsPipelineDesc Desc{};
	Desc.Targets = {1, {ERHIFormat::R8G8B8A8_UNorm}};
	Desc.VertexShader = FRHIShaderBytecode::FromSpirV(Vert);
	Desc.FragmentShader = FRHIShaderBytecode::FromSpirV(Frag);
	Desc.Layout.SampledTextureBindingCount = 1;
	Desc.bDepthWrite = false;
	Desc.bDepthTest = false;
	Desc.CullMode = ERHICullMode::None;
	Desc.Targets.DepthFormat = F::Unknown;
	Desc.Layout.StorageBufferBindingCount = KMaxStorageBufferBindings + 1;
	REQUIRE(!R.CreateGraphicsPipeline(Desc).IsValid());
	Desc.Layout.StorageBufferBindingCount = 0;
	const auto Plain = R.CreateGraphicsPipeline(Desc);
	Desc.Targets.DepthFormat = Format;
	Desc.bDepthTest = true;
	Desc.DepthCompareOp = ERHICompareOp::Always;
	const auto ReadOnly = R.CreateGraphicsPipeline(Desc);
	FRHIComputePipelineDesc ComputeDesc{};
	ComputeDesc.ComputeShader = FRHIShaderBytecode::FromSpirV(Compute);
	ComputeDesc.Layout.SampledTextureBindingCount = ComputeDesc.Layout.StorageBufferBindingCount = 1;
	ComputeDesc.Layout.StorageImageBindingCount = KMaxStorageImageBindings + 1;
	REQUIRE(!R.CreateComputePipeline(ComputeDesc).IsValid());
	ComputeDesc.Layout.StorageImageBindingCount = 0;
	const auto Sample = R.CreateComputePipeline(ComputeDesc);
	const auto Depth = R.CreateTexture({16, 16, 1, Format, U::DepthStencilAttachment | U::Sampled});
	const auto Color = R.CreateTexture({16, 16, 1, F::R8G8B8A8_UNorm, U::ColorAttachment | U::TransferSrc});
	const auto Output = R.CreateBuffer({4, B::Storage | B::TransferSrc, M::GpuOnly});
	REQUIRE(Depth.IsValid() && Color.IsValid() && Output.IsValid());
	REQUIRE(Plain.IsValid() && ReadOnly.IsValid() && Sample.IsValid());
	const auto Integer = R.CreateTexture({4, 4, 1, F::R32_UInt, U::Sampled});
	REQUIRE(Integer.IsValid());
	for (const auto Sampler : {ERHISamplerType::LinearClamp, ERHISamplerType::LinearRepeatAniso,
		ERHISamplerType::NearestClamp})
	{
		const bool Supported = Sampler == ERHISamplerType::NearestClamp;
		REQUIRE(CheckRecording(R, Supported, [&](C& Q) {
			Q.BindPipeline(Plain);
			Q.BindSampledTexture(0, Integer, Sampler);
		}));
		if (R.GetCapabilities().bBindless)
		{
			const auto Slot = R.RegisterBindlessTexture(Integer, Sampler);
			REQUIRE((Slot != KInvalidBindlessIndex) == Supported);
			if (Supported) R.UnregisterBindlessTexture(Slot);
		}
	}
	R.DestroyTexture(Integer);
	REQUIRE(CheckRecording(R, false, [&](C& Q) {
		Q.BindComputePipeline(Sample);
		Q.BindStorageBuffer(0, Output); // sampled texture missing
		Q.Dispatch(1);
	}));
	REQUIRE(CheckRecording(R, false, [&](C& Q) {
		Q.TransitionTexture(Color, T::Undefined, T::ColorAttachment);
		FRHIRenderingColorAttachment A{Color, L::Clear};
		Q.BeginRendering({{16, 16}, {&A, 1}});
		Q.BindPipeline(Plain); // sampled texture missing from the fragment stage
		Q.Draw(3);
		Q.EndRendering();
	}));
	FRHIComputePipelineHandle Bindless{};
	std::uint32_t Index = KInvalidBindlessIndex;
	if (R.GetCapabilities().bBindless)
	{
		Index = R.RegisterBindlessTexture(Depth, ERHISamplerType::NearestClamp);
		REQUIRE(Index != KInvalidBindlessIndex);
		std::vector<std::uint32_t> Code;
		REQUIRE(Compiler.CompileGlslStageToSpirv(R"(#version 450
#extension GL_EXT_nonuniform_qualifier : require
layout(local_size_x=1) in;
layout(set=1,binding=0) uniform sampler2D src[];
layout(push_constant) uniform Push { uint idx; };
layout(std430,set=0,binding=12) buffer Result { uint data; };
void main(){data = uint(round(texelFetch(src[nonuniformEXT(idx)],ivec2(8),0).r*255.0));})",
			EShaderStageType::Compute, "Validation.BindlessDepth", Code));
		ComputeDesc.ComputeShader = FRHIShaderBytecode::FromSpirV(Code);
		ComputeDesc.Layout.SampledTextureBindingCount = 0;
		ComputeDesc.Layout.PushConstantBytes = sizeof(Index);
		ComputeDesc.Layout.bUseBindless = true;
		Bindless = R.CreateComputePipeline(ComputeDesc);
		REQUIRE(Bindless.IsValid());
	}
	if (R.GetCapabilities().SupportedSampleCountsMask & 4)
	{
		FRHIResourceInspectStats Before{}, After{};
		R.GetResourceInspectStats(Before);
		FRHITextureDesc Target{16, 16};
		Target.SampleCount = ERHISampleCount::Count4;
		const auto MSAA = R.CreateTexture(Target);
		R.GetResourceInspectStats(After);
		REQUIRE(MSAA.IsValid() && After.LiveTextureEstBytes - Before.LiveTextureEstBytes == 16 * 16 * 4 * 4);
		REQUIRE(CheckRecording(R, false, [&](C& Q) {
			Q.TransitionTexture(MSAA, T::Undefined, T::ColorAttachment);
			Q.TransitionTexture(Depth, T::Undefined, T::ShaderRead);
			FRHIRenderingColorAttachment A{MSAA, L::Clear};
			Q.BeginRendering({{16, 16}, {&A, 1}});
			Q.BindPipeline(Plain);
			Q.BindSampledTexture(0, Depth, ERHISamplerType::NearestClamp);
			Q.Draw(3);
			Q.EndRendering();
		}));
		R.DestroyTexture(MSAA);
	}

	// The layout transition and descriptor binding are deliberately on separate lists.
	// Re-read the same image after the read-only attachment pass to verify preservation.
	T Previous = T::Undefined;
	for (int Pass = 0; Pass < (Bindless.IsValid() ? 4 : 3); ++Pass)
	{
		const bool Attached = Pass == 1;
		REQUIRE(R.BeginFrameSlot(0));
		auto* Setup = R.AcquireCommandList(0, 0);
		auto* Draw = R.AcquireCommandList(0, 0);
		REQUIRE(Setup && Draw);
		Setup->Begin();
		FRHIRenderingDepthAttachment D{Depth, L::Clear};
		if (Previous == T::Undefined)
		{
			D.ClearDepth = 0.5f;
			Setup->TransitionTexture(Depth, T::Undefined, T::DepthStencilAttachment);
			Setup->BeginRendering({{16, 16}, {}, &D});
			Setup->EndRendering();
			Previous = T::DepthStencilAttachment;
		}
		const auto Next = Attached ? T::DepthReadOnly : T::ShaderRead;
		Setup->TransitionTexture(Depth, Previous, Next);
		const auto SetupResult = Setup->End();
		REQUIRE(SetupResult.Executable);
		Draw->Begin();
		Draw->TransitionTexture(Color, T::Undefined, T::ColorAttachment);
		FRHIRenderingColorAttachment A{Color, L::Clear};
		D.bReadOnly = true;
		D.LoadOp = L::Load;
		Draw->BeginRendering({{16, 16}, {&A, 1}, Attached ? &D : nullptr});
		if (Attached && Draw->GetRecordingResult().Error == ERHIRecordingError::Unsupported)
		{
			REQUIRE(!R.GetCapabilities().bNativeRenderingScopes);
			const auto DrawResult = Draw->End();
			REQUIRE(!DrawResult.Executable);
			continue; // Legacy backend has no non-writing store op. Neither list was submitted.
		}
		Previous = Next;
		Draw->BindPipeline(Attached ? ReadOnly : Plain);
		Draw->BindSampledTexture(0, Depth, ERHISamplerType::NearestClamp);
		Draw->Draw(3);
		Draw->EndRendering();
		Draw->TransitionTexture(Color, T::ColorAttachment, T::TransferSrc);
		if (Pass == 3)
		{
			Draw->BindComputePipeline(Bindless);
			Draw->PushConstants(0, std::as_bytes(std::span(&Index, 1)));
		}
		else
		{
			Draw->BindComputePipeline(Sample);
			Draw->BindSampledTexture(0, Depth, ERHISamplerType::NearestClamp);
		}
		Draw->BindStorageBuffer(0, Output);
		Draw->Dispatch(1);
		const auto DrawResult = Draw->End();
		REQUIRE(DrawResult.Executable);
		const std::array Handles{SetupResult.Handle, DrawResult.Handle};
		const FRHISubmitBatch Batch{ERHIQueueType::Graphics, Handles};
		REQUIRE(R.SubmitBatches(0, {&Batch, 1}));
		std::vector<std::byte> Pixels;
		std::uint32_t W = 0, H = 0, Value = 0;
		REQUIRE(R.ReadbackTexture(Color, W, H, Pixels));
		REQUIRE(W == 16 && H == 16 && Pixels.size() == W * H * 4);
		REQUIRE(R.ReadbackBuffer(Output, std::as_writable_bytes(std::span(&Value, 1))));
		const auto Pixel = std::to_integer<unsigned>(Pixels[0]);
		REQUIRE(Pixel >= 127 && Pixel <= 128 && Value >= 127 && Value <= 128);
		REQUIRE(R.GetCounters().ValidationErrors == 0 && R.WaitIdle());
	}

	R.DestroyPipeline(Plain);
	R.DestroyPipeline(ReadOnly);
	if (Bindless.IsValid())
	{
		R.UnregisterBindlessTexture(Index);
		R.DestroyComputePipeline(Bindless);
	}
	R.DestroyComputePipeline(Sample);
	const std::array Textures{Depth, Color};
	R.DestroyResources(Textures, {&Output, 1});
	return true;
}

bool CheckRetirement(IRHI& R)
{
	FRHIDeferredDestroyQueue Queue(0);
	const auto Epoch = R.GetCompletedFrameEpoch();
	REQUIRE(Epoch != 0);
	const FRHIBufferDesc Desc{64, B::TransferDst, M::GpuOnly};
	for (unsigned I = 0; I < 1025; ++I)
	{
		const auto Buffer = R.CreateBuffer(Desc);
		REQUIRE(Buffer.IsValid());
		Queue.EnqueueBuffer(Buffer, Epoch + I % 2, R);
	}
	Queue.SetDelayFrames(UINT64_MAX);
	const auto Last = R.CreateTexture({4, 4});
	REQUIRE(Last.IsValid());
	Queue.EnqueueTexture(Last, 0, R);
	REQUIRE(Queue.Flush(R) == 513 && Queue.GetPendingCount() == 513);
	const auto Pending = Queue.GetPendingEntries();
	for (std::size_t I = 0; I < 512; ++I) REQUIRE(Pending[I].WaitEpoch == Epoch + 1);
	REQUIRE(Pending.back().SubmitEpoch == Epoch && Pending.back().WaitEpoch == UINT64_MAX);
	REQUIRE(R.BeginFrameSlot(0) && R.SubmitBatches(0, {}) && R.WaitIdle());
	REQUIRE(Queue.Flush(R) == 512 && Queue.FlushAllAfterWaitIdle(R) == 1 && Queue.IsEmpty());
	FRHIResourceInspectStats Stats{};
	R.GetResourceInspectStats(Stats);
	REQUIRE(Stats.BufferCreates == Stats.BufferDestroys && Stats.TextureCreates == Stats.TextureDestroys);
	return true;
}

bool CheckWindow(IRHI& R)
{
	auto Window = GetWindow();
	REQUIRE(Window);
	std::error_code Error;
	FWindowDesc Desc{};
	Desc.Title = "RHI validation";
	Desc.Width = 240;
	Desc.Height = 160;
	Desc.bVisible = true;
	const auto Id = Window->CreateWindow(Desc, Error);
	if (!Id)
	{
		std::puts("No window available, skipped surface checks");
		return true;
	}
	FRHIInitDesc Init{};
	Init.FramesInFlight = 2;
	REQUIRE(Window->AcquireSurface(Id, Init.Surface, Error));
	const auto Pump = [&](auto Ready)
	{
		const auto Until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		std::vector<HAL::FWindowEvent> Events;
		do
		{
			if (!Window->PollEvents(Events, Error) || Error) return false;
			if (Ready()) return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		} while (std::chrono::steady_clock::now() < Until);
		return false;
	};
	REQUIRE(Pump([&] { return Init.Surface.GetState().CanPresent(); }));
	REQUIRE(R.Initialize(std::move(Init)) && R.HasPresentationSurface());
	REQUIRE(!R.AttachSurface({}) && R.HasPresentationSurface());
	// A rejected candidate belongs to a different live window. It must be
	// immediately destroyable without flushing the RHI or retrying later.
	const auto Other = Window->CreateWindow(Desc, Error);
	REQUIRE(Other && Other != Id);
	HAL::FWindowSurface Candidate;
	REQUIRE(Window->AcquireSurface(Other, Candidate, Error));
	REQUIRE(!R.AttachSurface(std::move(Candidate)) && !Candidate && R.HasPresentationSurface());
	REQUIRE(Window->DestroyWindow(Other, Error) && !Error);
	R.SetVSync(false);
	REQUIRE(R.DetachSurface() == ERHISurfaceStatus::Detached);
	REQUIRE(!R.HasPresentationSurface());
	HAL::FWindowSurface Restored;
	REQUIRE(Window->AcquireSurface(Id, Restored, Error));
	REQUIRE(R.AttachSurface(std::move(Restored)) && R.HasPresentationSurface());
	R.SetVSync(true);
	REQUIRE(R.Resize(0, 0) && R.BeginFrameSlot(0));
	REQUIRE(R.GetSwapchainExtent().Width == 0 && !R.AcquireSwapchainTexture(0).IsValid());
	REQUIRE(R.GetSwapchainInfo().Surface == ERHISurfaceStatus::Attached);
	REQUIRE(R.Resize(240, 160) && R.BeginFrameSlot(0) && R.BeginFrameSlot(1));
	const auto First = R.AcquireSwapchainTexture(0);
	REQUIRE(First.IsValid() && First == R.AcquireSwapchainTexture(0));
	REQUIRE(!R.AttachSurface({}) && R.HasPresentationSurface());
	const auto Second = R.AcquireSwapchainTexture(1); // A platform may have only one image available.
	REQUIRE(!Window->DestroyWindow(Id, Error) && Error == std::errc::operation_in_progress);
	REQUIRE(Pump([&] { return !R.HasPresentationSurface(); }));
	REQUIRE(R.DetachSurface() == ERHISurfaceStatus::Detaching);
	REQUIRE(!R.HasPresentationSurface() && !R.AcquireSwapchainTexture(0).IsValid() && !R.AcquireSwapchainTexture(1).IsValid());
	R.ReleaseSwapchainTexture(0);
	if (Second.IsValid())
	{
		REQUIRE(!Window->DestroyWindow(Id, Error) && Error == std::errc::operation_in_progress);
		R.ReleaseSwapchainTexture(1);
	}
	REQUIRE(Window->DestroyWindow(Id, Error) && !Error);
	REQUIRE(R.GetSwapchainInfo().Surface == ERHISurfaceStatus::Detached);
	REQUIRE(R.WaitIdle() && !R.GetCounters().ValidationErrors);
	R.ShutdownDevice();
	REQUIRE(!R.IsInitialized() && !R.GetFramesInFlight() && !R.GetParallelWorkerSlots() && !R.IsSlotComplete(0));
	return true;
}

class FRHIValidationTests final : public FEngineBase
{
	int OnRun() override
	{
		auto Device = GetRHI();
		auto Compiler = GetShaderCompiler();
		auto Config = GetCVarRegistry();
		if (!Device || !Compiler || !Config) return 1;
		auto* Fallback = Config->Find("r.RHI.ForceRenderPassFallback");
		auto* LegacySync = Config->Find("r.RHI.ForceLegacySync");
		auto* DisableCount = Config->Find("r.RHI.DisableDrawIndirectCount");
		if (!Fallback || !LegacySync || !DisableCount) return 1;
		auto& R = *Device;
		for (int Legacy : {0, 1})
		{
			if (!Fallback->SetInt(Legacy) || !LegacySync->SetInt(Legacy)
				|| !DisableCount->SetInt(Legacy) || !R.Initialize({})) return 1;
			if (Legacy && R.GetCapabilities().bDrawIndirectCount) return 1;
			if (!CheckAddresses(R) || !CheckCommands(R) || !CheckIntegerClears(R) || !CheckParameterCommands(R, *Compiler)
				|| !CheckIndirect(R, *Compiler) || !CheckRawStages(R, *Compiler)
				|| !CheckDepth(R, *Compiler, F::D32_SFloat)
				|| !CheckDepth(R, *Compiler, F::D24_UNorm_S8_UInt)
				|| !CheckRetirement(R) || R.GetCounters().ValidationErrors) return 1;
			R.ShutdownDevice();
			if (R.IsInitialized() || R.GetCounters().ValidationErrors) return 1;
		}
		return DisableCount->SetInt(0) && CheckWindow(R) ? 0 : 1;
	}
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FRHIValidationTests)
