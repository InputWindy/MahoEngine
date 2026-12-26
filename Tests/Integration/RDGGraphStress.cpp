// Copyright (c) 2026 Maho Engine contributors.
// Headless Vulkan. Run every case even when one fails, keeping diagnostic output in the same log.
#include <EntryPoint.h>
#include <RDG/IRDG.h>
#include <RHI/IRHI.h>
#include <Runtime/EngineBase.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <semaphore>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using FClock = std::chrono::steady_clock;
static_assert(std::is_move_constructible_v<FRDGBuilder> && std::is_move_assignable_v<FRDGBuilder>);
static_assert(!std::is_copy_constructible_v<FRDGBuilder> && !std::is_copy_assignable_v<FRDGBuilder>);
constexpr auto Keep = ERDGPassFlags::NeverCull;

double Ms(FClock::time_point Start, FClock::time_point End)
{
	return std::chrono::duration<double, std::milli>(End - Start).count();
}

FRHITextureDesc Texture(std::uint32_t Width = 8)
{
	FRHITextureDesc T{};
	T.Width = Width;
	T.Height = 8;
	T.Format = ERHIFormat::R8G8B8A8_UNorm;
	T.Usage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc | ERHITextureUsage::Sampled;
	T.DebugName = "Graph.Target";
	return T;
}

FRHIBufferDesc Buffer(std::uint64_t Size = 64)
{
	FRHIBufferDesc B{};
	B.SizeBytes = Size;
	B.Usage = ERHIBufferUsage::Storage;
	B.Memory = ERHIMemoryUsage::GpuOnly;
	B.DebugName = "Graph.Scratch";
	return B;
}

void Require(bool Ok, const char* Expr)
{
	if (!Ok) throw std::runtime_error(Expr);
}

struct FGraphStress
{
	FTaskSystem& Tasks;
	IRHI& Rhi;
	IRDGService& Rdg;
	std::uint64_t Frame = 0;
	std::size_t Slot = 0;
	std::size_t ExpectedSlot = SIZE_MAX;
	std::uint64_t GraphId = 0;
	int Failures = 0;

	void Check(bool Ok, const char* Label)
	{
		if (!Ok)
		{
			++Failures;
			std::printf("RDG FAIL app=%llu graph=%llu slot=%zu %s\n", static_cast<unsigned long long>(Frame),
				static_cast<unsigned long long>(GraphId), Slot, Label);
		}
	}

	void Observe(const FRDGBuilder& Graph)
	{
		Require(Graph && Graph.IsValid(), "open graph");
		const auto Count = Rdg.GetSlotCount();
		Slot = Graph.GetSlot();
		Require(Slot < Count, "graph slot out of range");
		Check(ExpectedSlot == SIZE_MAX || Slot == ExpectedSlot, "slot must rotate by graph, independent of app frames");
		ExpectedSlot = (Slot + 1) % Count;
		Check(Graph.GetGraphId() > GraphId, "graph IDs must increase even after cancellation and restart");
		GraphId = Graph.GetGraphId();
	}

	FRDGBuilder Begin()
	{
		(void)Tasks.Advance(++Frame);
		FRDGBuilder Graph(Rdg, Tasks);
		Observe(Graph);
		return Graph;
	}

	bool ExecuteAndDrain(FRDGBuilder& Graph)
	{
		const bool Scheduled = Graph.Execute();
		Check(!Graph && !Graph.IsValid() && !Graph.GetGraphId() && Graph.GetSlot() == SIZE_MAX,
			"Execute must release the graph identity and slot");
		const bool Ok = Rdg.WaitForSubmissions();
		return Scheduled && Ok && Rdg.LastSubmitSucceeded();
	}

	FRDGGraphInspectSnapshot Snapshot()
	{
		FRDGGraphInspectSnapshot S;
		Require(Rdg.GetLastCompiledGraphSnapshot(S) && S.GraphId == GraphId && S.Slot == Slot, "snapshot");
		return S;
	}

	void StaleHandles()
	{
		FRDGTextureHandle OldT;
		FRDGBufferHandle OldB;
		{
			auto Graph = Begin();
			OldT = Graph.CreateTransientTexture(Texture());
			OldB = Graph.CreateTransientBuffer(Buffer());
			Require(OldT.IsValid() && OldB.IsValid(), "initial handles");
			Require(ExecuteAndDrain(Graph), "initial empty submit");
		}
		// Round one crosses slots. Round two uses the original slot after recycling.
		for (unsigned Round = 1; Round <= 2; ++Round)
		{
			auto Graph = Begin();
			const auto NewT = Graph.CreateTransientTexture(Texture(16));
			const auto NewB = Graph.CreateTransientBuffer(Buffer(128));
			const auto Selected = Graph.CreateTransientTexture(Texture(32));
			Require(Graph.SetPresentSource(Selected), "valid present source");
			const bool Replaced = Graph.SetPresentSource(OldT);
			const auto Width = Graph.GetTextureExtent(OldT).Width;
			const auto Size = Graph.GetBufferSize(OldB);
			bool ReadT = false, ReadB = false;
			const bool Added = Graph.AddPass("Stale", [&](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				ReadT = P.ReadTexture(OldT);
				ReadB = P.ReadBuffer(OldB);
				return [](const FRDGPassContext&) {};
			});
			std::printf("RDG stale delta=%u slot=%zu oldT=%u/%llu newT=%u/%llu oldB=%u/%llu newB=%u/%llu "
						"resolved=%u/%llu replaced=%d read=%d/%d add=%d fault=%d\n",
				Round, Slot, OldT.Index, static_cast<unsigned long long>(OldT.Generation), NewT.Index, static_cast<unsigned long long>(NewT.Generation),
				OldB.Index, static_cast<unsigned long long>(OldB.Generation), NewB.Index, static_cast<unsigned long long>(NewB.Generation),
				Width, static_cast<unsigned long long>(Size), Replaced, ReadT, ReadB, Added, Graph.HasBuildError());
			Check(!Replaced && Graph.GetPresentSource() == Selected, "stale present source must not replace selection");
			Check(!Width && !Size, "stale handles must not resolve to new resources");
			Check(!ReadT && !ReadB && !Added && Graph.HasBuildError(), "stale reads must fault the frame");
			// Never send a graph with an unexpectedly accepted stale alias to the driver.
			if (!Graph.HasBuildError()) Graph.Abort();
			else Check(!Graph.Execute(), "faulted graph must be rejected");
		}
	}

