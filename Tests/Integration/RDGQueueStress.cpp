// Copyright (c) 2026 Maho Engine contributors.
// Headless real-device queue stress. Synchronization validation is enabled for this test only.
#include <EntryPoint.h>
#include <Config/IConfig.h>
#include <RDG/IRDG.h>
#include <RHI/IRHI.h>
#include <ShaderCompiler/IShaderCompiler.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using Clock = std::chrono::steady_clock;
using Bits = ERDGPassFlags;
using Buf = ERHIBufferState;
using Tex = ERHITextureState;
using BUsage = ERHIBufferUsage;
using TUsage = ERHITextureUsage;
constexpr unsigned Edge = 64;
constexpr unsigned Words = Edge * Edge;
constexpr unsigned Bytes = Words * sizeof(std::uint32_t);
constexpr auto Transfer = BUsage::TransferSrc | BUsage::TransferDst;

#define REQUIRE(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

struct FOutput
{
	IRHI& Rhi;
	FRHIBufferDesc Desc{};
	FRHIBufferHandle Handle{};

	explicit FOutput(IRHI& Device, unsigned Count = 1) : Rhi(Device)
	{
		Desc.SizeBytes = Count * Bytes;
		Desc.Usage = Transfer;
		Handle = Rhi.CreateBuffer(Desc);
		REQUIRE(Handle.IsValid());
	}
	~FOutput() { Rhi.DestroyBuffer(Handle); }
	FOutput(const FOutput&) = delete;
	FOutput& operator=(const FOutput&) = delete;

	FRDGBufferHandle Import(FRDGBuilder& Graph, const char* Name) const
	{
		const auto Result = Graph.ImportExternalBuffer(Name, Handle, Desc, Buf::Undefined);
		REQUIRE(Result.IsValid());
		return Result;
	}

	unsigned Mismatches(auto Expected) const
	{
		std::vector<std::uint32_t> Data(Desc.SizeBytes / 4);
		REQUIRE(Rhi.ReadbackBuffer(Handle, std::as_writable_bytes(std::span(Data))));
		unsigned Bad = 0;
		for (unsigned I = 0; I < Data.size(); ++I)
		{
			if (Data[I] != Expected(I))
			{
				if (!Bad) std::printf("first divergence at %u: %08x vs %08x\n", I, Data[I], Expected(I));
				++Bad;
			}
		}
		return Bad;
	}
};

void Fill(FRDGBuilder& Graph, FRDGBufferHandle B, unsigned Value, Bits Flags)
{
	REQUIRE(Graph.AddPass("Fill", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
	{
		REQUIRE(P.WriteBuffer(B, Buf::TransferDst));
		return [=](const FRDGPassContext& C)
		{
			C.CommandList.FillBuffer(C.GetRHIBuffer(B), 0, Bytes, Value);
		};
	}, Flags));
}

void Copy(FRDGBuilder& Graph, FRDGBufferHandle Source, FRDGBufferHandle Out, unsigned Slice, Bits Flags)
{
	REQUIRE(Graph.AddPass("Copy", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
	{
		REQUIRE(P.ReadBuffer(Source, Buf::TransferSrc));
		REQUIRE(P.WriteBuffer(Out, Buf::TransferDst));
		return [=](const FRDGPassContext& C)
		{
			C.CommandList.CopyBuffer(C.GetRHIBuffer(Source), C.GetRHIBuffer(Out), Bytes, 0, Slice * Bytes);
		};
	}, Flags));
}

struct FRun
{
	IRHI& Device;
	IRDGService& RDG;
	FTaskSystem& Tasks;
	std::uint64_t& Tick;
	std::uint64_t Errors = 0;
	std::uint64_t Failures = 0;

	FRDGBuilder Begin()
	{
		(void)Tasks.Advance(Tick++);
		FRDGBuilder Graph(RDG, Tasks);
		REQUIRE(Graph);
		return Graph;
	}

	FRDGGraphInspectSnapshot Submit(FRDGBuilder& Graph)
	{
		const auto GraphId = Graph.GetGraphId();
		REQUIRE(Graph.Execute());
		REQUIRE(RDG.GetLastSubmitTaskHandle().IsValid());
		Tasks.Wait(RDG.GetLastSubmitTaskHandle());
		REQUIRE(RDG.LastSubmitSucceeded());
		REQUIRE(Device.WaitIdle());
		FRDGGraphInspectSnapshot Snapshot;
		REQUIRE(RDG.GetLastCompiledGraphSnapshot(Snapshot) && Snapshot.GraphId == GraphId);
		return Snapshot;
	}

