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
#include <memory>
#include <semaphore>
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
		FRDGBuilder Graph(RDG);
		REQUIRE(Graph);
		return Graph;
	}

	FRDGGraphInspectSnapshot Submit(FRDGBuilder& Graph)
	{
		const auto GraphId = Graph.GetGraphId();
		const auto Slot = Graph.GetSlot();
		const auto Execution = Graph.Execute(Tasks);
		REQUIRE(Execution);
		Tasks.Wait(Execution.Task);
		REQUIRE(Execution.GraphId == GraphId && Execution.Slot == Slot && !Graph);
		REQUIRE(RDG.WaitForSubmissions() && Execution.GetStatus() == ERDGSubmitStatus::Accepted);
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
		const auto Now = Device.GetCounters().ValidationErrors;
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
layout(set=0, binding=20, std430) buffer Words { uint data[]; };
layout(push_constant) uniform Params { uint increment; };
void main() { data[gl_GlobalInvocationID.x] += increment; }
)";
		std::vector<std::uint32_t> Code;
		REQUIRE(Compiler.CompileGlslStageToSpirv(Source, EShaderStageType::Compute, "Accum", Code));
		FRHIComputePipelineDesc PSO{};
		PSO.ComputeShader = FRHIShaderBytecode::FromSpirV(Code);
		PSO.Layout.PushConstantBytes = 4;
		PSO.Layout.StorageBufferBindingCount = 1;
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
					C.CommandList.PushConstants(0, std::as_bytes(std::span(&I, 1)));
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

	struct FDrain
	{
		IRDGService& RDG;
		~FDrain() { (void)RDG.WaitForSubmissions(); }
	};

	void RecycledFailure()
	{
		// Both failed recordings must be retired by ordinary slot reuse. Do not
		// wait for their individual tasks, even when the application epoch changes.
		constexpr unsigned Count = 12;
		FOutput Dest(Device, Count);
		FDrain Drain{RDG};
		const auto Epoch = Device.GetCurrentFrameEpoch();
		const auto Start = Clock::now();
		FRDGExecution Last;
		for (unsigned N = 0; N < Count; ++N)
		{
			if (!(N % 3)) (void)Tasks.Advance(Tick++);
			if (N == 0 || N == 4)
			{
				FRDGBuilder Fault(RDG, { ERDGQueuePolicy::AllowAsyncCompute, false });
				REQUIRE(Fault.AddPass("BadRecording", [](IRDGPassBuilder&) -> FRDGExecuteFn
				{
					return [](const FRDGPassContext&) { throw std::runtime_error("recording failure"); };
				}, Bits::NeverCull | (N == 0 ? Bits::None : Bits::AsyncCompute)));
				REQUIRE(Fault.Execute(Tasks));
			}
			FRDGBuilder G(RDG, { ERDGQueuePolicy::GraphicsOnly, false });
			const auto Dst = N ? G.ImportExternalBuffer("Survivor", Dest.Handle, Dest.Desc)
				: Dest.Import(G, "Survivor");
			REQUIRE(G.AddPass("Survivor", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				REQUIRE(P.WriteBuffer(Dst, Buf::TransferDst));
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.FillBuffer(C.GetRHIBuffer(Dst), N * Bytes, Bytes, 0x6000u + N);
				};
			}));
			Last = G.Execute(Tasks);
			REQUIRE(Last);
		}
		const bool Reported = !RDG.WaitForSubmissions();
		REQUIRE(Reported && Last.GetStatus() == ERDGSubmitStatus::Accepted && RDG.WaitForSubmissions());
		REQUIRE(Device.GetCurrentFrameEpoch() == Epoch + Count);
		// All successful writes were on graphics, ordered before this readback.
		const auto Bad = Dest.Mismatches([](unsigned I) { return 0x6000u + I / Words; });
		const auto Now = Device.GetCounters().ValidationErrors;
		Failures += Bad + (Now - Errors);
		Errors = Now;
		std::printf("case=recycled-failure injected=2 survivors=%u reported=%d mismatches=%u elapsed_ms=%.3f\n",
			Count, Reported, Bad, std::chrono::duration<double, std::milli>(Clock::now() - Start).count());
	}

	// Older and Newer are written by distinct submissions. The unrelated
	// prefix must not inherit either wait. Reusing a point, or a point already
	// covered by a newer wait, must not fragment the rest of the queue.
	void WaitScope(bool Reverse)
	{
		const bool Async = Device.GetCapabilities().bSupportsAsyncComputeBatches;
		const Bits Consumer = Reverse ? Bits::AsyncCompute : Bits::None;
		const Bits Producer = Reverse ? Bits::None : Bits::AsyncCompute;
		constexpr unsigned Copies = 128;
		(void)Tasks.Advance(Tick++);
		FOutput Older(Device), Newer(Device), Prefix(Device), Result(Device, Copies), Independent(Device);
		FDrain Drain{RDG};
		// An invalid first import must fail CPU compilation before executing
		// a registered write, even when the selected slot is already idle.
		FRDGBuilder Invalid(RDG);
		const auto Bad = Invalid.ImportExternalBuffer("WrongState", Prefix.Handle, Prefix.Desc, Buf::UniformRead);
		REQUIRE(Bad.IsValid());
		Fill(Invalid, Bad, 1, Consumer);
		bool Prepared = false;
		REQUIRE(Invalid.OnSlotReady([&Prepared] { Prepared = true; return true; }));
		const auto Cancelled = Invalid.SubmissionTicket();
		REQUIRE(!Invalid.Execute(Tasks) && !Prepared && Cancelled.GetStatus() == ERDGSubmitStatus::Invalid);
		FRDGBuilder Read(RDG), First(RDG), Second(RDG);
		Fill(First, Older.Import(First, "Old"), 7, Producer);
		Fill(Second, Newer.Import(Second, "New"), 13, Producer);
		const auto Old = Older.Import(Read, "Old"), New = Newer.Import(Read, "New");
		const auto Out = Result.Import(Read, "Output");
		Fill(Read, Prefix.Import(Read, "Independent"), 19, Consumer);
		for (unsigned I = 0; I < Copies; ++I)
			Copy(Read, I % 2 ? New : Old, Out, I, Consumer);
		REQUIRE(First.Execute(Tasks) && Second.Execute(Tasks));
		const auto Start = Clock::now();
		const auto Snap = Submit(Read);
		const auto Drained = Clock::now();
		const auto& Passes = Snap.Passes;
		REQUIRE(Passes.size() == 1 + Copies);
		REQUIRE(Snap.Stats.CrossGraphWaitBatchCount == (Async ? 2u : 0u));
		REQUIRE(Snap.Stats.SubmitBatchCount == (Async ? 3u : 1u));
		REQUIRE(Passes[0].BatchIndex == 0 && Passes[1].BatchIndex == (Async ? 1u : 0u));
		for (unsigned I = 2; I <= Copies; ++I) REQUIRE(Passes[I].BatchIndex == (Async ? 2u : 0u));
		REQUIRE(!Prefix.Mismatches([](unsigned) { return 19u; }));
		REQUIRE(!Result.Mismatches([](unsigned I) { return I / Words % 2 ? 13u : 7u; }));
		std::printf("scope reverse=%d passes=%u batches=%u externalWaits=%u submitAndDrain=%.3fms\n",
			Reverse, Snap.Stats.ExecutedPassCount, Snap.Stats.SubmitBatchCount, Snap.Stats.CrossGraphWaitBatchCount,
			std::chrono::duration<double, std::milli>(Drained - Start).count());

		// Overwriting a resource must also join the last reader on another queue.
		FRDGBuilder Overwrite(RDG);
		Fill(Overwrite, Independent.Import(Overwrite, "Independent"), 29, Producer);
		Fill(Overwrite, Older.Import(Overwrite, "Overwrite"), 31, Producer);
		const auto Write = Submit(Overwrite);
		REQUIRE(Write.Passes.size() == 2 && Write.Passes[1].BatchIndex == (Async ? 1u : 0u));
		REQUIRE(Write.Stats.CrossGraphWaitBatchCount == (Async ? 1u : 0u));
		REQUIRE(!Older.Mismatches([](unsigned) { return 31u; }));
	}

	void SharedCapture()
	{
		(void)Tasks.Advance(Tick++);
		FOutput Result(Device);
		FDrain Drain{RDG};
		FRHITextureDesc Desc{};
		Desc.Width = Desc.Height = Edge;
		Desc.Usage = TUsage::TransferSrc | TUsage::TransferDst;
		REQUIRE(RDG.CreateOrResizeRenderTarget("Capture", Desc, ERDGTargetStorage::Shared));
		const auto DeclareWrite = [&](FRDGBuilder& Graph, unsigned Value)
		{
			const auto Image = Graph.ImportRenderTarget("Capture");
			const auto Pixels = Graph.CreateTransientBuffer(Result.Desc);
			Fill(Graph, Pixels, Value, Bits::AsyncCompute);
			REQUIRE(Graph.AddPass("Capture.Write", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				REQUIRE(P.ReadBuffer(Pixels, Buf::TransferSrc) && P.WriteTexture(Image, Tex::TransferDst));
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.CopyBufferToTexture(C.GetRHIBuffer(Pixels), C.GetRHITexture(Image));
				};
			}, Bits::AsyncCompute));
			return Image;
		};
		// One physical write must be visible through every logical slot.
		FRDGBuilder Prime(RDG);
		DeclareWrite(Prime, 0x42424242u);
		REQUIRE(Prime.Execute(Tasks) && RDG.WaitForSubmissions());
		std::vector<std::byte> Data;
		std::uint32_t Width{}, Height{};
		for (std::size_t Slot = 0; Slot < RDG.GetSlotCount(); ++Slot)
		{
			REQUIRE(RDG.ReadbackRenderTarget("Capture", Slot, Width, Height, Data));
			REQUIRE(Width == Edge && Height == Edge && Data.size() == Bytes);
			REQUIRE(std::ranges::all_of(Data, [](auto V) { return V == std::byte{0x42}; }));
		}

		// Declare the reader first. A resize while graphs are open must not redirect
		// either one to a different generation of the target.
		FRDGBuilder Main(RDG);
		const auto Src = Main.ImportRenderTarget("Capture");
		const auto Dst = Result.Import(Main, "Scene");
		REQUIRE(Main.AddPass("Scene.ReadCapture", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
		{
			REQUIRE(P.ReadTexture(Src, Tex::TransferSrc) && P.WriteBuffer(Dst, Buf::TransferDst));
			return [=](const FRDGPassContext& C)
			{
				C.CommandList.CopyTextureToBuffer(C.GetRHITexture(Src), C.GetRHIBuffer(Dst), {}, 0);
			};
		}));
		FRDGBuilder Capture(RDG);
		const auto Image = DeclareWrite(Capture, 0x6b9c2207u);
		REQUIRE(Capture.GetSlot() != Main.GetSlot());

		FRDGBuilder Fault(RDG);
		const auto Broken = Fault.ImportRenderTarget("Capture");
		REQUIRE(Fault.AddPass("Capture.FailedTransition", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
		{
			REQUIRE(P.ReadTexture(Broken, Tex::TransferSrc));
			return [](const FRDGPassContext&) { throw std::runtime_error("rejected transition"); };
		}, Bits::NeverCull));

		Desc.Width *= 2;
		REQUIRE(RDG.CreateOrResizeRenderTarget("Capture", Desc, ERDGTargetStorage::Shared));
		FRDGBuilder Fresh(RDG);
		const auto NewImage = Fresh.ImportRenderTarget("Capture");
		REQUIRE(Fresh.GetTextureExtent(NewImage).Width == 2 * Edge && Fresh.GetTextureExtent(Src).Width == 0);
		REQUIRE(!RDG.ReadbackRenderTarget("Capture", Fresh.GetSlot(), Width, Height, Data) && Data.empty());
		REQUIRE(Main.ImportRenderTarget("Capture") == Src && Main.GetTextureExtent(Src).Width == Edge);
		REQUIRE(Capture.ImportRenderTarget("Capture") == Image && Capture.GetTextureExtent(Image).Width == Edge);
		Fresh.Abort();
		REQUIRE(RDG.DestroyRenderTarget("Capture"));
		const auto Producer = Capture.Execute(Tasks);
		const auto Rejected = Fault.Execute(Tasks);
		REQUIRE(Producer && Rejected && !RDG.WaitForSubmissions());
		REQUIRE(Rejected.GetStatus() == ERDGSubmitStatus::Failed);
		(void)Tasks.Advance(Tick++);
		const auto Consumer = Main.Execute(Tasks);
		REQUIRE(Consumer && RDG.WaitForSubmissions());
		REQUIRE(Producer.GetStatus() == ERDGSubmitStatus::Accepted
			&& Consumer.GetStatus() == ERDGSubmitStatus::Accepted);
		REQUIRE(Device.WaitIdle());
		const auto Bad = Result.Mismatches([](unsigned) { return 0x6b9c2207u; });
		REQUIRE(Bad == 0 && Device.GetCounters().ValidationErrors == Errors);
		std::printf("case=shared-capture producer=%zu consumer=%zu rollback=1 words=%u mismatches=%u\n",
			Producer.Slot, Consumer.Slot, Words, Bad);
	}

	void ReaderIsolation(const FWorkerPool& Pool)
	{
		// Pause the workers, not the pass callbacks. All graphs in the group
		// must compile against pending publications, even on a single worker.
		struct FGate
		{
			std::counting_semaphore<> Entered{0}, Resume{0};
			std::atomic<bool> TimedOut{false};
		};
		struct FRelease
		{
			FGate& Gate;
			std::ptrdiff_t Count;
			~FRelease() { if (Count) Gate.Resume.release(Count); }
		};
		enum class ECase { SameQueue, OtherQueue, Overwrite, FailedWrite, FailedLayout };
		FOutput Input(Device), BufferResult(Device), TextureResult(Device);
		FDrain Drain{ RDG };
		FRHITextureDesc Desc{};
		Desc.Width = Desc.Height = Edge;
		Desc.Usage = TUsage::TransferSrc | TUsage::TransferDst;
		REQUIRE(RDG.CreateOrResizeRenderTarget("Readers", Desc, ERDGTargetStorage::Shared));
		const bool Triple = RDG.GetSlotCount() >= 3;
		for (const auto Kind : { ECase::SameQueue, ECase::OtherQueue, ECase::Overwrite,
			ECase::FailedWrite, ECase::FailedLayout })
		{
			const bool Reject = Kind == ECase::FailedWrite || Kind == ECase::FailedLayout;
			const bool Overwrite = Kind == ECase::Overwrite;
			const auto First = Kind == ECase::SameQueue ? Bits::None : Bits::AsyncCompute;
			auto Seed = Begin();
			std::vector<std::unique_ptr<FOutput>> Shared;
			std::unique_ptr<FOutput> Preserved;
			FDrain Scope{RDG};
			if (Triple && Kind == ECase::OtherQueue)
			{
				Preserved = std::make_unique<FOutput>(Device, 32);
				for (unsigned I = 0; I != 32; ++I)
				{
					Shared.emplace_back(std::make_unique<FOutput>(Device));
					Fill(Seed, Shared.back()->Import(Seed, "Source"), 37, Bits::None);
				}
			}
			Fill(Seed, Input.Import(Seed, "Input"), 97, Bits::None);
			Fill(Seed, BufferResult.Import(Seed, "BufferResult"), 42, Bits::None);
			Fill(Seed, TextureResult.Import(Seed, "TextureResult"), 42, Bits::None);
			const auto Pixels = Seed.CreateTransientBuffer(Input.Desc);
			const auto Image = Seed.ImportRenderTarget("Readers");
			Fill(Seed, Pixels, 98, First);
			REQUIRE(Seed.AddPass("SeedImage", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				REQUIRE(P.ReadBuffer(Pixels, Buf::TransferSrc) && P.WriteTexture(Image, Tex::TransferDst));
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.CopyBufferToTexture(C.GetRHIBuffer(Pixels), C.GetRHITexture(Image));
				};
			}, First));
			if (Kind != ECase::FailedLayout)
			{
				REQUIRE(Seed.AddPass("ReadyToRead", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
				{
					REQUIRE(P.ReadTexture(Image, Tex::TransferSrc));
					return [](const FRDGPassContext&) {};
				}, Bits::NeverCull | First));
			}
			REQUIRE(Seed.Execute(Tasks) && RDG.WaitForSubmissions());

			FRDGBuilder A(RDG), B(RDG);
			const auto SrcA = Input.Import(A, "Input");
			const auto TexA = A.ImportRenderTarget("Readers");
			REQUIRE(A.AddPass("InjectedFailure", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				if (Kind == ECase::FailedWrite) REQUIRE(P.WriteBuffer(SrcA, Buf::TransferDst));
				else REQUIRE(P.ReadBuffer(SrcA, Buf::TransferSrc));
				REQUIRE(P.ReadTexture(TexA, Tex::TransferSrc));
				return [](const FRDGPassContext&) { throw std::runtime_error("injected failure"); };
			}, Bits::NeverCull | First));
			const auto SrcB = Input.Import(B, "Input");
			if (Overwrite) Fill(B, SrcB, 101, Bits::None);
			else
			{
				Copy(B, SrcB, BufferResult.Import(B, "BufferResult"), 0, Bits::None);
				const auto TexB = B.ImportRenderTarget("Readers");
				const auto Dst = TextureResult.Import(B, "TextureResult");
				REQUIRE(B.AddPass("ReadImage", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
				{
					REQUIRE(P.ReadTexture(TexB, Tex::TransferSrc) && P.WriteBuffer(Dst, Buf::TransferDst));
					return [=](const FRDGPassContext& C)
					{
						C.CommandList.CopyTextureToBuffer(C.GetRHITexture(TexB), C.GetRHIBuffer(Dst), {}, 0);
					};
				}));
			}
			FRDGBuilder Tail;
			if (Triple)
			{
				Tail = FRDGBuilder(RDG);
				// The two pending submissions each read all 32 resources.
				// A will fail. B survives. Each writer must retain B's wait, but
				// only the first writer needs to begin a new batch for these waits.
				if (Preserved)
				{
					const auto Dst = Preserved->Import(B, "Preserved");
					for (unsigned I = 0; I < Shared.size(); ++I)
					{
						const auto Buffer = Shared[I]->Import(A, "Source");
						REQUIRE(A.AddPass("Read", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
						{
							REQUIRE(P.ReadBuffer(Buffer, Buf::TransferSrc));
							return [](const FRDGPassContext&) {};
						}, Bits::NeverCull | Bits::AsyncCompute));
						Copy(B, Shared[I]->Import(B, "Source"), Dst, I, Bits::AsyncCompute);
						Fill(Tail, Shared[I]->Import(Tail, "Source"), 59, Bits::None);
					}
				}
				// Join readers on both queues, or inherit the producer through B.
				const auto Src = Input.Import(Tail, "Input");
				if (!Reject) Fill(Tail, Src, 102, Bits::AsyncCompute);
				else
				{
					const auto TexC = Tail.ImportRenderTarget("Readers");
					REQUIRE(Tail.AddPass("IndirectDependency", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
					{
						REQUIRE(P.ReadBuffer(Src, Buf::TransferSrc) && P.ReadTexture(TexC, Tex::TransferSrc));
						return [](const FRDGPassContext&) {};
					}, Bits::NeverCull | Bits::AsyncCompute));
				}
			}
			FRDGExecution Failed, Survivor, Followup;
			const auto Workers = Pool.GetWorkerCount();
			auto Gate = std::make_shared<FGate>();
			{
				FRelease Release{ *Gate, static_cast<std::ptrdiff_t>(Workers) };
				const auto Deadline = Clock::now() + std::chrono::seconds(10);
				for (unsigned I = 0; I < Workers; ++I)
				{
					REQUIRE(Tasks.AddTask("PauseWorker", [=](FTaskBuilder&)
					{
						return [Gate, Deadline]
						{
							Gate->Entered.release();
							if (!Gate->Resume.try_acquire_until(Deadline)) Gate->TimedOut = true;
						};
					}).IsValid());
				}
				for (unsigned I = 0; I < Workers; ++I) REQUIRE(Gate->Entered.try_acquire_until(Deadline));
				Failed = A.Execute(Tasks);
				Survivor = B.Execute(Tasks);
				if (Triple) Followup = Tail.Execute(Tasks);
				REQUIRE(Failed && Survivor && (!Triple || Followup));
				REQUIRE(Failed.GetStatus() == ERDGSubmitStatus::Pending);
				if (!Shared.empty())
				{
					FRDGGraphInspectSnapshot Plan;
					REQUIRE(RDG.GetLastCompiledGraphSnapshot(Plan) && Plan.GraphId == Followup.GraphId);
					REQUIRE(Plan.Passes.size() == Shared.size() + 1);
					for (std::size_t I = 0; I < Shared.size(); ++I) REQUIRE(Plan.Passes[I].BatchIndex == 0);
					REQUIRE(Plan.Stats.SubmitBatchCount == (Device.GetCapabilities().bSupportsAsyncComputeBatches ? 2u : 1u));
				}
			}
			Tasks.Wait();
			REQUIRE(!Gate->TimedOut && !RDG.WaitForSubmissions() && RDG.WaitForSubmissions());
			REQUIRE(Failed.GetStatus() == ERDGSubmitStatus::Failed);
			const auto Expected = Reject ? ERDGSubmitStatus::Failed : ERDGSubmitStatus::Accepted;
			REQUIRE(Survivor.GetStatus() == Expected && (!Triple || Followup.GetStatus() == Expected));
			REQUIRE(Failed.GetFailure().Stage == ERDGFailureStage::Recording);
			REQUIRE(Survivor.GetFailure().Stage == (Reject ? ERDGFailureStage::Dependency : ERDGFailureStage::None));
			REQUIRE(Device.WaitIdle());
			if (Preserved) REQUIRE(!Preserved->Mismatches([](unsigned) { return 37u; }));
			for (const auto& Resource : Shared) REQUIRE(!Resource->Mismatches([](unsigned) { return 59u; }));
			const unsigned Result = Reject ? 97u : Triple ? 102u : Overwrite ? 101u : 97u;
			REQUIRE(!Input.Mismatches([=](unsigned) { return Result; }));
			REQUIRE(!BufferResult.Mismatches([=](unsigned) { return Reject || Overwrite ? 42u : 97u; }));
			REQUIRE(!TextureResult.Mismatches([=](unsigned) { return Reject || Overwrite ? 42u : 98u; }));
			REQUIRE(Device.GetCounters().ValidationErrors == Errors);
		}
		REQUIRE(RDG.DestroyRenderTarget("Readers"));
		std::printf("case=reader-isolation slots=%zu readers=2 overwrite=1 producers=2 mismatches=0\n", RDG.GetSlotCount());
	}

	void CrossGraphs()
	{
		// A = write, B = read, A = discard and overwrite, B = overwrite again,
		// A = read. Keep each edge across graphs. Alternate where the CPU epoch changes.
		constexpr unsigned Rounds = 24;
		FOutput Shared(Device), Before(Device, 2 * Rounds), After(Device, 2 * Rounds);
		FRHITextureDesc TD{};
		TD.Width = TD.Height = Edge;
		TD.Usage = TUsage::TransferSrc | TUsage::TransferDst;
		struct FResource
		{
			IRHI& Device;
			FRHITextureHandle Texture;
			~FResource() { if (Texture.IsValid()) Device.DestroyTexture(Texture); }
		} Image{ Device, Device.CreateTexture(TD) };
		REQUIRE(Image.Texture.IsValid());
		FDrain Drain{ RDG };
		const auto Start = Clock::now();
		const bool Async = Device.GetCapabilities().bSupportsAsyncComputeBatches;
		unsigned Graphs = 0, Compute = 0;
		const auto Schedule = [&](FRDGBuilder& G, Bits Queue)
		{
			const auto Id = G.GetGraphId();
			const auto Slot = G.GetSlot();
			const auto Result = G.Execute(Tasks);
			REQUIRE(Result && Result.GraphId == Id && Result.Slot == Slot && !G);
			FRDGGraphInspectSnapshot Snap{};
			REQUIRE(RDG.GetLastCompiledGraphSnapshot(Snap) && Snap.GraphId == Id);
			const auto Expected = Queue == Bits::AsyncCompute && Async ? Snap.Stats.ExecutedPassCount : 0u;
			REQUIRE(Snap.Stats.AsyncComputePassCount == Expected && Snap.Stats.SubmitBatchCount == 1);
			Compute += Snap.Stats.AsyncComputePassCount;
			++Graphs;
		};
		const auto Write = [&](Bits Queue, unsigned Value, bool Discard)
		{
			FRDGBuilder G(RDG, { ERDGQueuePolicy::AllowAsyncCompute, false });
			const auto B = Discard ? Shared.Import(G, "Shared")
				: G.ImportExternalBuffer("Shared", Shared.Handle, Shared.Desc);
			const auto T = Discard ? G.ImportExternalTexture("Image", Image.Texture, TD, Tex::Undefined)
				: G.ImportExternalTexture("Image", Image.Texture, TD);
			REQUIRE(B.IsValid() && T.IsValid());
			Fill(G, B, Value, Queue);
			// A separate source keeps the external buffer's final access a write.
			const auto Upload = G.CreateTransientBuffer(Shared.Desc);
			Fill(G, Upload, ~Value, Queue);
			REQUIRE(G.AddPass("WriteImage", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				REQUIRE(P.ReadBuffer(Upload, Buf::TransferSrc) && P.WriteTexture(T, Tex::TransferDst));
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.CopyBufferToTexture(C.GetRHIBuffer(Upload), C.GetRHITexture(T));
				};
			}, Queue));
			Schedule(G, Queue);
		};
		const auto Read = [&](Bits Queue, const FOutput& Target, unsigned Round)
		{
			FRDGBuilder G(RDG, { ERDGQueuePolicy::AllowAsyncCompute, false });
			const auto B = G.ImportExternalBuffer("Shared", Shared.Handle, Shared.Desc);
			const auto T = G.ImportExternalTexture("Image", Image.Texture, TD);
			const auto Out = Round == 0 ? Target.Import(G, "Readback")
				: G.ImportExternalBuffer("Readback", Target.Handle, Target.Desc);
			REQUIRE(B.IsValid() && T.IsValid() && Out.IsValid());
			Copy(G, B, Out, Round * 2, Queue);
			REQUIRE(G.AddPass("ReadImage", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				REQUIRE(P.ReadTexture(T, Tex::TransferSrc) && P.WriteBuffer(Out, Buf::TransferDst));
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.CopyTextureToBuffer(C.GetRHITexture(T), C.GetRHIBuffer(Out), {}, (2 * Round + 1) * Bytes);
				};
			}, Queue));
			Schedule(G, Queue);
		};
		const auto Epoch = Tick;
		for (unsigned N = 0; N < Rounds; ++N)
		{
			const auto A = (N / 4) % 2 ? Bits::AsyncCompute : Bits::None;
			const auto B = A == Bits::None ? Bits::AsyncCompute : Bits::None;
			(void)Tasks.Advance(Tick++);
			Write(A, 0x12000000u + N, N == 0);
			if (N % 2) (void)Tasks.Advance(Tick++);
			Read(B, Before, N);                  // RAW
			if (!(N % 2)) (void)Tasks.Advance(Tick++);
			Write(A, 0x87000000u + N, true);    // WAR, discard still needs ordering
			if (N % 2) (void)Tasks.Advance(Tick++);
			Write(B, 0x56000000u + N, N % 4 < 2); // WAW, with and without discard
			if (!(N % 2)) (void)Tasks.Advance(Tick++);
			Read(A, After, N);                   // RAW
		}
		const auto Scheduled = Clock::now();
		// The only GPU drain is at the readback boundary, after all 120 graphs.
		REQUIRE(RDG.WaitForSubmissions() && Device.WaitIdle());
		const auto Match = [](unsigned Base, unsigned I)
		{
			const auto Value = Base + I / (2 * Words);
			return (I / Words) % 2 ? ~Value : Value;
		};
		const auto Bad = Before.Mismatches([&](unsigned I) { return Match(0x12000000u, I); })
			+ After.Mismatches([&](unsigned I) { return Match(0x56000000u, I); });
		const auto Now = Device.GetCounters().ValidationErrors;
		std::printf("case=cross-graph-raw-war-waw graphs=%u app_epochs=%llu async=%u words=%u mismatches=%u "
			"errors=%llu schedule_ms=%.3f drain_read_ms=%.3f\n", Graphs,
			static_cast<unsigned long long>(Tick - Epoch), Compute, Rounds * 4 * Words, Bad,
			static_cast<unsigned long long>(Now - Errors),
			std::chrono::duration<double, std::milli>(Scheduled - Start).count(),
			std::chrono::duration<double, std::milli>(Clock::now() - Scheduled).count());
		Failures += Bad + (Now - Errors);
		Errors = Now;
		REQUIRE(Graphs == Rounds * 5 && (Compute != 0) == Async);
	}

	void TexturePool()
	{
		// One pass sequence per image. The first layout reuses one heap range;
		// the second keeps all images live until the read phase.
		constexpr unsigned Images = 3, Warm = 0, Changed = 9, Grow = 10, Retry = 11;
		const auto Slots = static_cast<unsigned>(RDG.GetSlotCount());
		REQUIRE(Slots >= 2);
		const auto Graphs = (Retry + 1) * Slots;
		constexpr unsigned Base = 0x27000000u;
		FOutput Upload(Device), Result(Device, Images * Graphs);
		using FHandles = std::array<FRHITextureHandle, Images>;
		std::vector<FHandles> Observed(Graphs);
		FHandles Rejected{};
		FDrain Drain{RDG};
		const auto Inspect = [&]
		{
			REQUIRE(RDG.WaitForSubmissions() && Device.WaitIdle());
			FRHIResourceInspectStats Stats{};
			Device.GetResourceInspectStats(Stats);
			return Stats;
		};
		const auto Schedule = [&](unsigned Round, unsigned N, bool Fail = false)
		{
			const auto Queue = Round % 2 ? Bits::AsyncCompute : Bits::None;
			const bool Concurrent = Round >= Grow;
			FRDGBuilder Graph(RDG, {ERDGQueuePolicy::AllowAsyncCompute, false});
			REQUIRE(Graph && Graph.GetSlot() < Slots);
			auto& Seen = Fail ? Rejected : Observed[Round * Slots + Graph.GetSlot()];
			const auto Src = Upload.Import(Graph, "Upload");
			const auto Dst = Result.Import(Graph, "Result");
			FRHITextureDesc TD{};
			TD.Width = Round == Changed ? Edge : 2 * Edge;
			TD.Height = 2 * Edge;
			TD.Usage = TUsage::TransferSrc | TUsage::TransferDst;
			TD.DebugName = Round % 2 ? "Odd" : "Even";
			FRHITextureCopyRegion Region{};
			Region.Extent = {Edge, Edge, 1};
			std::array<FRDGTextureHandle, Images> Textures{};
			const auto Read = [&](unsigned I)
			{
				const auto T = Textures[I];
				const auto Offset = (N * Images + I) * Bytes;
				REQUIRE(Graph.AddPass("Pool.Read", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
				{
					REQUIRE(P.ReadTexture(T, Tex::TransferSrc) && P.WriteBuffer(Dst, Buf::TransferDst));
					return [=](const FRDGPassContext& C)
					{
						C.CommandList.CopyTextureToBuffer(C.GetRHITexture(T), C.GetRHIBuffer(Dst), Region, Offset);
						if (Fail && I + 1 == Images) throw std::runtime_error("pool recording failure");
					};
				}, Queue));
			};
			for (unsigned I = 0; I < Images; ++I)
			{
				const auto T = Textures[I] = Graph.CreateTransientTexture(TD);
				Fill(Graph, Src, Base + N * Images + I, Queue);
				REQUIRE(Graph.AddPass("Pool.Write", [=, Slot = &Seen[I]](IRDGPassBuilder& P) -> FRDGExecuteFn
				{
					REQUIRE(P.ReadBuffer(Src, Buf::TransferSrc) && P.WriteTexture(T, Tex::TransferDst));
					return [=](const FRDGPassContext& C)
					{
						*Slot = C.GetRHITexture(T);
						C.CommandList.CopyBufferToTexture(C.GetRHIBuffer(Src), *Slot, Region);
					};
				}, Queue));
				if (!Concurrent) Read(I);
			}
			if (Concurrent) for (unsigned I = 0; I < Images; ++I) Read(I);

			const auto Run = Graph.Execute(Tasks);
			REQUIRE(Run);
			FRDGGraphInspectSnapshot Snap;
			REQUIRE(RDG.GetLastCompiledGraphSnapshot(Snap) && Snap.GraphId == Run.GraphId);
			const auto& Stats = Snap.Stats;
			const auto& Pool = Stats.Transient;
			const bool Async = Queue == Bits::AsyncCompute && Device.GetCapabilities().bSupportsAsyncComputeBatches;
			REQUIRE(Stats.ExecutedPassCount == Images * 3 && Stats.AsyncComputePassCount == (Async ? Images * 3 : 0u));
			REQUIRE(Snap.Passes.size() == Images * 3);
			REQUIRE(Stats.TransientTextureCount == Images && Stats.TransientBufferCount == 0);
			REQUIRE(Stats.AliasedHeapBytes > 0);
			if (!Concurrent)
			{
				REQUIRE(Stats.AliasedHeapBytes * Images == Stats.UnaliasedTransientBytes);
				for (const auto& R : Snap.Resources)
					if (R.bIsTexture) REQUIRE(R.bAliased && R.HeapOffset == 0);
				for (unsigned I = 1; I < Images; ++I) REQUIRE(Snap.Passes[I * 3 + 1].bNeedsAliasingBarrier);
			}
			else REQUIRE(Stats.AliasedHeapBytes >= Stats.UnaliasedTransientBytes);
			if (Round == Warm || Round == Grow || Round == Changed)
			{
				REQUIRE(Pool.TextureCreates == Images && Pool.TextureReuses == 0);
				if (Round == Changed) REQUIRE(Pool.HeapReuses == 1 && Pool.HeapCreates == 0);
				else REQUIRE(Pool.HeapCreates == 1);
			}
			else
			{
				REQUIRE(Pool.TextureCreates == 0 && Pool.TextureReuses == Images && Pool.TextureDestroys == 0);
				REQUIRE(Pool.HeapCreates == 0 && Pool.HeapReuses == 1 && Pool.HeapDestroys == 0);
				REQUIRE(Stats.PlacementQueryCount == 0);
			}
			if (Fail)
			{
				REQUIRE(!RDG.WaitForSubmissions() && Run.GetStatus() == ERDGSubmitStatus::Failed);
			}
		};

		(void)Tasks.Advance(Tick++);
		const auto Initial = Inspect();
		for (unsigned I = 0; I < Slots; ++I) Schedule(Warm, I);
		const auto Before = Inspect();
		REQUIRE(Before.TextureCreates == Initial.TextureCreates + Images * Slots);
		REQUIRE(Before.HeapCreates == Initial.HeapCreates + Slots);
		const auto Start = Clock::now();
		for (unsigned Round = 1; Round < Changed; ++Round)
		{
			(void)Tasks.Advance(Tick++);
			for (unsigned I = 0; I < Slots; ++I) Schedule(Round, Round * Slots + I);
		}
		const auto After = Inspect();
		const auto Elapsed = std::chrono::duration<double, std::milli>(Clock::now() - Start).count();
		REQUIRE(After.TextureCreates == Before.TextureCreates && After.TextureDestroys == Before.TextureDestroys);
		REQUIRE(After.BufferCreates == Before.BufferCreates && After.BufferDestroys == Before.BufferDestroys);
		REQUIRE(After.HeapCreates == Before.HeapCreates && After.HeapDestroys == Before.HeapDestroys);
		REQUIRE(After.PlacementProbes == Before.PlacementProbes);

		for (unsigned Round = Changed; Round <= Retry; ++Round)
		{
			(void)Tasks.Advance(Tick++);
			if (Round == Retry) Schedule(Round, Round * Slots, true);
			for (unsigned I = 0; I < Slots; ++I) Schedule(Round, Round * Slots + I);
		}
		(void)Inspect();
		for (unsigned Index = 0; Index < Graphs; ++Index)
		{
			const auto& Seen = Observed[Index];
			const auto Round = Index / Slots;
			const auto& First = Observed[Index % Slots];
			const auto& Large = Observed[Grow * Slots + Index % Slots];
			const auto& Other = Observed[Round * Slots + (Index + 1) % Slots];
			for (auto H : Seen)
			{
				REQUIRE(H.IsValid() && std::count(Seen.begin(), Seen.end(), H) == 1);
				REQUIRE(std::find(Other.begin(), Other.end(), H) == Other.end());
				REQUIRE((std::find(First.begin(), First.end(), H) != First.end()) == (Round < Changed));
				REQUIRE((std::find(Large.begin(), Large.end(), H) != Large.end()) == (Round >= Grow));
			}
		}
		const auto Bad = Result.Mismatches([](unsigned I) { return Base + I / Words; });
		std::printf("case=texture-pool slots=%u steady=%u reuse=%u creates=%llu destroys=%llu probes=%llu "
			"steady_ms=%.3f changed=1 grown=1 rollback=1 words=%u mismatches=%u\n",
			Slots, (Changed - 1) * Slots, (Changed - 1) * Slots * Images,
			static_cast<unsigned long long>(After.TextureCreates - Before.TextureCreates),
			static_cast<unsigned long long>(After.TextureDestroys - Before.TextureDestroys),
			static_cast<unsigned long long>(After.PlacementProbes - Before.PlacementProbes),
			Elapsed, Graphs * Images * Words, Bad);
		REQUIRE(!Bad && Device.GetCounters().ValidationErrors == Errors);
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
			Init.FramesInFlight = Mode == 1 || Mode == 2 ? 3u : 2u;
			Init.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
			REQUIRE(Rhi->Initialize(std::move(Init)) && Rhi->GetSwapchainInfo().Surface == ERHISurfaceStatus::Unsupported);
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
				Run.TexturePool();
				Run.ChainAndFanout(*Compiler);
				Run.CrossGraphs();
				Run.WaitScope(false);
				Run.WaitScope(true);
				Run.SharedCapture();
				Run.ReaderIsolation(WorkerPool());
				Run.RecycledFailure();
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
			Failed |= Run.Failures != 0 || Rhi->GetCounters().ValidationErrors != 0;
		}
		Legacy->SetInt(0);
		Serial->SetInt(0);
		NoTimeline->SetInt(0);
		return Failed ? 1 : 0;
	}
};
}
MAHO_IMPLEMENT_ENGINE(FQueueStressApp)