	void SetupFailures()
	{
		for (unsigned Kind = 0; Kind < 4; ++Kind)
		{
			std::atomic<int> Recorded{0};
			auto Graph = Begin();
			Require(Graph.AddPass("Admitted", [&](IRDGPassBuilder&) -> FRDGExecuteFn
			{
				return [&](const FRDGPassContext&) { ++Recorded; };
			}, Keep), "setup control");
			bool Added = false, Threw = false;
			try
			{
				if (Kind == 0)
					Added = Graph.AddPass("MissingSetup", {}, Keep);
				else
					Added = Graph.AddPass("InvalidSetup", [Kind](IRDGPassBuilder& P) -> FRDGExecuteFn
					{
						if (Kind == 1) throw std::runtime_error("injected setup error");
						if (Kind == 2) (void)P.WriteTexture({});
						if (Kind == 3) (void)P.WriteBuffer({UINT32_MAX, 1});
						return [](const FRDGPassContext&) {};
					}, Keep);
			}
			catch (...) { Threw = true; }
			const bool Fault = Graph.HasBuildError();
			const bool Accepted = ExecuteAndDrain(Graph);
			std::printf("RDG setup kind=%u added=%d threw=%d fault=%d submitted=%d recorded=%d\n",
				Kind, Added, Threw, Fault, Accepted, Recorded.load());
			Check(!Threw && !Added && Fault && !Accepted && Recorded == 0,
				"failed setup must reject the whole graph including previously admitted work");
		}
	}

	void Imports()
	{
		for (int Reverse = 0; Reverse < 2; ++Reverse)
		{
			auto Graph = Begin();
			const auto RhiTarget = Rdg.GetRenderTargetTexture("Target", Slot);
			Require(RhiTarget.IsValid(), "named target");
			const auto External = [&] { return Graph.ImportExternalTexture("Aliased", RhiTarget,
				Texture(), ERHITextureState::Undefined); };
			const auto Named = [&] { return Graph.ImportRenderTarget("Target"); };
			const auto A = Reverse ? External() : Named();
			const auto B = Reverse ? Named() : External();
			Require(A.IsValid() && B.IsValid(), "imports");
			Require(Graph.AddPass("Write", [A](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				(void)P.WriteTexture(A);
				return [](const FRDGPassContext&) {};
			}), "import write");
			Require(Graph.AddPass("Read", [B](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				(void)P.ReadTexture(B);
				return [](const FRDGPassContext&) {};
			}, Keep), "import read");
			Require(ExecuteAndDrain(Graph), "import submit");
			const auto S = Snapshot();
			Require(S.Passes.size() == 2, "import passes");
			std::printf("RDG alias externalFirst=%d nodes=%zu same=%d rawEdges=%zu\n",
				Reverse, S.Resources.size(), A == B, S.Passes[1].Dependencies.size());
			Check(A == B && S.Resources.size() == 1 &&
				  S.Passes[1].Dependencies == std::vector<std::uint32_t>{0},
				  "one physical texture requires one graph node and a RAW edge in either import order");
		}
		auto Graph = Begin();
		const auto RhiTarget = Rdg.GetRenderTargetTexture("Target", Slot);
		const auto A = Graph.ImportExternalTexture("A", RhiTarget, Texture(), ERHITextureState::ShaderRead);
		const auto B = Graph.ImportExternalTexture("B", RhiTarget, Texture(), ERHITextureState::ShaderRead);
		Check(A.IsValid() && A == B, "consistent texture import deduplication");
		const auto Bad = Graph.ImportExternalTexture("C", RhiTarget, Texture(16), ERHITextureState::ColorAttachment);
		std::printf("RDG conflict texture accepted=%d fault=%d\n", Bad.IsValid(), Graph.HasBuildError());
		Check(!Bad.IsValid() && Graph.HasBuildError(), "contradictory texture descriptor and state");
		Graph.Abort();

		const auto Raw = Rhi.CreateBuffer(Buffer());
		Require(Raw.IsValid(), "external buffer");
		auto Next = Begin();
		const auto BA = Next.ImportExternalBuffer("A", Raw, Buffer());
		const auto BB = Next.ImportExternalBuffer("B", Raw, Buffer());
		Check(BA.IsValid() && BA == BB, "consistent buffer import deduplication");
		const auto BadB = Next.ImportExternalBuffer("C", Raw, Buffer(128), ERHIBufferState::StorageReadWrite);
		std::printf("RDG conflict buffer accepted=%d fault=%d\n", BadB.IsValid(), Next.HasBuildError());
		Check(!BadB.IsValid() && Next.HasBuildError(), "contradictory buffer descriptor and state");
		Next.Abort();
		Rhi.DestroyBuffer(Raw);
	}

	void Restart(const FWorkerPool& Pool)
	{
		Check(Rdg.Initialize(Pool) && Rdg.GetSlotCount() == Rhi.GetFramesInFlight(),
			"frame configuration must come from the device");
		auto Late = Begin();
		(void)Tasks.Advance(++Frame);
		Check(!Late.Execute() && !Late, "do not execute an earlier graph in a different task epoch");

		unsigned Hijacked = 0, StillValid = 0, Resolved = 0;
		for (int Iter = 0; Iter < 12; ++Iter)
		{
			auto Old = Begin();
			auto T = Old.CreateTransientTexture(Texture());
			auto B = Old.CreateTransientBuffer(Buffer());
			Rdg.Shutdown();
			FRDGGraphInspectSnapshot SnapshotAfterStop;
			Check(!Rdg.GetLastCompiledGraphSnapshot(SnapshotAfterStop), "stale snapshot after shutdown");
			if (Old || Old.IsValid()) ++StillValid;
			Require(Rdg.Initialize(Pool), "restart after abort");
			ExpectedSlot = SIZE_MAX;
			if (Iter % 2 == 1) (void)Tasks.Advance(++Frame);
			auto Next = Begin();
			Require(Next.CreateTransientTexture(Texture(16)).IsValid()
				&& Next.CreateTransientBuffer(Buffer(128)).IsValid(), "restarted resources");
			if (Next.GetTextureExtent(T).Width || Next.GetBufferSize(B)) ++Resolved;
			bool Stolen = false;
			switch (Iter % 3)
			{
			case 0: Old.Abort(); break;
			case 1: Stolen = Old.Execute(); break;
			default: Old = std::move(Next); Next = std::move(Old); break;
			}
			const bool NextOk = ExecuteAndDrain(Next);
			if (!NextOk || Stolen) ++Hijacked;
		}
		std::printf("RDG restarts=12 stale_graphs=%u hijacked=%u stale_resources=%u\n", StillValid, Hijacked, Resolved);
		Check(!StillValid && !Hijacked && !Resolved, "old scopes and resources must expire on shutdown");
	}