	void Report(const char* Name, const FRDGGraphInspectSnapshot& Snap, unsigned Bad,
		Clock::time_point Start, bool Trace = false)
	{
		const auto& Stats = Snap.Stats;
		const auto& Caps = Device.GetCapabilities();
		REQUIRE((Stats.AsyncComputePassCount != 0) ==
			Caps.bSupportsAsyncComputeBatches);
		unsigned Image = 0, Buffer = 0, Alias = 0, Edges = 0;
		for (const auto& P : Snap.Passes)
		{
			Image += P.ImageBarrierCount;
			Buffer += P.BufferBarrierCount;
			Alias += P.bNeedsAliasingBarrier;
			Edges += static_cast<unsigned>(P.Dependencies.size());
			if (Trace)
			{
				std::printf("  [%u] %s %s batch=%u image=%u buffer=%u deps=", P.DeclaredIndex, P.Name.c_str(),
					P.Queue == ERHIQueueType::Graphics ? "G" : "C", P.BatchIndex, P.ImageBarrierCount, P.BufferBarrierCount);
				for (auto I : P.Dependencies) std::printf("%u,", I);
				std::puts("");
			}
		}
		const auto Now = Device.GetValidationErrorCount();
		std::printf("case=%s executed=%u/%u async=%u batches=%u edges=%u I/B/A=%u/%u/%u heap=%llu/%llu "
			"mismatches=%u errors=%llu elapsed=%.2fms\n", Name, Stats.ExecutedPassCount, Stats.DeclaredPassCount,
			Stats.AsyncComputePassCount, Stats.SubmitBatchCount, Edges, Image, Buffer, Alias,
			static_cast<unsigned long long>(Stats.AliasedHeapBytes), static_cast<unsigned long long>(Stats.UnaliasedTransientBytes),
			Bad, static_cast<unsigned long long>(Now - Errors),
			std::chrono::duration<double, std::milli>(Clock::now() - Start).count());
		if (Now > Errors)
		{
			std::vector<FRHIValidationMessage> Messages;
			Device.CopyRecentValidationMessages(Messages);
			auto Left = Now - Errors;
			for (auto I = Messages.rbegin(); I != Messages.rend() && Left; ++I)
			{
				if (!I->bIsError) continue;
				std::printf("  %s: %.1250s\n", I->IdName.c_str(), I->Message.c_str());
				--Left;
			}
		}
		Failures += Bad + (Now - Errors) + (Stats.ExecutedPassCount != Stats.DeclaredPassCount);
		Errors = Now;
		std::fflush(stdout);
	}

	void ChainAndFanout(IShaderCompiler& Compiler)
	{
		constexpr auto Source = R"(#version 450
layout(local_size_x=64) in;
layout(set=0, binding=12, std430) buffer Words { uint data[]; };
layout(push_constant) uniform Params { uint increment; };
void main() { data[gl_GlobalInvocationID.x] += increment; }
)";
		std::vector<std::uint32_t> Code;
		REQUIRE(Compiler.CompileGlslStageToSpirv(Source, EShaderStageType::Compute, "Accum", Code));
		FRHIComputePipelineDesc PSO{};
		PSO.ComputeShader = FRHIShaderBytecode::FromSpirV(Code);
		PSO.PushConstantBytes = 4;
		PSO.StorageBufferBindingCount = 1;
		const auto Pipeline = RDG.GetOrCreateComputePipeline(PSO);
		REQUIRE(Pipeline.IsValid());

