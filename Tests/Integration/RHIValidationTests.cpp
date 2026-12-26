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

#define REQUIRE(X) do { if (!(X)) { std::fprintf(stderr, "RHI validation failed at %d: %s\n", __LINE__, #X); return false; } } while (false)

bool CheckRecording(IRHI& R, bool Valid, auto Record)
{
	const auto Errors = R.GetValidationErrorCount();
	REQUIRE(R.BeginFrameSlot(0));
	auto* List = R.AcquireCommandList(0, 0);
	REQUIRE(List);
	List->Begin();
	Record(*List);
	List->End();
	REQUIRE(List->IsExecutable() == Valid);
	REQUIRE((List->GetRecordingError() == ERHIRecordingError::None) == Valid);
	REQUIRE(R.GetValidationErrorCount() == Errors);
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
	Q->End();
	REQUIRE(Q->IsExecutable());
	const auto Handle = Q->GetHandle();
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
		const auto Reads = R.GetReadbackCount();
		std::array<std::uint32_t, 64> Result{};
		REQUIRE(R.ReadbackBuffer(Host, std::as_writable_bytes(std::span(Result))) == Transfer);
		REQUIRE(R.GetReadbackCount() == Reads + (Transfer ? 1 : 0));
		if (Transfer) REQUIRE(Result == Out);
		R.DestroyBuffer(Host);
	}
	const std::array Textures{Color, Depth, Src, Dst};
	R.DestroyResources(Textures, {&Buffer, 1});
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
	Desc.VertexShader = FRHIShaderBytecode::FromSpirV(Vert);
	Desc.FragmentShader = FRHIShaderBytecode::FromSpirV(Frag);
	Desc.SampledTextureBindingCount = 1;
	Desc.bDepthWrite = false;
	Desc.bDepthTest = false;
	Desc.CullMode = ERHICullMode::None;
	Desc.DepthFormat = F::Unknown;
	Desc.StorageBufferBindingCount = KMaxStorageBufferBindings + 1;
	REQUIRE(!R.CreateGraphicsPipeline(Desc).IsValid());
	Desc.StorageBufferBindingCount = 0;
	const auto Plain = R.CreateGraphicsPipeline(Desc);
	Desc.DepthFormat = Format;
	Desc.bDepthTest = true;
	Desc.DepthCompareOp = ERHICompareOp::Always;
	const auto ReadOnly = R.CreateGraphicsPipeline(Desc);
	FRHIComputePipelineDesc ComputeDesc{};
	ComputeDesc.ComputeShader = FRHIShaderBytecode::FromSpirV(Compute);
	ComputeDesc.SampledTextureBindingCount = ComputeDesc.StorageBufferBindingCount = 1;
	ComputeDesc.StorageImageBindingCount = KMaxStorageImageBindings + 1;
	REQUIRE(!R.CreateComputePipeline(ComputeDesc).IsValid());
	ComputeDesc.StorageImageBindingCount = 0;
	const auto Sample = R.CreateComputePipeline(ComputeDesc);
	const auto Depth = R.CreateTexture({16, 16, 1, Format, U::DepthStencilAttachment | U::Sampled});
	const auto Color = R.CreateTexture({16, 16, 1, F::R8G8B8A8_UNorm, U::ColorAttachment | U::TransferSrc});
	const auto Output = R.CreateBuffer({4, B::Storage | B::TransferSrc, M::GpuOnly});
	REQUIRE(Depth.IsValid() && Color.IsValid() && Output.IsValid());
	REQUIRE(Plain.IsValid() && ReadOnly.IsValid() && Sample.IsValid());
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
		ComputeDesc.SampledTextureBindingCount = 0;
		ComputeDesc.PushConstantBytes = sizeof(Index);
		ComputeDesc.bUseBindless = true;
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
		Setup->End();
		REQUIRE(Setup->IsExecutable());
		Draw->Begin();
		Draw->TransitionTexture(Color, T::Undefined, T::ColorAttachment);
		FRHIRenderingColorAttachment A{Color, L::Clear};
		D.bReadOnly = true;
		D.LoadOp = L::Load;
		Draw->BeginRendering({{16, 16}, {&A, 1}, Attached ? &D : nullptr});
		if (Attached && Draw->GetRecordingError() == ERHIRecordingError::Unsupported)
		{
			REQUIRE(!R.GetCapabilities().bNativeRenderingScopes);
			Draw->End();
			REQUIRE(!Draw->IsExecutable());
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
			Draw->PushComputeConstants(Bindless, 0, sizeof(Index), &Index);
		}
		else
		{
			Draw->BindComputePipeline(Sample);
			Draw->BindSampledTexture(0, Depth, ERHISamplerType::NearestClamp);
		}
		Draw->BindStorageBuffer(0, Output);
		Draw->Dispatch(1);
		Draw->End();
		REQUIRE(Draw->IsExecutable());
		const std::array Handles{Setup->GetHandle(), Draw->GetHandle()};
		const FRHISubmitBatch Batch{ERHIQueueType::Graphics, Handles};
		REQUIRE(R.SubmitBatches(0, {&Batch, 1}));
		std::vector<std::byte> Pixels;
		std::uint32_t W = 0, H = 0, Value = 0;
		REQUIRE(R.ReadbackTexture(Color, W, H, Pixels));
		REQUIRE(W == 16 && H == 16 && Pixels.size() == W * H * 4);
		REQUIRE(R.ReadbackBuffer(Output, std::as_writable_bytes(std::span(&Value, 1))));
		const auto Pixel = std::to_integer<unsigned>(Pixels[0]);
		REQUIRE(Pixel >= 127 && Pixel <= 128 && Value >= 127 && Value <= 128);
		REQUIRE(R.GetValidationErrorCount() == 0 && R.WaitIdle());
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
	Queue.EnqueueTexture(Last, Epoch, R);
	REQUIRE(Queue.Flush(R) == 513 && Queue.GetPendingCount() == 513);
	const auto Pending = Queue.GetPendingEntries();
	for (std::size_t I = 0; I < 512; ++I) REQUIRE(Pending[I].WaitEpoch == Epoch + 1);
	REQUIRE(Pending.back().WaitEpoch == UINT64_MAX);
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
	REQUIRE(R.Resize(0, 0) && R.BeginFrameSlot(0));
	REQUIRE(R.GetSwapchainExtent().Width == 0 && !R.AcquireSwapchainTexture(0).IsValid());
	REQUIRE(R.Resize(240, 160) && R.BeginFrameSlot(0) && R.BeginFrameSlot(1));
	const auto First = R.AcquireSwapchainTexture(0);
	REQUIRE(First.IsValid() && First == R.AcquireSwapchainTexture(0));
	const auto Second = R.AcquireSwapchainTexture(1); // A platform may have only one image available.
	REQUIRE(!Window->DestroyWindow(Id, Error) && Error == std::errc::operation_in_progress);
	REQUIRE(Pump([&] { return !R.HasPresentationSurface(); }));
	REQUIRE(R.IsHeadless() && !R.AcquireSwapchainTexture(0).IsValid() && !R.AcquireSwapchainTexture(1).IsValid());
	R.ReleaseSwapchainTexture(0);
	if (Second.IsValid())
	{
		REQUIRE(!Window->DestroyWindow(Id, Error) && Error == std::errc::operation_in_progress);
		R.ReleaseSwapchainTexture(1);
	}
	REQUIRE(Window->DestroyWindow(Id, Error) && !Error);
	REQUIRE(R.WaitIdle() && !R.GetValidationErrorCount());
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
		if (!Fallback || !LegacySync) return 1;
		auto& R = *Device;
		for (int Legacy : {0, 1})
		{
			if (!Fallback->SetInt(Legacy) || !LegacySync->SetInt(Legacy) || !R.Initialize({})) return 1;
			if (!CheckCommands(R) || !CheckDepth(R, *Compiler, F::D32_SFloat)
				|| !CheckDepth(R, *Compiler, F::D24_UNorm_S8_UInt)
				|| !CheckRetirement(R) || R.GetValidationErrorCount()) return 1;
			R.ShutdownDevice();
			if (R.IsInitialized() || R.GetValidationErrorCount()) return 1;
		}
		return CheckWindow(R) ? 0 : 1;
	}
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FRHIValidationTests)