	void SparseTargets()
	{
		auto Graph = Begin();
		Check(Graph.GetSwapchainExtent().Width == Rhi.GetSwapchainExtent().Width
			&& Graph.GetSwapchainExtent().Height == Rhi.GetSwapchainExtent().Height,
			"headless graph fabricated a swapchain extent");
		const auto First = Graph.ImportRenderTarget("Target");
		Require(First.IsValid() && Rdg.CreateOrResizeRenderTarget("Target", Texture(24)), "resize");
		Check(First == Graph.ImportRenderTarget("Target") && Graph.GetTextureExtent(First).Width == 8,
			"a graph must retain its first import across resize");
		Graph.Abort();
		auto Next = Begin();
		Check(Next.GetTextureExtent(Next.ImportRenderTarget("Target")).Width == 24, "resize visible next graph");
		Next.Abort();
		auto Last = Begin();
		Require(Rdg.DestroyRenderTarget("Target"), "remove before first import");
		Check(!Last.ImportRenderTarget("Target").IsValid(), "removed target must not be resurrected by a snapshot");
		Last.Abort();

		std::vector<std::string> Names;
		for (unsigned Count : {0u, 64u, 512u})
		{
			while (Names.size() < Count)
			{
				Names.push_back("RenderTarget.Persistent." + std::to_string(Names.size()));
				Require(Rdg.CreateOrResizeRenderTarget(Names.back(), Texture()), "named target");
			}
			std::array<double, 256> Samples{};
			for (std::size_t N = 0; N < Samples.size() + 16; ++N)
			{
				(void)Tasks.Advance(++Frame);
				const auto Start = FClock::now();
				FRDGBuilder Open(Rdg, Tasks);
				Require(Open.IsValid(), "sparse graph");
				if (Count) Require(Open.ImportRenderTarget(Names.back()).IsValid(), "one active target");
				if (N >= 16) Samples[N - 16] = 1000.0 * Ms(Start, FClock::now());
				Observe(Open);
				Open.Abort();
			}
			std::sort(Samples.begin(), Samples.end());
			std::printf("RDG begin targets=%u n=256 us p50=%.2f p95=%.2f\n", Count, Samples[127], Samples[243]);
		}
		for (const auto& Name : Names) Require(Rdg.DestroyRenderTarget(Name), "destroy named");
		Check(!Rdg.GetRenderTargetCount(), "target leak");
	}

	void Pruning()
	{
		constexpr unsigned DeadCount = 8192;
		std::atomic<unsigned> Recorded{0};
		auto Graph = Begin();
		auto Scratch = Graph.CreateTransientBuffer(Buffer());
		for (unsigned I = 0; I < DeadCount; ++I)
		{
			const auto Next = Graph.CreateTransientBuffer(Buffer());
			Require(Graph.AddPass("DeadBranch", [&, I, Scratch, Next](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				if (I) (void)P.ReadBuffer(Scratch);
				(void)P.WriteBuffer(Next);
				return [&](const FRDGPassContext&) { ++Recorded; };
			}), "dead branch setup");
			Scratch = Next;
		}
		auto Shared = Graph.CreateTransientBuffer(Buffer());
		for (unsigned I = 0; I < 4; ++I)
		{
			Require(Graph.AddPass("LiveBranch", [&, I, Shared](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				if (I == 0 || I == 3) (void)P.WriteBuffer(Shared);
				else (void)P.ReadBuffer(Shared);
				return [&](const FRDGPassContext&) { ++Recorded; };
			}, Keep), "live branch setup");
		}
		const auto Start = FClock::now();
		Require(ExecuteAndDrain(Graph), "prune submit");
		const double Elapsed = Ms(Start, FClock::now());
		const auto S = Snapshot();
		Require(S.Passes.size() == DeadCount + 4, "snapshot size");
		const auto& Final = S.Passes.back().Dependencies;
		const auto& Read = S.Passes[DeadCount + 1].Dependencies;
		Check(S.Stats.CulledPassCount == DeadCount && Recorded == 4, "culled work should never execute");
		Check(Read == std::vector<std::uint32_t>{DeadCount} && Final.size() == 3
			&& std::find(Final.begin(), Final.end(), DeadCount) != Final.end()
			&& std::find(Final.begin(), Final.end(), DeadCount + 1) != Final.end()
			&& std::find(Final.begin(), Final.end(), DeadCount + 2) != Final.end(), "RAW WAW WAR");
		std::printf("RDG dead=%u recorded=%u submit_and_drain_ms=%.3f\n",
			S.Stats.CulledPassCount, Recorded.load(), Elapsed);
	}

	struct FOutput
	{
		IRHI& Device;
		IRDGService& Graph;
		FRHIBufferHandle Handle;
		~FOutput()
		{
			if (!Handle.IsValid()) return;
			(void)Graph.WaitForSubmissions();
			Device.DestroyBuffer(Handle);
		}
	};

	enum class EDriver { Standalone, Application, Alternate };