		constexpr unsigned Writers = 96, ReadersPerQueue = 16;
		FOutput ReadA(Device, ReadersPerQueue), ReadB(Device, ReadersPerQueue), Final(Device);
		const auto Start = Clock::now();
		auto Graph = Begin();
		const auto OutA = ReadA.Import(Graph, "A");
		const auto OutB = ReadB.Import(Graph, "B");
		const auto After = Final.Import(Graph, "Final");
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = Bytes;
		Desc.Usage = Transfer | BUsage::Storage;
		const auto Scratch = Graph.CreateTransientBuffer(Desc);
		Fill(Graph, Scratch, 7, Bits::None);
		Fill(Graph, Scratch, 13, Bits::None);
		const auto GraphId = Graph.GetGraphId();
		std::atomic<unsigned> Ran{ 0 };
		for (unsigned I = 1; I <= Writers; ++I)
		{
			REQUIRE(Graph.AddPass("Accumulate", [=, &Ran](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				REQUIRE(P.ReadBuffer(Scratch, Buf::StorageReadWrite));
				REQUIRE(P.WriteBuffer(Scratch, Buf::StorageReadWrite));
				return [=, &Ran](const FRDGPassContext& C)
				{
					REQUIRE(C.GraphId == GraphId);
					C.CommandList.BindComputePipeline(Pipeline);
					C.CommandList.BindStorageBuffer(0, C.GetRHIBuffer(Scratch));
					C.CommandList.PushComputeConstants(Pipeline, 0, sizeof(I), &I);
					C.CommandList.Dispatch(Words / 64, 1, 1);
					Ran.fetch_add(1, std::memory_order_relaxed);
				};
			}, (I % 2) ? Bits::AsyncCompute : Bits::None));
		}
		for (unsigned I = 0; I < ReadersPerQueue; ++I)
		{
			Copy(Graph, Scratch, OutA, I, Bits::None);
			Copy(Graph, Scratch, OutB, I, Bits::AsyncCompute);
		}
		Fill(Graph, Scratch, 0xdeadc0deu, Bits::AsyncCompute);
		Copy(Graph, Scratch, After, 0, Bits::None);
		auto Snapshot = Submit(Graph);
		auto Expected = [](unsigned) { return 13u + Writers * (Writers + 1u) / 2; };
		const auto Bad = ReadA.Mismatches(Expected) + ReadB.Mismatches(Expected)
			+ Final.Mismatches([](unsigned) { return 0xdeadc0deu; });
		unsigned Barriers = 0;
		for (const auto& P : Snapshot.Passes)
			if (P.Name == "Accumulate") Barriers += P.BufferBarrierCount;
		REQUIRE(Snapshot.Passes.size() == Writers + ReadersPerQueue * 2 + 4);
		const auto& Overwrite = Snapshot.Passes[Snapshot.Passes.size() - 2];
		std::printf("chain callbacks=%u expected=%u accumulate_barriers=%u overwrite_deps=%zu\n",
			Ran.load(), Writers, Barriers, Overwrite.Dependencies.size());
		REQUIRE(Ran.load() == Writers);
		REQUIRE(Barriers <= Writers);
		REQUIRE(Overwrite.Dependencies.size() >= ReadersPerQueue * 2);
		Report("storage-rmw-war-waw", Snapshot, Bad, Start);
	}

	void Aliasing()
	{
		constexpr unsigned Pairs = 48;
		FOutput First(Device, Pairs), Second(Device, Pairs);
		const auto Start = Clock::now();
		auto Graph = Begin();
		const auto OutA = First.Import(Graph, "A");
		const auto OutB = Second.Import(Graph, "B");
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = Bytes;
		Desc.Usage = Transfer;
		for (unsigned I = 0; I < Pairs; ++I)
		{
			const auto A = Graph.CreateTransientBuffer(Desc);
			Fill(Graph, A, 0x1000u + I, Bits::None);
			Copy(Graph, A, OutA, I, Bits::None);
			const auto B = Graph.CreateTransientBuffer(Desc);
			Fill(Graph, B, 0x2000u + I, Bits::AsyncCompute);
			Copy(Graph, B, OutB, I, Bits::AsyncCompute);
		}
		const auto Snapshot = Submit(Graph);
		unsigned Bad = First.Mismatches([](unsigned I) { return 0x1000u + I / Words; })
			+ Second.Mismatches([](unsigned I) { return 0x2000u + I / Words; });
		unsigned Unsafe = 0, Reuse = 0;
		for (const auto& A : Snapshot.Resources)
		{
			if (!A.bAliased || A.bExternal) continue;
			for (const auto& B : Snapshot.Resources)
			{
				if (!B.bAliased || B.bExternal || A.HeapIndex != B.HeapIndex || A.FirstPass >= B.FirstPass
					|| A.HeapOffset + A.SizeBytes <= B.HeapOffset || B.HeapOffset + B.SizeBytes <= A.HeapOffset)
					continue;
				++Reuse;
				if (A.LastPass >= B.FirstPass || Snapshot.Passes[A.FirstPass].Queue != Snapshot.Passes[B.FirstPass].Queue
					|| !Snapshot.Passes[B.FirstPass].bNeedsAliasingBarrier)
					++Unsafe;
			}
		}
		std::printf("alias same-byte-pairs=%u unsafe=%u\n", Reuse, Unsafe);
		Report("parallel-alias", Snapshot, Bad + Unsafe, Start);
	}

	void Alternating(bool Grouped)
	{
		constexpr unsigned Count = 128;
		FOutput First(Device, Count), Second(Device, Count);
		const auto Start = Clock::now();
		auto Graph = Begin();
		const auto OutA = First.Import(Graph, "A");
		const auto OutB = Second.Import(Graph, "B");
		for (unsigned N = 0; N < 2 * Count; ++N)
		{
			const bool Async = Grouped ? N >= Count : (N % 2 != 0);
			const auto Index = Grouped ? N % Count : N / 2;
			const auto Out = Async ? OutB : OutA;
			REQUIRE(Graph.AddPass("Independent", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				REQUIRE(P.WriteBuffer(Out, Buf::TransferDst));
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.FillBuffer(C.GetRHIBuffer(Out), Index * Bytes, Bytes, Index + (Async ? 2000u : 1000u));
				};
			}, Async ? Bits::AsyncCompute : Bits::None));
		}
		auto Snap = Submit(Graph);
		const auto Bad = First.Mismatches([](unsigned I) { return 1000u + I / Words; })
			+ Second.Mismatches([](unsigned I) { return 2000u + I / Words; });
		Report(Grouped ? "grouped" : "alternating", Snap, Bad, Start);
		REQUIRE(Snap.Stats.SubmitBatchCount == (Snap.Stats.AsyncComputePassCount ? 2u : 1u));
	}

	void ReadFanout(bool FromAttachment, bool Join = false)
	{
		FOutput First(Device), Second(Device), Independent(Device), Final(Device);
		const auto Start = Clock::now();
		auto Graph = Begin();
		FRHITextureDesc TD{};
		TD.Width = TD.Height = Edge;
		TD.Usage = TUsage::TransferSrc | TUsage::TransferDst | TUsage::ColorAttachment | TUsage::Sampled;
		const auto T = Graph.CreateTransientTexture(TD);
		const auto Out0 = First.Import(Graph, "A");
		const auto Out1 = Second.Import(Graph, "B");
		if (FromAttachment)
		{
			REQUIRE(Graph.AddPass("ColorClear", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				REQUIRE(P.WriteTexture(T, Tex::ColorAttachment));
				return [=](const FRDGPassContext& C)
				{
					FRHIRenderingColorAttachment Color{};
					Color.Texture = C.GetRHITexture(T);
					Color.LoadOp = ERHILoadOp::Clear;
					Color.ClearValue = { 1, 0, 0, 1 };
					C.CommandList.BeginRendering({ { Edge, Edge }, { &Color, 1 }, nullptr });
					C.CommandList.EndRendering();
				};
			}));
		}
		else
		{
			FRHIBufferDesc BD{};
			BD.SizeBytes = Bytes;
			BD.Usage = Transfer;
			const auto Source = Graph.CreateTransientBuffer(BD);
			Fill(Graph, Source, 0x12345678u, Bits::AsyncCompute);
			REQUIRE(Graph.AddPass("Upload", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				REQUIRE(P.ReadBuffer(Source, Buf::TransferSrc));
				REQUIRE(P.WriteTexture(T, Tex::TransferDst));
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.CopyBufferToTexture(C.GetRHIBuffer(Source), C.GetRHITexture(T));
				};
			}, Bits::AsyncCompute));
		}
		const auto AddRead = [&](FRDGBufferHandle Out, bool Compute)
		{
			REQUIRE(Graph.AddPass("Read", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				REQUIRE(P.ReadTexture(T, Tex::TransferSrc));
				REQUIRE(P.WriteBuffer(Out, Buf::TransferDst));
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.CopyTextureToBuffer(C.GetRHITexture(T), C.GetRHIBuffer(Out));
				};
			}, Compute ? Bits::AsyncCompute : Bits::None));
		};
		AddRead(Out0, FromAttachment);
		AddRead(Out1, !FromAttachment);
		if (Join)
		{
			AddRead(Independent.Import(Graph, "Independent"), FromAttachment);
			// Layout-only pass, like the built-in present transition. The image
			// cannot enter a different layout until all transfer reads finish.
			REQUIRE(Graph.AddPass("PrepareSampling", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				REQUIRE(P.ReadTexture(T, Tex::ShaderRead));
				return [](const FRDGPassContext&) {};
			}, Bits::NeverCull | Bits::AsyncCompute));
			AddRead(Final.Import(Graph, "Final"), false);
		}
		auto Snapshot = Submit(Graph);
		const auto Expected = [=](unsigned) { return FromAttachment ? 0xff0000ffu : 0x12345678u; };
		unsigned Bad = First.Mismatches(Expected) + Second.Mismatches(Expected);
		if (Join) Bad += Independent.Mismatches(Expected) + Final.Mismatches(Expected);
		Report(Join ? "parallel-reads-join" : FromAttachment ? "attachment-to-compute" : "two-reader-layout",
			Snapshot, Bad, Start, true);
		const auto FirstReader = FromAttachment ? 1u : 2u;
		const auto& Passes = Snapshot.Passes;
		REQUIRE(Passes.size() == FirstReader + (Join ? 5u : 2u));
		const auto DependsOn = [&](unsigned After, unsigned Before)
		{
			const auto& Deps = Passes[FirstReader + After].Dependencies;
			return std::find(Deps.begin(), Deps.end(), FirstReader + Before) != Deps.end();
		};
		REQUIRE(DependsOn(1, 0));
		if (Join)
		{
			REQUIRE(DependsOn(2, 0) && !DependsOn(2, 1));
			REQUIRE(DependsOn(3, 1) && DependsOn(3, 2));
			REQUIRE(DependsOn(4, 3));
		}
	}
};