	void CopyGraphs(EDriver Driver, unsigned Count)
	{
		const auto AppFrame = Tasks.Frame();
		using FMarker = std::array<std::uint32_t, 4>;
		constexpr auto Bytes = sizeof(FMarker);
		auto Desc = Buffer(Bytes);
		Desc.Memory = ERHIMemoryUsage::CpuToGpu;
		Desc.Usage = ERHIBufferUsage::TransferSrc;
		auto Output = Buffer(Count * Bytes);
		Output.Usage = ERHIBufferUsage::TransferSrc | ERHIBufferUsage::TransferDst;
		std::vector<FMarker> Expected(Count), Actual(Count);
		std::atomic<unsigned> Recorded{0}, Wrong{0};
		FOutput Dest{Rhi, Rdg, Rhi.CreateBuffer(Output)};
		Require(Dest.Handle.IsValid(), "multi-graph output");
		FRDGBufferHandle Previous{};
		const auto Start = FClock::now();
		for (unsigned N = 0; N < Count; ++N)
		{
			const bool Internal = Driver == EDriver::Standalone || (Driver == EDriver::Alternate && N % 2);
			auto Graph = Internal ? FRDGBuilder(Rdg) : FRDGBuilder(Rdg, Tasks);
			Observe(Graph);
			const auto Id = Graph.GetGraphId();
			const auto Index = Graph.GetSlot();
			Expected[N] = {static_cast<std::uint32_t>(Id), static_cast<std::uint32_t>(Id >> 32),
				static_cast<std::uint32_t>(Index), 0xa5000000u + N};
			const auto Src = Graph.CreateTransientBuffer(Desc, std::as_bytes(std::span(Expected[N])));
			const auto Out = Graph.ImportExternalBuffer("Result", Dest.Handle, Output, ERHIBufferState::Undefined);
			Require(Src.IsValid() && Out.IsValid(), "graph copy resources");
			if (Previous.IsValid())
			{
				Check(!Graph.GetBufferSize(Previous), "same application frame resolved another graph's handle");
			}
			Previous = Src;
			Require(Graph.AddPass("GraphCopy", [=, &Recorded, &Wrong](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				if (!P.ReadBuffer(Src, ERHIBufferState::TransferSrc)
					|| !P.WriteBuffer(Out, ERHIBufferState::TransferDst)) return {};
				return [=, &Recorded, &Wrong](const FRDGPassContext& C)
				{
					if (C.GraphId != Id || C.Slot != Index) ++Wrong;
					++Recorded;
					C.CommandList.CopyBuffer(C.GetRHIBuffer(Src), C.GetRHIBuffer(Out), Bytes, 0, N * Bytes);
				};
			}), "graph copy declaration");
			Check(Graph.GetGraphId() == Id && Graph.GetSlot() == Index, "unstable graph identity");
			Require(Graph.Execute() && !Graph.IsValid(), "graph copy execute");
			Check(Rdg.GetLastSubmitTaskHandle().IsValid() == !Internal, "submit task exposed across task systems");
			Check(!Graph.Execute(), "executing a consumed graph twice");
			const auto S = Snapshot();
			Check(S.Stats.ExecutedPassCount == 1, "copy culled");
		}
		// On the same graphics queue the next graph can consume the external
		// result directly. Declare its actual previous state, without a CPU drain.
		FOutput Mirror{Rhi, Rdg, {}};
		if (Driver == EDriver::Application)
		{
			Mirror.Handle = Rhi.CreateBuffer(Output);
			Require(Mirror.Handle.IsValid(), "copy mirror allocation");
			FRDGBuilder Consumer(Rdg, Tasks, {ERDGQueuePolicy::GraphicsOnly});
			Observe(Consumer);
			const auto Src = Consumer.ImportExternalBuffer("Written", Dest.Handle, Output, ERHIBufferState::TransferDst);
			const auto Out = Consumer.ImportExternalBuffer("Mirror", Mirror.Handle, Output, ERHIBufferState::Undefined);
			Require(Consumer.AddPass("ConsumeCopies", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				if (!P.ReadBuffer(Src, ERHIBufferState::TransferSrc)
					|| !P.WriteBuffer(Out, ERHIBufferState::TransferDst)) return {};
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.CopyBuffer(C.GetRHIBuffer(Src), C.GetRHIBuffer(Out), Output.SizeBytes);
				};
			}) && Consumer.Execute(), "consume prior graph writes");
			Check(Snapshot().Passes.front().BufferBarrierCount > 0, "missing external buffer barrier");
		}
		Require(Rdg.WaitForSubmissions() && Rdg.LastSubmitSucceeded() && Rhi.WaitIdle(), "graph copy completion");
		const auto Result = Mirror.Handle.IsValid() ? Mirror.Handle : Dest.Handle;
		Require(Rhi.ReadbackBuffer(Result, std::as_writable_bytes(std::span(Actual))), "graph copy readback");
		Check(Recorded == Count && !Wrong && Actual == Expected, "cross-graph data or identity mismatch");
		Check(Tasks.Frame() == AppFrame, "RDG advanced the caller's task system");
		std::printf("RDG driver=%s app=%llu graphs=%u slots=%zu recorded=%u wrong=%u match=%d ms=%.3f\n",
			Driver == EDriver::Standalone ? "internal" : Driver == EDriver::Application ? "application" : "alternating",
			static_cast<unsigned long long>(AppFrame), Count, Rdg.GetSlotCount(), Recorded.load(), Wrong.load(),
			Actual == Expected, Ms(Start, FClock::now()));
	}

	void TaskOwnership()
	{
		auto Ready = std::make_shared<std::atomic<bool>>(false);
		const auto Producer = Tasks.AddTask("CPU.Producer", [Ready](FTaskBuilder&)
		{
			return [Ready] { Ready->store(true); };
		});
		Require(Producer.IsValid(), "CPU producer");
		const auto Epoch = Rhi.GetCurrentFrameEpoch();
		for (bool Custom : {false, true})
		{
			FRDGBuilder Graph(Rdg);
			Observe(Graph);
			const bool Added = Graph.AddPass("ForeignTask", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				if (Custom) P.AddCpuClaim([=](FTaskBuilder& B) { B.DependsOn(Producer); });
				else P.DependsOnCpuTask(Producer);
				return [](const FRDGPassContext&) {};
			}, Keep);
			Check(Added == Custom && !Graph.Execute(), "foreign task accepted by standalone graph");
		}
		Check(Rhi.GetCurrentFrameEpoch() == Epoch, "foreign dependency reached the GPU");
		FRDGBuilder Graph(Rdg, Tasks);
		Observe(Graph);
		std::atomic<bool> Ordered{false};
		Require(Graph.AddPass("LocalTask", [&](IRDGPassBuilder& P) -> FRDGExecuteFn
		{
			P.DependsOnCpuTask(Producer);
			return [&](const FRDGPassContext&) { Ordered.store(Ready->load()); };
		}, Keep), "local task dependency");
		Require(ExecuteAndDrain(Graph) && Ordered.load(), "CPU dependency order");
	}

	void Ownership()
	{
		FRDGBuilder Empty;
		Check(!Empty && !Empty.IsValid() && !Empty.GetGraphId() && Empty.GetSlot() == SIZE_MAX
			&& !Empty.Execute(), "empty graph retained an identity or executed");
		Empty.Abort();
		const auto Epoch = Rhi.GetCurrentFrameEpoch();
		const auto Previous = Snapshot().GraphId;
		FRDGTextureHandle Old{};
		for (unsigned N = 0; N < 24; ++N)
		{
			std::weak_ptr<int> Token;
			{
				auto Candidate = N % 2 ? FRDGBuilder(Rdg) : FRDGBuilder(Rdg, Tasks);
				Observe(Candidate);
				auto Probe = std::make_shared<int>(0);
				Token = Probe;
				const auto T = Candidate.CreateTransientTexture(Texture());
				Require(T.IsValid(), "owned texture");
				if (Old.IsValid()) Check(!Candidate.GetTextureExtent(Old).Width, "aborted handle revived");
				Old = T;
				Require(Candidate.AddPass("Cancelled", [&](IRDGPassBuilder& P) -> FRDGExecuteFn
				{
					if (!P.WriteTexture(T)) return {};
					return [Capture = std::move(Probe)](const FRDGPassContext&) { ++*Capture; };
				}, Keep), "cancellable pass");
				FRDGBuilder Moved(std::move(Candidate));
				Check(!Candidate && !Candidate.Execute(), "moved-from graph retained execution rights");
				Candidate.Abort();
				FRDGBuilder Owner;
				Owner = std::move(Moved);
				Check(!Moved && Owner && Owner.GetGraphId() == GraphId && Owner.GetSlot() == Slot
					&& Owner.GetTextureExtent(T).Width == 8 && !Token.expired(), "move lost graph or captures");
				if (N % 3)
				{
					Owner.Abort();
					Owner.Abort();
					Check(!Owner && !Owner.Execute(), "abort did not consume graph");
				}
			}
			Check(Token.expired(), "cancelled graph retained a closure");
		}
		FRDGGraphInspectSnapshot Last{};
		Check(Rhi.GetCurrentFrameEpoch() == Epoch && Rdg.GetLastCompiledGraphSnapshot(Last)
			&& Last.GraphId == Previous, "cancellation published or submitted a graph");
		FRDGBuilder Stale(Rdg, Tasks);
		Observe(Stale);
		Require(Stale.CreateTransientTexture(Texture()).IsValid(), "same-frame replacement");
		bool Accepted = false;
		const bool Added = Stale.AddPass("CancelledHandle", [&](IRDGPassBuilder& P) -> FRDGExecuteFn
		{
			Accepted = P.ReadTexture(Old);
			return [](const FRDGPassContext&) {};
		}, Keep);
		Check(!Accepted && !Added && Stale.HasBuildError(), "same-frame graph accepted a cancelled handle");
		Check(!Stale.Execute() && !Stale && Rhi.GetCurrentFrameEpoch() == Epoch, "stale graph reached the device");
		FRDGBuilder Outer(Rdg, Tasks);
		Observe(Outer);
		Check(!FRDGBuilder(Rdg) && !FRDGBuilder(Rdg, Tasks), "nested graph acquired an active builder");
		Require(Outer && ExecuteAndDrain(Outer), "rejected nested graph invalidated its owner");
	}

	void InitialBufferData()
	{
		constexpr unsigned Width = 16, Short = 3, Count = 16, Rounds = 12;
		auto Desc = Buffer(Width * sizeof(std::uint32_t));
		Desc.Usage = ERHIBufferUsage::TransferSrc;
		Desc.Memory = ERHIMemoryUsage::CpuToGpu;
		Desc.DebugName = "Initialized";
		const auto Blocking = Rhi.GetBlockingUploadCount();

		for (const auto Kind : {ERHIMemoryUsage::GpuOnly, ERHIMemoryUsage::GpuToCpu, ERHIMemoryUsage::CpuToGpu})
		{
			const auto Epoch = Rhi.GetCurrentFrameEpoch();
			auto Graph = Begin();
			auto Invalid = Desc;
			Invalid.Memory = Kind;
			std::array<std::byte, Width * sizeof(std::uint32_t) + 1> Data{};
			const auto Size = Kind == ERHIMemoryUsage::CpuToGpu ? Data.size() : 1u;
			const auto Bad = Graph.CreateTransientBuffer(Invalid, std::span(Data).first(Size));
			Check(!Bad.IsValid() && Graph.HasBuildError(), "invalid initial data must fault the graph");
			Check(!ExecuteAndDrain(Graph) && Rhi.GetCurrentFrameEpoch() == Epoch, "invalid initial data reached submission");
		}

		// Every copy has a distinct slice, including across frames. Keep both render slots in
		// flight and read back once, so premature reuse cannot be hidden by per-frame waits.
		constexpr auto WordCount = Rounds * Count / 2 * (Width + Short);
		auto DestDesc = Buffer(WordCount * sizeof(std::uint32_t));
		DestDesc.Usage = ERHIBufferUsage::TransferSrc | ERHIBufferUsage::TransferDst;
		FOutput Dest{Rhi, Rdg, Rhi.CreateBuffer(DestDesc)};
		Require(Dest.Handle.IsValid(), "initial data output");
		std::vector<std::uint32_t> Expected;
		Expected.reserve(WordCount);
		const auto Allocations = [&] { return Rdg.GetTransientBufferCreateCount() + Rdg.GetTransientBufferReuseCount(); };
		const auto Before = Allocations();
		for (unsigned Round = 0; Round < Rounds; ++Round)
		{
			auto Graph = Begin();
			const auto Out = Graph.ImportExternalBuffer("Result", Dest.Handle, DestDesc, ERHIBufferState::Undefined);
			Require(Out.IsValid(), "initial data output import");
			const std::array<std::uint32_t, Width> Zero{};
			const auto Unused = Graph.CreateTransientBuffer(Desc, std::as_bytes(std::span(Zero)));
			const auto Dead = Graph.CreateTransientBuffer(DestDesc);
			Require(Unused.IsValid() && Dead.IsValid(), "dead initial data");
			Require(Graph.AddPass("DeadUpload", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				Require(P.ReadBuffer(Unused, ERHIBufferState::TransferSrc)
					&& P.WriteBuffer(Dead, ERHIBufferState::TransferDst), "dead declaration");
				return [](const FRDGPassContext&) {};
			}), "dead initial-data branch");
			for (unsigned I = 0; I < Count; ++I)
			{
				// Vary prefix lengths even on reuse of the same slot and description.
				const auto Length = (I + Round / 2) % 2 ? Short : Width;
				const auto Offset = Expected.size() * sizeof(std::uint32_t);
				const auto Bytes = Length * sizeof(std::uint32_t);
				FRDGBufferHandle Src{};
				{
					std::array<std::uint32_t, Width> Words{};
					for (unsigned J = 0; J < Length; ++J)
					{
						Words[J] = 1 + (Round * Count + I) * Width + J;
						Expected.push_back(Words[J]);
					}
					Src = Graph.CreateTransientBuffer(Desc, std::as_bytes(std::span(Words).first(Length)));
					Words.fill(0xdeadbeefu);
				}
				Require(Src.IsValid() && Graph.GetBufferSize(Src) == Desc.SizeBytes, "initial data capacity");
				Require(Graph.AddPass("ReadPrefix", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
				{
					Require(P.ReadBuffer(Src, ERHIBufferState::TransferSrc)
						&& P.WriteBuffer(Out, ERHIBufferState::TransferDst), "initial data copy access");
					return [=](const FRDGPassContext& C)
					{
						C.CommandList.CopyBuffer(C.GetRHIBuffer(Src), C.GetRHIBuffer(Out), Bytes, 0, Offset);
					};
				}), "initial data copy setup");
			}
			Require(Graph.Execute(), "initial data submit");
			const auto S = Snapshot();
			Check(S.Stats.TransientBufferCount == Count && S.Stats.CulledPassCount == 1
				&& S.Stats.PlacementQueryCount == 1 && !S.Passes.front().bAlive,
				"culled initial data must not allocate");
		}
		Require(Rdg.WaitForSubmissions() && Rdg.LastSubmitSucceeded() && Rhi.WaitIdle(), "initial data drain");
		const auto Uploads = Rhi.GetBlockingUploadCount() - Blocking;
		Check(Uploads == 0 && Allocations() - Before == Rounds * Count, "unexpected blocking upload or allocation");
		std::vector<std::uint32_t> Actual(WordCount);
		Require(Rhi.ReadbackBuffer(Dest.Handle, std::as_writable_bytes(std::span(Actual))), "prefix readback");
		Check(Actual == Expected, "initial data changed across buffers, caller lifetime or render slot reuse");
		std::printf("RDG initial data frames=%u live=%u words=%zu blocking=%llu match=%d\n",
			Rounds, Count, Actual.size(), static_cast<unsigned long long>(Uploads), Actual == Expected);
	}

	// Same descriptions, pass count and GPU work in both cases. Moving the
	// copies changes only the intervals that the heap planner must place.
	void LiveBuffers(unsigned Count, bool Overlap)
	{
		constexpr unsigned Bytes = 64;
		auto Desc = Buffer(Bytes);
		Desc.Usage = ERHIBufferUsage::TransferSrc | ERHIBufferUsage::TransferDst;
		auto DestDesc = Desc;
		DestDesc.SizeBytes = Count * Bytes;
		FOutput Dest{Rhi, Rdg, Rhi.CreateBuffer(DestDesc)};
		Require(Dest.Handle.IsValid(), "stress output");
		auto Graph = Begin();
		const auto Out = Graph.ImportExternalBuffer("Result", Dest.Handle, DestDesc, ERHIBufferState::Undefined);
		Require(Out.IsValid(), "stress output import");
		std::vector<FRDGBufferHandle> Buffers(Count);
		const auto Copy = [&](unsigned I)
		{
			const auto Source = Buffers[I];
			Require(Graph.AddPass("Copy", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				Require(P.ReadBuffer(Source, ERHIBufferState::TransferSrc)
					&& P.WriteBuffer(Out, ERHIBufferState::TransferDst), "copy declarations");
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.CopyBuffer(C.GetRHIBuffer(Source), C.GetRHIBuffer(Out), Bytes, 0, I * Bytes);
				};
			}), "copy setup");
		};
		for (unsigned I = 0; I < Count; ++I)
		{
			const auto B = Buffers[I] = Graph.CreateTransientBuffer(Desc);
			Require(B.IsValid(), "transient declaration");
			Require(Graph.AddPass("Fill", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				Require(P.WriteBuffer(B, ERHIBufferState::TransferDst), "fill declaration");
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.FillBuffer(C.GetRHIBuffer(B), 0, Bytes, I + 1);
				};
			}), "fill setup");
			if (!Overlap) Copy(I);
		}
		if (Overlap) for (unsigned I = 0; I < Count; ++I) Copy(I);
		const auto Start = FClock::now();
		Require(Graph.Execute(), "live submit");
		const auto Scheduled = FClock::now();
		Require(Rdg.WaitForSubmissions() && Rdg.LastSubmitSucceeded(), "live submitted");
		const auto Submitted = FClock::now();
		Require(Rhi.WaitIdle(), "live GPU completion");
		std::vector<std::uint32_t> Words(Count * Bytes / sizeof(std::uint32_t));
		Require(Rhi.ReadbackBuffer(Dest.Handle, std::as_writable_bytes(std::span(Words))), "live readback");
		const auto Done = FClock::now();
		unsigned Bad = 0;
		for (std::size_t I = 0; I < Words.size(); ++I)
		{
			if (Words[I] != I / (Bytes / sizeof(std::uint32_t)) + 1) ++Bad;
		}
		const auto S = Snapshot();
		const auto Aliases = std::count_if(S.Passes.begin(), S.Passes.end(),
			[](const auto& Pass) { return Pass.bNeedsAliasingBarrier; });
		Check(S.Stats.TransientBufferCount == Count && S.Stats.ExecutedPassCount == Count * 2
			&& S.Stats.SubmitBatchCount == 1 && Bad == 0, "live buffer count and contents");
		if (S.Stats.UnaliasedTransientBytes)
		{
			Check(Overlap ? Aliases == 0 && S.Stats.AliasedHeapBytes >= S.Stats.UnaliasedTransientBytes
				: Aliases == Count - 1 && S.Stats.AliasedHeapBytes * Count == S.Stats.UnaliasedTransientBytes,
				"overlap must retain independent ranges, disjoint intervals can reuse the first range");
		}
		Check(S.Stats.PlacementQueryCount == 1, "identical buffers require one backend placement query");
		std::printf("RDG live=%u overlap=%d passes=%u heap=%llu/%llu alias_barriers=%zu bad=%u queries=%u "
			"schedule_ms=%.3f submit_ms=%.3f gpu_readback_ms=%.3f\n", Count, Overlap,
			S.Stats.ExecutedPassCount, static_cast<unsigned long long>(S.Stats.AliasedHeapBytes),
			static_cast<unsigned long long>(S.Stats.UnaliasedTransientBytes),
			static_cast<std::size_t>(Aliases), Bad, S.Stats.PlacementQueryCount, Ms(Start, Scheduled), Ms(Scheduled, Submitted), Ms(Submitted, Done));
	}

	void PassDeclarations()
	{
		using T = ERHITextureState;
		using B = ERHIBufferState;
		for (unsigned Kind = 0; Kind < 10; ++Kind)
		{
			auto Graph = Begin();
			const auto Tex = Graph.CreateTransientTexture(Texture());
			const auto Buf = Graph.CreateTransientBuffer(Buffer());
			bool Accepted = false, Failed = false;
			const bool Added = Graph.AddPass("Conflict", [&](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				switch (Kind)
				{
				case 0: Accepted = P.ReadTexture(Tex) && P.WriteTexture(Tex); break;
				case 1: Accepted = P.WriteTexture(Tex) && P.ReadTexture(Tex); break;
				case 2: Accepted = P.ReadBuffer(Buf) && P.WriteBuffer(Buf); break;
				case 3: Accepted = P.WriteBuffer(Buf) && P.ReadBuffer(Buf); break;
				case 4: Accepted = P.WriteTexture(Tex, T::ShaderRead); break;
				case 5: Accepted = P.WriteBuffer(Buf, B::ShaderRead); break;
				case 6: Accepted = P.ReadTexture(Tex, T::TransferDst); break;
				case 7: Accepted = P.ReadBuffer(Buf, B::TransferDst); break;
				case 8: Accepted = P.ReadTexture(Tex, static_cast<T>(255)); break;
				case 9: Accepted = P.WriteBuffer(Buf, static_cast<B>(255)); break;
				}
				Failed = P.HasError();
				return [](const FRDGPassContext&) {};
			}, Keep);
			const bool Fault = Graph.HasBuildError();
			// Never submit malformed declarations on a backend that still accepts them.
			if (!Fault) Graph.Abort();
			else Check(!Graph.Execute(), "faulted declaration must reject submit");
			std::printf("RDG conflict kind=%u accepted=%d error=%d added=%d fault=%d\n",
				Kind, Accepted, Failed, Added, Fault);
			Check(!Accepted && Failed && !Added && Fault, "conflicting or invalid pass access");
		}
		{
			auto FirstRead = Begin();
			const auto Target = FirstRead.CreateTransientTexture(Texture());
			Require(FirstRead.SetPresentSource(Target), "present source");
			Require(FirstRead.AddPass("LoadUndefined", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				Require(P.ReadTexture(Target, T::ColorAttachment) && P.WriteTexture(Target)
					&& P.WriteTexture(Target, T::ColorAttachment), "same attachment state");
				return [](const FRDGPassContext&) {};
			}), "mixed attachment access");
			Check(!FirstRead.Execute(), "merged write hid an uninitialized present-source read");
		}
		auto Graph = Begin();
		auto Desc = Texture();
		Desc.Usage = Desc.Usage | ERHITextureUsage::Storage;
		Desc.DebugName = "Image";
		const auto Tex = Graph.CreateTransientTexture(Desc);
		const auto Buf = Graph.CreateTransientBuffer(Buffer());
		Require(Graph.AddPass("Init", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
		{
			Require(P.WriteTexture(Tex, T::StorageWrite) && P.WriteBuffer(Buf), "initial writes");
			Require(P.WriteTexture(Tex, T::StorageWrite) && P.WriteBuffer(Buf, B::Undefined), "same writes");
			return [](const FRDGPassContext&) {};
		}), "init");
		for (bool WriteFirst : {false, true})
		{
			Require(Graph.AddPass("Repeated", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				for (unsigned I = 0; I < 4096; ++I)
				{
					if ((I % 2 == 0) == WriteFirst)
						Require(P.WriteBuffer(Buf) && P.WriteTexture(Tex, T::StorageWrite), "repeat writes");
					else
						Require(P.ReadBuffer(Buf, B::StorageReadWrite) && P.ReadTexture(Tex, T::StorageWrite), "repeat reads");
				}
				return [](const FRDGPassContext&) {};
			}), "read/write declaration");
		}
		Require(Graph.AddPass("Observer", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
		{
			Require(P.ReadBuffer(Buf, B::StorageReadWrite) && P.ReadTexture(Tex, T::StorageWrite), "observe");
			Require(P.ReadBuffer(Buf, B::StorageReadWrite) && P.ReadTexture(Tex, T::StorageWrite), "same reads");
			return [](const FRDGPassContext&) {};
		}, Keep), "observer");
		Require(ExecuteAndDrain(Graph), "duplicate access submit");
		const auto S = Snapshot();
		Require(S.Passes.size() == 4 && S.Stats.ExecutedPassCount == 4, "merged liveness");
		const std::vector<std::string> Both{"Image", "Graph.Scratch"};
		Check(S.Passes.front().WriteResources == Both && S.Passes.front().ReadResources.empty(),
			"write-only access must be unique");
		for (unsigned I = 1; I < 4; ++I)
		{
			const auto& P = S.Passes[I];
			std::printf("RDG normalized pass=%u read=%zu write=%zu edges=%zu barriers=%u/%u\n", I,
				P.ReadResources.size(), P.WriteResources.size(), P.Dependencies.size(), P.ImageBarrierCount, P.BufferBarrierCount);
			Check(P.Dependencies == std::vector<std::uint32_t>{I - 1}
				&& P.ImageBarrierCount == 1 && P.BufferBarrierCount == 1, "one dependency and one barrier per resource");
			Check(P.ReadResources == Both && (I == 3 ? P.WriteResources.empty() : P.WriteResources == Both),
				"snapshot must retain both access modes without duplicates");
		}
	}

	void PassVisibility()
	{
		const auto Before = Rhi.GetCurrentFrameEpoch();
		for (unsigned Kind = 0; Kind < 2; ++Kind)
		{
			auto Graph = Begin();
			const auto Tex = Graph.CreateTransientTexture(Texture());
			const auto Buf = Graph.CreateTransientBuffer(Buffer());
			std::atomic<unsigned> Resolved{0};
			Require(Graph.AddPass("Owner", [=, &Resolved](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				if (!P.WriteTexture(Tex) || !P.WriteBuffer(Buf)) return {};
				return [=, &Resolved](const FRDGPassContext& C)
				{
					if (C.GetRHITexture(Tex).IsValid() && C.GetRHIBuffer(Buf).IsValid()) Resolved |= 1;
				};
			}, Keep), "pass-local owner");
			Require(Graph.AddPass("Undeclared", [=, &Resolved](IRDGPassBuilder&) -> FRDGExecuteFn
			{
				return [=, &Resolved](const FRDGPassContext& C)
				{
					const bool Visible = Kind ? C.GetRHITexture(Tex).IsValid() : C.GetRHIBuffer(Buf).IsValid();
					Resolved |= Visible ? 4u : 2u;
				};
			}, Keep), "undeclared lookup");
			Require(Graph.Execute(), "schedule undeclared lookup");
			const auto Submitted = Rdg.WaitForSubmissions();
			Check(!Submitted && !Rdg.LastSubmitSucceeded() && Resolved == 3
				&& Rhi.GetCurrentFrameEpoch() == Before, "undeclared resource escaped its pass");
		}
	}

	void TimingPolicy()
	{
		// With two slots, "After" reuses the measured "Old" slot immediately
		// after the other slot disabled timings. Its results must stay hidden.
		const auto Capacity = Rhi.GetMaxGpuIntervalsPerSlot();
		std::vector<std::uint64_t> LastSource(Rdg.GetSlotCount());
		(void)Tasks.Advance(++Frame);
		const auto RunTimed = [&](const char* Name, bool Enabled, const char* Expected)
		{
			FRDGBuilder Graph(Rdg, Tasks, { ERDGQueuePolicy::GraphicsOnly, Enabled });
			Observe(Graph);
			const auto Source = std::exchange(LastSource[Slot], Enabled ? GraphId : 0);
			Require(Graph.AddPass(Name, [](IRDGPassBuilder&) -> FRDGExecuteFn
			{
				return [](const FRDGPassContext&) {};
			}, Keep), "timing pass");
			Require(ExecuteAndDrain(Graph), "timing submit");
			Check(Snapshot().Stats.TimedPassCount == (Enabled && Capacity ? 1u : 0u), "interval count");
			std::vector<FRDGPassGpuTiming> Results{{ "stale", 1.0 }};
			const bool Available = Rdg.GetLastGraphGpuTimings(Results);
			if (Capacity && Expected)
			{
				Check(Available && Results.size() == 1 && Results.front().PassName == Expected
					&& Source != 0 && Source < GraphId && Results.front().GraphId == Source
					&& Results.front().DurationMs >= 0.0, "timing paired with previous slot");
			}
			else Check(!Available && Results.empty(), "disabled or stale timing became visible");
		};
		RunTimed("Off", false, nullptr);
		RunTimed("First", true, nullptr);
		RunTimed("Second", true, nullptr);
		RunTimed("Old", true, "First");
		RunTimed("Clear", false, nullptr);
		RunTimed("After", true, nullptr);
		RunTimed("Later", true, nullptr);
		RunTimed("Valid", true, "After");
		RunTimed("Disable", false, nullptr);
		RunTimed("StillOff", false, nullptr);
		std::printf("RDG timing switch capacity=%u slots=%zu\n", Capacity, Rdg.GetSlotCount());
	}

	void Reentrancy(const FWorkerPool& Pool)
	{
		// These callbacks intentionally violate the non-reentrancy contract. Every case
		// must fail closed without publishing the partial graph or mutating another graph.
		auto First = Begin();
		const auto Buf = First.CreateTransientBuffer(Buffer());
		bool Reopened = false;
		const bool Added = First.AddPass("AbortDuringSetup", [&](IRDGPassBuilder& P) -> FRDGExecuteFn
		{
			(void)P.WriteBuffer(Buf);
			First.Abort();
			Reopened = FRDGBuilder(Rdg, Tasks).IsValid() || FRDGBuilder(Rdg).IsValid();
			return [](const FRDGPassContext&) {};
		});
		Check(!Added && !First && !Reopened, "abort and nested reopen during setup");

		auto Second = Begin();
		const bool Kept = Second.AddPass("ShutdownDuringSetup", [&](IRDGPassBuilder&) -> FRDGExecuteFn
		{
			Rdg.Shutdown();
			return [](const FRDGPassContext&) {};
		});
		Check(!Kept && !Second && !Rdg.IsInitialized(), "setup callback revived a closed service");
		Require(Rdg.Initialize(Pool), "restart after setup shutdown");
		ExpectedSlot = SIZE_MAX;
		auto Clean = Begin();
		Require(ExecuteAndDrain(Clean), "control before binder");
		const auto PreviousGraph = Snapshot().GraphId;
		for (bool Throw : {false, true})
		{
			auto Graph = Begin();
			auto Probe = std::make_shared<int>(0);
			std::weak_ptr<int> Token = Probe;
			Require(Graph.AddPass("ClaimFailure", [&, Throw](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				P.AddCpuClaim([this, Throw](FTaskBuilder&)
				{
					if (Throw) throw std::runtime_error("claim failure");
					Rdg.Shutdown();
				});
				return [Capture = std::move(Probe)](const FRDGPassContext&) { ++*Capture; };
			}, Keep), "declare binder");
			Check(!Graph.Execute() && Rdg.IsInitialized() && Token.expired(), "binder failure must drain captures");
			FRDGGraphInspectSnapshot Previous{};
			Check(Rdg.GetLastCompiledGraphSnapshot(Previous) && Previous.GraphId == PreviousGraph,
				"failed dispatch replaced the published snapshot");
		}
		auto Recovery = Begin();
		Check(ExecuteAndDrain(Recovery), "recovery after rejected reentrancy");
	}

	void DriverWait(const FWorkerPool& Pool)
	{
		// Occupy the workers so the driver itself must record the first graph
		// while opening the second. Use bounded waits even if a check fails.
		struct FGate
		{
			std::counting_semaphore<> Entered{0}, Exit{0};
			std::atomic<bool> TimedOut{false};
		};
		const auto Workers = Pool.GetWorkerCount();
		auto Gate = std::make_shared<FGate>();
		const auto Deadline = FClock::now() + std::chrono::seconds(10);
		for (unsigned N = 0; N < Workers; ++N)
		{
			const auto Task = Tasks.AddTask("DriverWait", [Gate, Deadline](FTaskBuilder&)
			{
				return [Gate, Deadline]
				{
					Gate->Entered.release();
					if (!Gate->Exit.try_acquire_until(Deadline)) Gate->TimedOut.store(true);
				};
			});
			Require(Task.IsValid(), "reserve worker");
		}
		for (unsigned N = 0; N < Workers; ++N)
		{
			Require(Gate->Entered.try_acquire_until(Deadline), "worker reservation timed out");
		}

		bool Helped = false, Nested = false;
		FRDGBuilder First(Rdg, Tasks);
		Observe(First);
		Require(First.AddPass("DriverRecord", [&](IRDGPassBuilder&) -> FRDGExecuteFn
		{
			return [&](const FRDGPassContext&)
			{
				if (Pool.GetCurrentWorkerIndex() >= 0) return;
				Helped = true;
				Nested = FRDGBuilder(Rdg, Tasks).IsValid();
			};
		}, Keep) && First.Execute(), "driver graph");
		FRDGBuilder Next(Rdg);
		Gate->Exit.release(Workers);
		Observe(Next);
		Require(ExecuteAndDrain(Next), "driver graph completion");
		Tasks.Wait();
		Check(!Gate->TimedOut && Helped && !Nested, "driver help re-entered graph construction");
	}

	void Run(const FWorkerPool& Pool)
	{
		// This first real copy and readback deliberately precedes every application Advance.
		CopyGraphs(EDriver::Standalone, 1);
		CopyGraphs(EDriver::Standalone, 257);
		Check(Tasks.Frame() == 0 && !FRDGBuilder(Rdg, Tasks), "unadvanced external task system accepted");
		(void)Tasks.Advance(++Frame);
		CopyGraphs(EDriver::Application, 37);
		CopyGraphs(EDriver::Alternate, 17);
		TaskOwnership();
		Ownership();
		Require(Rdg.CreateOrResizeRenderTarget("Target", Texture()), "create target");
		StaleHandles();
		SetupFailures();
		Imports();
		Pruning();
		InitialBufferData();
		for (const unsigned Count : {64u, 256u, 1024u})
		{
			LiveBuffers(Count, true);
			LiveBuffers(Count, false);
		}
		PassDeclarations();
		PassVisibility();
		TimingPolicy();
		SparseTargets();
		Restart(Pool);
		Reentrancy(Pool);
		DriverWait(Pool);
	}
};