class FQueueStressApp final : public FEngineBase
{
	int OnRun() override
	{
		auto Rhi = GetRHI();
		auto RDG = GetRDGService();
		auto CVars = GetCVarRegistry();
		REQUIRE(Rhi && RDG && CVars);
		auto* Legacy = CVars->Find("r.RHI.ForceLegacySync");
		auto* Serial = CVars->Find("r.RHI.DisableAsyncCompute");
		auto* Validation = CVars->Find("r.RHI.Validation");
		auto* NoTimeline = CVars->Find("r.RHI.DisableTimelineSemaphore");
		REQUIRE(Legacy && Serial && NoTimeline);
#if MAHO_DO_CHECK
		REQUIRE(Validation);
		Validation->SetInt(1);
#else
		REQUIRE(!Validation);
#endif
		std::uint64_t Frame = 1;
		bool Failed = false;
		for (int Mode = 0; Mode < 4; ++Mode)
		{
			Legacy->SetInt(Mode == 1);
			Serial->SetInt(Mode == 2);
			NoTimeline->SetInt(Mode == 3);
			FRHIInitDesc Init{};
			Init.FramesInFlight = 2;
			Init.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
			REQUIRE(Rhi->Initialize(std::move(Init)) && Rhi->IsHeadless());
			REQUIRE(RDG->Initialize(WorkerPool()));
			const auto& Caps = Rhi->GetCapabilities();
			std::printf("mode=%d sync2=%d asyncBatches=%d\n", Mode, Caps.bFineGrainedBarriers,
				Caps.bSupportsAsyncComputeBatches);
			FRun Run{ *Rhi, *RDG, TaskSystem(), Frame };
			try
			{
				if (Mode == 1) REQUIRE(!Caps.bFineGrainedBarriers);
				if (Mode == 2 || Mode == 3) REQUIRE(!Caps.bSupportsAsyncComputeBatches);
				auto Compiler = GetShaderCompiler();
				REQUIRE(Compiler);
				Run.ChainAndFanout(*Compiler);
				Run.Aliasing();
				for (int I = 0; I != 3; ++I)
				{
					Run.Alternating(I == 1);
					Run.Alternating(I != 1);
				}
				Run.ReadFanout(false);
				Run.ReadFanout(true);
				Run.ReadFanout(true, true);
			}
			catch (const std::exception& Error)
			{
				std::fprintf(stderr, "FAILED: %s\n", Error.what());
				Failed = true;
			}
			RDG->Shutdown();
			Rhi->ShutdownDevice();
			Failed |= Run.Failures != 0 || Rhi->GetValidationErrorCount() != 0;
		}
		Legacy->SetInt(0);
		Serial->SetInt(0);
		NoTimeline->SetInt(0);
		return Failed ? 1 : 0;
	}
};
}
MAHO_IMPLEMENT_ENGINE(FQueueStressApp)