class FRDGGraphStressApp final : public FEngineBase
{
	int OnRun() override
	{
		auto Rhi = GetRHI();
		auto Rdg = GetRDGService();
		if (!Rhi || !Rdg) return 1;
		FRHIInitDesc Desc{};
		Desc.FramesInFlight = 2;
		Desc.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
		if (!Rhi->Initialize(std::move(Desc))) return 1;
		if (!Rhi->IsHeadless() || !Rdg->Initialize(WorkerPool()))
		{
			Rhi->ShutdownDevice();
			return 1;
		}
		FGraphStress Stress{TaskSystem(), *Rhi, *Rdg};
		try { Stress.Run(WorkerPool()); }
		catch (const std::exception& E)
		{
			std::printf("RDG fatal %s\n", E.what());
			++Stress.Failures;
		}
		Stress.Check(Rdg->WaitForSubmissions(), "final drain");
		Stress.Check(Rhi->WaitIdle(), "GPU completion");
		Rdg->Shutdown();
		auto Validation = Rhi->GetValidationErrorCount();
		Stress.Check(Validation == 0, "Vulkan validation");
		Rhi->ShutdownDevice();

		FRHIInitDesc Three{};
		Three.FramesInFlight = 3;
		Three.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
		if (!Rhi->Initialize(std::move(Three))) return 1;
		if (!Rdg->Initialize(WorkerPool()))
		{
			Rhi->ShutdownDevice();
			return 1;
		}
		Stress.ExpectedSlot = SIZE_MAX;
		std::array<unsigned, 3> Seen{};
		for (unsigned N = 0; N < 96; ++N)
		{
			if (N < 48 || (N - 48) % 5 == 0) (void)TaskSystem().Advance(++Stress.Frame);
			FRDGBuilder Graph(*Rdg, TaskSystem());
			if (!Graph || Graph.GetSlot() >= Seen.size() || Rdg->GetSlotCount() != Seen.size())
			{
				Stress.Check(false, "invalid render slot");
				break;
			}
			Stress.Observe(Graph);
			++Seen[Graph.GetSlot()];
			Stress.Check(Graph.Execute() && !Graph, "overlapped graph");
		}
		Stress.Check(Seen == std::array<unsigned, 3>{32, 32, 32}, "unused GPU slot");
		Stress.Check(Rdg->WaitForSubmissions(), "ring drain");
		std::printf("RDG CPU slots=%zu GPU slot use=%u/%u/%u\n",
			TaskSystem().FramesInFlight(), Seen[0], Seen[1], Seen[2]);
		Rdg->Shutdown();
		Validation += Rhi->GetValidationErrorCount();
		Stress.Check(Validation == 0, "ring validation");
		Rhi->ShutdownDevice();
		std::printf("RDG summary failures=%d validation=%llu\n", Stress.Failures,
			static_cast<unsigned long long>(Validation));
		return Stress.Failures ? 1 : 0;
	}
};
} // namespace
MAHO_IMPLEMENT_ENGINE(FRDGGraphStressApp)
