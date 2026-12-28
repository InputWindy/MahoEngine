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
#include <numeric>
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
		FRDGBuilder Graph(Rdg);
		Observe(Graph);
		return Graph;
	}

	bool ExecuteAndDrain(FRDGBuilder& Graph)
	{
		const auto Id = Graph.GetGraphId();
		const auto Index = Graph.GetSlot();
		const auto Ticket = Graph.SubmissionTicket();
		Check(Ticket && Ticket == Graph.View().SubmissionTicket() && !Ticket.IsScheduled()
			&& Ticket.GetStatus() == ERDGSubmitStatus::Pending, "one declaration result");
		const auto Scheduled = Graph.Execute(Tasks);
		Check(Ticket.IsScheduled() == bool(Scheduled) && !Graph.SubmissionTicket()
			&& (Scheduled ? Ticket == Scheduled : Ticket.GetStatus() == ERDGSubmitStatus::Invalid),
			"graph did not settle the original ticket");
		Check(!Scheduled || (Scheduled.GraphId == Id && Scheduled.Slot == Index), "execution identity");
		if (Scheduled) Tasks.Wait(Scheduled.Task);
		Check(!Graph && !Graph.IsValid() && !Graph.GetGraphId() && Graph.GetSlot() == SIZE_MAX,
			"Execute must release the graph identity and slot");
		const bool Ok = Rdg.WaitForSubmissions();
		return Scheduled && Ok && Scheduled.GetStatus() == ERDGSubmitStatus::Accepted;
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
			else Check(!Graph.Execute(Tasks), "faulted graph must be rejected");
		}
	}

	void SetupFailures()
	{
		for (unsigned Kind = 0; Kind < 5; ++Kind)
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
						if (Kind == 4) return {};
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
		struct FExternal
		{
			IRHI& Device;
			FRHITextureHandle Handle;
			~FExternal() { if (Handle.IsValid()) Device.DestroyTexture(Handle); }
		} External{ Rhi, Rhi.CreateTexture(Texture()) };
		Require(External.Handle.IsValid(), "external texture");
		for (unsigned Case = 0; Case < 3; ++Case)
		{
			auto Graph = Begin();
			const bool Named = Case == 2;
			const auto Import = [&](const char* Name)
			{
				if (Named) return Graph.ImportRenderTarget("Target");
				return Graph.ImportExternalTexture(Name, External.Handle, Texture(),
					Case == 0 ? ERHITextureState::Undefined : ERHITextureState::ShaderRead);
			};
			const auto A = Import(Case == 1 ? "B" : "A");
			const auto B = Import(Case == 1 ? "A" : "B");
			Require(A.IsValid() && B.IsValid(), "imports");
			Require(Graph.AddPass("Write", [A, Case](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				Require(P.WriteTexture(A), "declare alias write");
				return [A, Case](const FRDGPassContext& C)
				{
					FRHIRenderingColorAttachment Color{};
					Color.Texture = C.GetRHITexture(A);
					Color.LoadOp = ERHILoadOp::Clear;
					Color.StoreOp = ERHIStoreOp::Store;
					Color.ClearValue = { Case == 0 ? 1.f : 0.f, Case == 1 ? 1.f : 0.f, Case == 2 ? 1.f : 0.f, 1.f };
					FRHIRenderingInfo Info{};
					Info.RenderArea = {8, 8};
					Info.ColorAttachments = std::span{ &Color, 1u };
					C.CommandList.BeginRendering(Info);
					C.CommandList.EndRendering();
				};
			}), "import write");
			Require(Graph.AddPass("Read", [B](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				Require(P.ReadTexture(B), "declare alias read");
				return [](const FRDGPassContext&) {};
			}, Keep), "import read");
			Require(ExecuteAndDrain(Graph), "import submit");
			const auto S = Snapshot();
			Require(S.Passes.size() == 2, "import passes");
			std::printf("RDG alias case=%u nodes=%zu same=%d rawEdges=%zu\n",
				Case, S.Resources.size(), A == B, S.Passes[1].Dependencies.size());
			Check(A == B && S.Resources.size() == 1 &&
				  S.Passes[1].Dependencies == std::vector<std::uint32_t>{0},
				  "one physical texture requires one graph node and a RAW edge in either import order");
			std::vector<std::byte> Pixels;
			std::uint32_t Width{}, Height{};
			Require(Named ? Rdg.ReadbackRenderTarget("Target", Slot, Width, Height, Pixels)
				: Rhi.ReadbackTexture(External.Handle, Width, Height, Pixels, ERHITextureState::ShaderRead),
				"alias readback");
			Require(Width == 8 && Height == 8 && Pixels.size() == 8 * 8 * 4, "alias dimensions");
			for (std::size_t I = 0; I < Pixels.size(); ++I)
				Require(Pixels[I] == ((I % 4 == Case || I % 4 == 3) ? std::byte{255} : std::byte{0}), "alias pixel");
		}
		for (const bool Descriptor : {false, true})
		{
			auto Graph = Begin();
			const auto A = Graph.ImportExternalTexture("A", External.Handle, Texture(), ERHITextureState::ShaderRead);
			const auto B = Graph.ImportExternalTexture("B", External.Handle, Texture(), ERHITextureState::ShaderRead);
			Check(A.IsValid() && A == B, "consistent texture import deduplication");
			const auto Bad = Graph.ImportExternalTexture("C", External.Handle, Descriptor ? Texture(16) : Texture(),
				Descriptor ? ERHITextureState::ShaderRead : ERHITextureState::ColorAttachment);
			Check(!Bad.IsValid() && Graph.HasBuildError(), "contradictory texture descriptor or state");
			Graph.Abort();
		}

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

		// Initial state matters only on first contact. Once accepted, history
		// determines the old state even if the importer passed a different hint.
		Require(Rdg.CreateOrResizeRenderTarget("Initial", FRHITextureDesc{}, ERDGTargetStorage::Shared),
			"initial-state target");
		for (int Round = 0; Round < 3; ++Round)
		{
			auto Imported = Begin();
			const auto H = Imported.ImportRenderTarget("Initial", Round == 1
				? ERHITextureState::Undefined : ERHITextureState::TransferSrc);
			Require(Imported.AddPass("Initial.Write", [H](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				Require(P.WriteTexture(H), "write color attachment");
				return [](const FRDGPassContext&) {};
			}), "initial-state pass");
			Check(ExecuteAndDrain(Imported) == (Round != 0), "incompatible initial layout or lost prior state");
		}
		Require(Rdg.DestroyRenderTarget("Initial"), "initial target cleanup");
	}

	void Restart(const FWorkerPool& Pool)
	{
		Check(Rdg.Initialize(Pool) && Rdg.GetSlotCount() == Rhi.GetFramesInFlight(),
			"frame configuration must come from the device");
		auto Late = Begin();
		(void)Tasks.Advance(++Frame);
		Check(ExecuteAndDrain(Late), "declaration was bound to an earlier task epoch");

		unsigned Hijacked = 0, StillValid = 0, Resolved = 0;
		for (int Iter = 0; Iter < 12; ++Iter)
		{
			auto Old = Begin();
			auto T = Old.CreateTransientTexture(Texture());
			auto B = Old.CreateTransientBuffer(Buffer());
			FRDGBuilder Concurrent(Rdg);
			Observe(Concurrent);
			Rdg.Shutdown();
			Check(!Concurrent && !Concurrent.Execute(Tasks), "shutdown left coexisting builder valid");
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
			case 1: Stolen = Old.Execute(Tasks); break;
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
				FRDGBuilder Open(Rdg);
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

	enum class EDriver { BeforeAdvance, SingleEpoch, Graphics, Alternate };

	void CopyGraphs(EDriver Driver, unsigned Count)
	{
		const auto AppFrame = Driver == EDriver::BeforeAdvance ? 1 : Tasks.Frame();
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
			const bool Async = Driver == EDriver::Alternate && (N % 2);
			FRDGBuilder Graph(Rdg);
			Observe(Graph);
			const auto Id = Graph.GetGraphId();
			const auto Index = Graph.GetSlot();
			Expected[N] = {static_cast<std::uint32_t>(Id), static_cast<std::uint32_t>(Id >> 32),
				static_cast<std::uint32_t>(Index), 0xa5000000u + N};
			const auto Src = Graph.CreateTransientBuffer(Desc, std::as_bytes(std::span(Expected[N])));
			const auto Out = N == 0 ? Graph.ImportExternalBuffer("Result", Dest.Handle, Output, ERHIBufferState::Undefined)
				: Graph.ImportExternalBuffer("Result", Dest.Handle, Output);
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
			}, Async ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::None), "graph copy declaration");
			Check(Graph.GetGraphId() == Id && Graph.GetSlot() == Index, "unstable graph identity");
			if (Tasks.Frame() == 0)
			{
				Require(Driver == EDriver::BeforeAdvance && Tasks.Advance(++Frame).Frame == 1, "first Advance");
			}
			const auto Execution = Graph.Execute(Tasks);
			Require(Execution && Execution.GraphId == Id && Execution.Slot == Index && !Graph.IsValid(), "graph copy execute");
			Check(!Graph.Execute(Tasks), "executing a consumed graph twice");
			const auto S = Snapshot();
			Check(S.Stats.ExecutedPassCount == 1, "copy culled");
		}
		// Reimport the same buffer without guessing which queue or state last wrote it.
		FOutput Mirror{Rhi, Rdg, {}};
		if (Driver == EDriver::Graphics || Driver == EDriver::Alternate)
		{
			Mirror.Handle = Rhi.CreateBuffer(Output);
			Require(Mirror.Handle.IsValid(), "copy mirror allocation");
			FRDGBuilder Consumer(Rdg, {ERDGQueuePolicy::GraphicsOnly});
			Observe(Consumer);
			const auto Src = Consumer.ImportExternalBuffer("Written", Dest.Handle, Output);
			const auto Out = Consumer.ImportExternalBuffer("Mirror", Mirror.Handle, Output, ERHIBufferState::Undefined);
			Require(Consumer.AddPass("ConsumeCopies", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				if (!P.ReadBuffer(Src, ERHIBufferState::TransferSrc)
					|| !P.WriteBuffer(Out, ERHIBufferState::TransferDst)) return {};
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.CopyBuffer(C.GetRHIBuffer(Src), C.GetRHIBuffer(Out), Output.SizeBytes);
				};
			}) && Consumer.Execute(Tasks), "consume prior graph writes");
			Check(Snapshot().Passes.front().BufferBarrierCount > 0, "missing external buffer barrier");
		}
		// Readback synchronizes the final graphics copy. No device-wide wait is needed.
		Require(Rdg.WaitForSubmissions(), "graph copy completion");
		const auto Result = Mirror.Handle.IsValid() ? Mirror.Handle : Dest.Handle;
		Require(Rhi.ReadbackBuffer(Result, std::as_writable_bytes(std::span(Actual))), "graph copy readback");
		Check(Recorded == Count && !Wrong && Actual == Expected, "cross-graph data or identity mismatch");
		Check(Tasks.Frame() == AppFrame, "RDG advanced the caller's task system");
		std::printf("RDG driver=%s app=%llu graphs=%u slots=%zu recorded=%u wrong=%u match=%d ms=%.3f\n",
			Driver == EDriver::BeforeAdvance ? "one-shot" : Driver == EDriver::SingleEpoch ? "single-epoch"
				: Driver == EDriver::Graphics ? "graphics" : "alternating",
			static_cast<unsigned long long>(AppFrame), Count, Rdg.GetSlotCount(), Recorded.load(), Wrong.load(),
			Actual == Expected, Ms(Start, FClock::now()));
	}

	void ParallelDeclarations(const FWorkerPool& Pool)
	{
		constexpr unsigned Count = 96;
		constexpr unsigned ExpectedLive = Count * 3 / 4;
		constexpr std::uint32_t Sentinel = 0x1357abcd;
		using FMarker = std::array<std::uint32_t, 4>;
		auto Desc = Buffer(sizeof(FMarker));
		Desc.Memory = ERHIMemoryUsage::CpuToGpu;
		Desc.Usage = ERHIBufferUsage::TransferSrc;
		auto Output = Buffer(Count * sizeof(FMarker));
		Output.Usage = ERHIBufferUsage::TransferSrc | ERHIBufferUsage::TransferDst;
		std::vector<FRDGBuilder> Drafts(Count);
		std::vector<unsigned> Order(Count);
		std::iota(Order.begin(), Order.end(), 0u);
		std::vector<FMarker> Expected(Count), Actual(Count);
		std::atomic<unsigned> Wrong{0}, Recorded{0};
		FOutput Dest{Rhi, Rdg, Rhi.CreateBuffer(Output)};
		Require(Dest.Handle.IsValid(), "parallel destination");
		FRDGBuilder Init(Rdg);
		Observe(Init);
		const auto Dst = Init.ImportExternalBuffer("Init", Dest.Handle, Output, ERHIBufferState::Undefined);
		Require(Init.AddPass("Init", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
		{
			if (!P.WriteBuffer(Dst, ERHIBufferState::TransferDst)) return {};
			return [=](const FRDGPassContext& C)
			{
				C.CommandList.FillBuffer(C.GetRHIBuffer(Dst), 0, Output.SizeBytes, Sentinel);
			};
		}) && Init.Execute(Tasks), "initialize parallel destination");
		const auto Initial = GraphId;
		const auto AppFrame = Tasks.Frame();
		std::array<std::int32_t, Count> Builders{};
		std::atomic<unsigned> Building{0}, Peak{0};
		const auto Start = FClock::now();
		const auto Build = Tasks.ParallelFor("RDG.Build", Count, 1, [&](FTaskBuilder&)
		{
			return [&](std::size_t First, std::size_t End)
			{
				for (auto N = First; N < End; ++N)
				{
					Builders[N] = Pool.GetCurrentWorkerIndex();
					const auto Active = Building.fetch_add(1, std::memory_order_relaxed) + 1;
					auto High = Peak.load(std::memory_order_relaxed);
					while (High < Active && !Peak.compare_exchange_weak(High, Active, std::memory_order_relaxed)) {}
					try
					{
						FRDGBuilder Local(Rdg, { ERDGQueuePolicy::AllowAsyncCompute, false });
						Require(Local.IsValid(), "parallel builder");
						const auto Id = Local.GetGraphId();
						const auto Index = Local.GetSlot();
						const bool Throw = N % 8 == 7;
						const FMarker Data{ static_cast<std::uint32_t>(Id), static_cast<std::uint32_t>(Id >> 32),
							static_cast<std::uint32_t>(Index), static_cast<std::uint32_t>(N) };
						Expected[N] = Data;
						if (N % 4 == 3) Expected[N].fill(Sentinel);
						const auto* Marker = Local.AllocObject<FMarker>(Data);
						Require(Marker != nullptr, "parallel graph snapshot");
						const auto Src = Local.CreateTransientBuffer(Desc, std::as_bytes(std::span(*Marker)));
						const auto Out = Local.ImportExternalBuffer("Parallel", Dest.Handle, Output);
						const bool Added = Local.AddPass("ParallelCopy", [=, &Recorded, &Wrong](IRDGPassBuilder& P) -> FRDGExecuteFn
						{
							if (!P.ReadBuffer(Src, ERHIBufferState::TransferSrc)
								|| !P.WriteBuffer(Out, ERHIBufferState::TransferDst)) return {};
							if (Throw) throw std::runtime_error("parallel setup failure");
							return [=, &Recorded, &Wrong](const FRDGPassContext& C)
							{
								const auto SavedId = (*Marker)[0] | (static_cast<std::uint64_t>((*Marker)[1]) << 32);
								if (SavedId != C.GraphId || (*Marker)[2] != C.Slot || (*Marker)[3] != N)
								{
									++Wrong;
									return;
								}
								++Recorded;
								C.CommandList.CopyBuffer(C.GetRHIBuffer(Src), C.GetRHIBuffer(Out), sizeof(FMarker), 0,
									(*Marker)[3] * sizeof(FMarker));
							};
						}, N % 2 ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::None);
						if (Added == Throw || Local.HasBuildError() != Throw) ++Wrong;
						Drafts[N] = std::move(Local);
					}
					catch (...) { ++Wrong; }
					Building.fetch_sub(1, std::memory_order_relaxed);
				}
			};
		});
		Require(Build.IsValid(), "parallel declaration task");
		Tasks.Wait(Build);
		const auto Built = FClock::now();
		Require(!Wrong && Snapshot().GraphId == Initial, "parallel declaration published or failed");
		std::sort(Order.begin(), Order.end(), [&](auto A, auto B) { return Drafts[A].GetGraphId() < Drafts[B].GetGraphId(); });
		for (auto N : Order) Observe(Drafts[N]);
		std::uint64_t LastExecuted = Initial;
		for (auto It = Order.rbegin(); It != Order.rend(); ++It)
		{
			const auto N = *It;
			const auto Ticket = Drafts[N].SubmissionTicket();
			auto Graph = std::move(Drafts[N]);
			Check(Ticket == Graph.SubmissionTicket() && !Drafts[N].SubmissionTicket(), "reverse draft identity");
			const auto Id = Graph.GetGraphId();
			const auto Index = Graph.GetSlot();
			if (N % 8 == 3) Graph.Abort();
			else if (N % 8 == 7) Check(!Graph.Execute(Tasks), "faulted parallel graph accepted");
			else
			{
				const auto Execution = Graph.Execute(Tasks);
				Require(Execution && Execution.GraphId == Id && Execution.Slot == Index && !Graph, "reverse execution");
				Check(Ticket == Execution && Ticket.IsScheduled(), "parallel ticket assigned to wrong graph");
				LastExecuted = Id;
			}
			if (N % 8 == 3 || N % 8 == 7)
				Check(!Ticket.IsScheduled() && Ticket.GetStatus() == ERDGSubmitStatus::Invalid,
					"cancelled parallel draft retained a pending ticket");
			FRDGGraphInspectSnapshot Snap;
			Require(Rdg.GetLastCompiledGraphSnapshot(Snap) && Snap.GraphId == LastExecuted,
				"snapshot must follow execution order, not declaration order");
			if (LastExecuted == Id) Check(Snap.Slot == Index, "slot changed during reverse execution");
		}
		const auto Scheduled = FClock::now();
		Require(Rdg.WaitForSubmissions() && Rhi.WaitIdle(), "parallel graph completion");
		Require(Rhi.ReadbackBuffer(Dest.Handle, std::as_writable_bytes(std::span(Actual))), "parallel readback");
		Check(Tasks.Frame() == AppFrame && Recorded == ExpectedLive && !Wrong && Actual == Expected,
			"concurrent declaration, cancellation or reverse execution leaked work");
		const auto Read = FClock::now();
		std::sort(Builders.begin(), Builders.end());
		const auto Distinct = std::unique(Builders.begin(), Builders.end());
		const auto Workers = std::count_if(Builders.begin(), Distinct, [](auto Index) { return Index >= 0; });
		const bool Driver = Builders.front() < 0;
		Check(!Building && Peak > 0 && Peak <= static_cast<unsigned>(Workers) + Driver,
			"invalid concurrent declaration count");
		std::printf("RDG parallel=%u live=%u cancelled=%u failed=%u wrong=%u match=%d build_ms=%.3f "
			"schedule_ms=%.3f drain_read_ms=%.3f build_peak=%u active_workers=%u workers=%u driver=%d\n",
			Count, Recorded.load(), Count / 8, Count / 8, Wrong.load(), Actual == Expected, Ms(Start, Built),
			Ms(Built, Scheduled), Ms(Scheduled, Read), Peak.load(), static_cast<unsigned>(Workers), Pool.GetWorkerCount(), Driver);
	}

	void RecordingOverlap(const FWorkerPool& Pool)
	{
		// Rendezvous inside two real recording callbacks. The watchdog only breaks
		// a scheduling deadlock, never establishes overlap from elapsed times.
		struct FProbe
		{
			std::binary_semaphore Joined{0};
			std::atomic<unsigned> Arrivals{0};
			std::atomic<bool> Timeout{false};
			std::array<std::int32_t, 2> Workers{};
		};
		auto Probe = std::make_shared<FProbe>();
		const auto Tick = Tasks.Frame();
		std::array<FRDGExecution, 2> Runs{};
		Require(Rdg.GetSlotCount() >= Runs.size(), "independent recording slots");
		for (unsigned I = 0; I < Runs.size(); ++I)
		{
			FRDGBuilder Graph(Rdg, { ERDGQueuePolicy::AllowAsyncCompute, false });
			Observe(Graph);
			auto Desc = Buffer();
			Desc.Usage = ERHIBufferUsage::TransferDst;
			const auto Dst = Graph.CreateTransientBuffer(Desc);
			const auto Flags = I ? Keep | ERDGPassFlags::AsyncCompute : Keep;
			Require(Graph.AddPass(I ? "Compute.Record" : "Graphics.Record", [=, &Pool](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				if (!P.WriteBuffer(Dst, ERHIBufferState::TransferDst)) return {};
				return [=, &Pool](const FRDGPassContext& C)
				{
					Probe->Workers[I] = Pool.GetCurrentWorkerIndex();
					if (Probe->Arrivals.fetch_add(1) == 0)
					{
						const auto Deadline = FClock::now() + std::chrono::seconds(30);
						while (!Probe->Joined.try_acquire_until(Deadline))
							if (FClock::now() >= Deadline) { Probe->Timeout = true; break; }
					}
					else Probe->Joined.release();
					C.CommandList.FillBuffer(C.GetRHIBuffer(Dst), 0, Desc.SizeBytes, I + 1);
				};
			}, Flags), "independent recording pass");
			Runs[I] = Graph.Execute(Tasks);
			Require(Runs[I] && Runs[I].Task.IsValid(), "independent recording execution");
		}
		// Waiting on the caller's task graph lets the driver record alongside a single worker.
		Tasks.Wait(Runs.back().Task);
		Require(Rdg.WaitForSubmissions(), "independent recording submissions");
		const bool Overlap = Probe->Arrivals == 2 && !Probe->Timeout && Probe->Workers[0] != Probe->Workers[1];
		Check(Overlap && Tick == Tasks.Frame() && Runs[0].Slot != Runs[1].Slot && Runs[0].GraphId != Runs[1].GraphId
			&& Runs[0].GetStatus() == ERDGSubmitStatus::Accepted && Runs[1].GetStatus() == ERDGSubmitStatus::Accepted,
			"same-tick graph recordings must overlap on independent slots");
		std::printf("RDG recording tick=%llu overlap=%d workers=%u recorder_indices=%d/%d slots=%zu/%zu timeout=%d\n",
			static_cast<unsigned long long>(Tick), Overlap, Pool.GetWorkerCount(), Probe->Workers[0], Probe->Workers[1],
			Runs[0].Slot, Runs[1].Slot, Probe->Timeout.load());
	}

	void SkipOtherSlots()
	{
		for (std::size_t I = 1; I < Rdg.GetSlotCount(); ++I)
		{
			FRDGBuilder Skip(Rdg);
			Observe(Skip);
			Skip.Abort();
		}
	}

	void FrozenRecording(const FWorkerPool& Pool)
	{
		constexpr unsigned Count = 257;
		using FWords = std::array<std::uint32_t, Count>;
		struct FInput
		{
			unsigned Index;
			std::uint32_t Word;
			bool Fail;
		};
		struct FProbe
		{
			std::array<std::weak_ptr<const FInput>, Count> Inputs{};
			std::array<std::atomic<unsigned>, Count> Calls{};
			std::atomic<unsigned> Finished{0}, Released{0};
			std::atomic<bool> EarlyRelease{false};
			std::atomic<bool> Joined{false};
		};
		struct FSnapshot
		{
			FWords Words;
			std::shared_ptr<FProbe> Probe;
			FSnapshot(const FWords& In, const std::shared_ptr<FProbe>& Observer) : Words(In), Probe(Observer) {}
			FSnapshot(const FSnapshot&) = delete;
			~FSnapshot() noexcept
			{
				if (Probe->Finished.load() != Words.size()) Probe->EarlyRelease.store(true);
				++Probe->Released;
			}
		};
		struct FFinish
		{
			FProbe& Probe;
			~FFinish() { ++Probe.Finished; }
		};
		auto Desc = Buffer(sizeof(FWords));
		Desc.Usage = ERHIBufferUsage::TransferSrc | ERHIBufferUsage::TransferDst;
		FOutput Dest{Rhi, Rdg, Rhi.CreateBuffer(Desc)};
		Require(Dest.Handle.IsValid(), "frozen output");
		FWords Expected{}, Actual{};
		const auto Tick = Tasks.Frame();
		const auto TargetSlot = ExpectedSlot;
		// Each failed graph attempts to overwrite a known-good image of the entire buffer.
		// Fault positions refer to pass indices only. No chunk size or callback order is assumed.
		for (unsigned Round = 0; Round < 10; ++Round)
		{
			const bool Owned = Round >= 5;
			const unsigned Fault = Round % 5 == 1 ? Count / 2 : Round % 5 == 3 ? Count / 3 : Count;
			const bool Fail = Fault < Count;
			if (Round) SkipOtherSlots();
			FWords Source{};
			const auto Prepare = Tasks.ParallelFor("Prepare.Frozen", Count, 13, [&](FTaskBuilder&)
			{
				return [Round, &Source](std::size_t First, std::size_t End)
				{
					for (auto I = First; I < End; ++I)
						Source[I] = 0x55000000u + Round * Count + static_cast<unsigned>(I);
				};
			});
			Require(Prepare.IsValid(), "schedule input preparation");
			Tasks.Wait(Prepare);
			if (!Fail) std::iota(Expected.begin(), Expected.end(), 0x55000000u + Round * Count);

			FRDGBuilder Graph(Rdg, { ERDGQueuePolicy::GraphicsOnly, false });
			Observe(Graph);
			Check(Slot == TargetSlot, "recovery moved to another physical slot");
			const auto Out = Graph.ImportExternalBuffer("Frozen", Dest.Handle, Desc, ERHIBufferState::Undefined);
			auto Probe = std::make_shared<FProbe>();
			const auto* Frozen = Owned ? Graph.AllocObject<FSnapshot>(Source, Probe) : nullptr;
			Require(!Owned || Frozen, "immutable graph input");
			for (unsigned I = 0; I < Count; ++I)
			{
				const auto Declare = [&](auto Read)
				{
					Require(Graph.AddPass("Frozen.Fill", [&](IRDGPassBuilder& P) -> FRDGExecuteFn
					{
						if (!P.WriteBuffer(Out, ERHIBufferState::TransferDst)) return {};
						return [=](const FRDGPassContext& C)
						{
							FFinish Finish{*Probe};
							const auto Input = Read();
							++Probe->Calls[Input.Index];
							C.CommandList.FillBuffer(C.GetRHIBuffer(Out), Input.Index * sizeof(Input.Word),
								sizeof(Input.Word), Input.Word);
							if (Input.Fail) throw std::runtime_error("injected recording failure");
						};
					}, Keep), "declare frozen pass");
				};
				if (Owned) Declare([=] { return FInput{I, Frozen->Words[I], I == Fault}; });
				else
				{
					auto Input = std::make_shared<const FInput>(FInput{I, Source[I], I == Fault});
					Probe->Inputs[I] = Input;
					Declare([Input] { return *Input; });
				}
			}
			Source.fill(0xdeadbeefu);
			Check(Owned ? Probe->Released == 0 :
				std::none_of(Probe->Inputs.begin(), Probe->Inputs.end(), [](const auto& P) { return P.expired(); }),
				"recording lost an immutable input before dispatch");
			const auto Epoch = Rhi.GetCurrentFrameEpoch();
			const auto Ticket = Graph.SubmissionTicket();
			const auto Execution = Graph.Execute(Tasks);
			Require(Execution && Execution.Task.IsValid() && Ticket == Execution, "schedule frozen recording");
			const auto Status = Fail ? ERDGSubmitStatus::Failed : ERDGSubmitStatus::Accepted;
			// A downstream application task may consume the completion handle. All captures,
			// including those from other chunks after a fault, must already be gone when it starts.
			const auto Consumer = Tasks.AddTask("Observe.Recording", [=](FTaskBuilder& B)
			{
				B.DependsOn(Execution.Task);
				return [=]
				{
					const bool Released = Owned ? Probe->Released == 1 && !Probe->EarlyRelease
						: std::all_of(Probe->Inputs.begin(), Probe->Inputs.end(), [](const auto& P) { return P.expired(); });
					Probe->Joined.store(Execution.GetStatus() == Status && Probe->Finished == Count && Released);
				};
			});
			Require(Consumer.IsValid(), "schedule recording observer");
			Tasks.Wait(Consumer);
			Check(Probe->Joined.load(), "completion published before final status or capture cleanup");
			const bool Drained = Rdg.WaitForSubmissions();
			Check(Drained == !Fail && Execution.GetStatus() == Status && Ticket.GetStatus() == Status
				&& Ticket.GetFailure().Stage == Execution.GetFailure().Stage,
				"recording result disagrees with submission status");
			Check(Rdg.GetLastCompileStats().ExecutedPassCount == Count, "recording pressure was culled");
			const auto Error = Execution.GetFailure();
			Check(Fail ? Error.Stage == ERDGFailureStage::Recording && Error.PassIndex == Fault
				: Error.Stage == ERDGFailureStage::None, "wrong per-graph failure location");
			if (Fail) Check(Rhi.GetCurrentFrameEpoch() == Epoch && Probe->Calls[Fault] == 1,
				"failed middle pass was skipped or partially submitted");
			for (const auto& Calls : Probe->Calls)
				Require(Calls == 1, "pass skipped or recorded more than once");
			Actual.fill(0xdeadbeefu);
			Require(Rhi.ReadbackBuffer(Dest.Handle, std::as_writable_bytes(std::span(Actual))), "frozen readback");
			Check(Actual == Expected, "mutable source leaked, partial submission or stale slot contents");
		}
		Check(Tasks.Frame() == Tick, "recording failure advanced the application tick");
		std::printf("RDG frozen passes=%u workers=%u failures_injected=4 recovery_slot=%zu shared=5 graph_owned=5\n",
			Count, Pool.GetWorkerCount(), TargetSlot);
	}

	void Ownership()
	{
		FRDGBuilder Empty;
		Check(!Empty && !Empty.IsValid() && !Empty.GetGraphId() && Empty.GetSlot() == SIZE_MAX
			&& !Empty.Execute(Tasks), "empty graph retained an identity or executed");
		Empty.Abort();
		const auto Epoch = Rhi.GetCurrentFrameEpoch();
		const auto Previous = Snapshot().GraphId;
		FRDGTextureHandle Old{};
		for (unsigned N = 0; N < 24; ++N)
		{
			FRDGSubmissionTicket Ticket;
			std::weak_ptr<const int> Token, ObjectToken;
			{
				FRDGBuilder Candidate(Rdg);
				Observe(Candidate);
				Ticket = Candidate.SubmissionTicket();
				const auto* Object = Candidate.AllocObject<std::shared_ptr<const int>>(std::make_shared<const int>(42));
				Require(Object != nullptr, "cancellable graph object");
				ObjectToken = *Object;
				auto Probe = std::make_shared<const int>(0);
				Token = Probe;
				const auto T = Candidate.CreateTransientTexture(Texture());
				Require(T.IsValid(), "owned texture");
				if (Old.IsValid()) Check(!Candidate.GetTextureExtent(Old).Width, "aborted handle revived");
				Old = T;
				Require(Candidate.AddPass("Cancelled", [&](IRDGPassBuilder& P) -> FRDGExecuteFn
				{
					if (!P.WriteTexture(T)) return {};
					return [Capture = std::move(Probe)](const FRDGPassContext&) { (void)Capture; };
				}, Keep), "cancellable pass");
				FRDGBuilder Moved(std::move(Candidate));
				Check(!Candidate && !Candidate.Execute(Tasks), "moved-from graph retained execution rights");
				Candidate.Abort();
				FRDGBuilder Owner;
				Owner = std::move(Moved);
				Check(!Moved && Owner && Owner.GetGraphId() == GraphId && Owner.GetSlot() == Slot
					&& Owner.GetTextureExtent(T).Width == 8 && !Token.expired() && !ObjectToken.expired(),
					"move lost graph or captures");
				if (N % 3)
				{
					Owner.Abort();
					Check(ObjectToken.expired() && !Owner.AllocObject<int>(1), "abort did not close and release graph objects");
					Owner.Abort();
					Check(!Owner && !Owner.Execute(Tasks), "abort did not consume graph");
				}
			}
			Check(Token.expired() && ObjectToken.expired(), "cancelled graph retained a closure or an object");
			Check(Ticket && !Ticket.IsScheduled() && Ticket.GetStatus() == ERDGSubmitStatus::Invalid,
				"aborted or abandoned builder leaked a pending ticket");
		}
		FRDGGraphInspectSnapshot Last{};
		Check(Rhi.GetCurrentFrameEpoch() == Epoch && Rdg.GetLastCompiledGraphSnapshot(Last)
			&& Last.GraphId == Previous, "cancellation published or submitted a graph");
		FRDGBuilder Stale(Rdg);
		Observe(Stale);
		Require(Stale.CreateTransientTexture(Texture()).IsValid(), "same-frame replacement");
		bool Accepted = false;
		const bool Added = Stale.AddPass("CancelledHandle", [&](IRDGPassBuilder& P) -> FRDGExecuteFn
		{
			Accepted = P.ReadTexture(Old);
			return [](const FRDGPassContext&) {};
		}, Keep);
		Check(!Accepted && !Added && Stale.HasBuildError(), "same-frame graph accepted a cancelled handle");
		Check(!Stale.Execute(Tasks) && !Stale && Rhi.GetCurrentFrameEpoch() == Epoch, "stale graph reached the device");
		FRDGBuilder Outer(Rdg);
		Observe(Outer);
		FRDGBuilder Inner(Rdg);
		Observe(Inner);
		Require(Outer && Inner && Inner.GetGraphId() != Outer.GetGraphId(), "independent coexisting builders");
		Outer = std::move(Inner);
		Require(!Inner && Outer.GetGraphId() == GraphId && ExecuteAndDrain(Outer), "move over an open builder");
	}

	struct FPoolSample
	{
		FRHIResourceInspectStats Device{};
		FRDGTransientStats Pool{};
	};

	FPoolSample DrainPool()
	{
		Require(Rdg.WaitForSubmissions() && Rhi.WaitIdle(), "transient pool drain");
		FPoolSample Sample{};
		Rhi.GetResourceInspectStats(Sample.Device);
		Sample.Pool = Rdg.GetTransientStats();
		return Sample;
	}

	static bool NoChurn(const auto& A, const auto& B)
	{
		return A.BufferCreates == B.BufferCreates && A.BufferDestroys == B.BufferDestroys
			&& A.TextureCreates == B.TextureCreates && A.TextureDestroys == B.TextureDestroys
			&& A.HeapCreates == B.HeapCreates && A.HeapDestroys == B.HeapDestroys;
	}

	void CheckHotGraph(const FRDGCompileStats& Stats, unsigned Count, bool Placed)
	{
		const auto& T = Stats.Transient;
		if (Placed) Check(Stats.bReusedPlacementPlan, "hot slot replanned identical lifetimes");
		Check(Stats.PlacementQueryCount == 0 && NoChurn(T, FRDGTransientStats{})
			&& T.BufferReuses == Count && T.HeapReuses == (Placed ? 1u : 0u) && !T.TextureReuses,
			"steady graph must reuse all objects without placement probes");
	}

	void CheckHotPool(const char* Mode, const FPoolSample& Start, const FPoolSample& End,
		unsigned Rounds, unsigned Count, bool Placed)
	{
		const auto& A = Start.Device;
		const auto& B = End.Device;
		const auto Buffers = End.Pool.BufferReuses - Start.Pool.BufferReuses;
		const auto Heaps = End.Pool.HeapReuses - Start.Pool.HeapReuses;
		Check(NoChurn(A, B) && A.PlacementProbes == B.PlacementProbes, "steady RHI allocation or placement probe");
		Check(NoChurn(Start.Pool, End.Pool) && Buffers == Rounds * Count && Heaps == (Placed ? Rounds : 0u)
			&& Start.Pool.TextureReuses == End.Pool.TextureReuses, "steady RDG object reuse counters");
		std::printf("RDG pool mode=%s slots=%zu hot_graphs=%u reused_buffers=%llu reused_heaps=%llu "
			"buffer_create=%llu buffer_destroy=%llu texture_create=%llu texture_destroy=%llu "
			"heap_create=%llu heap_destroy=%llu placement_probes=%llu\n", Mode, Rdg.GetSlotCount(), Rounds,
			static_cast<unsigned long long>(Buffers), static_cast<unsigned long long>(Heaps),
			static_cast<unsigned long long>(B.BufferCreates - A.BufferCreates),
			static_cast<unsigned long long>(B.BufferDestroys - A.BufferDestroys),
			static_cast<unsigned long long>(B.TextureCreates - A.TextureCreates),
			static_cast<unsigned long long>(B.TextureDestroys - A.TextureDestroys),
			static_cast<unsigned long long>(B.HeapCreates - A.HeapCreates),
			static_cast<unsigned long long>(B.HeapDestroys - A.HeapDestroys),
			static_cast<unsigned long long>(B.PlacementProbes - A.PlacementProbes));
	}

	void InitialBufferData()
	{
		constexpr unsigned Width = 16, Short = 3, Count = 16, Rounds = 12;
		auto Desc = Buffer(Width * sizeof(std::uint32_t));
		Desc.Usage = ERHIBufferUsage::TransferSrc;
		Desc.Memory = ERHIMemoryUsage::CpuToGpu;
		Desc.DebugName = "Initialized";
		const auto Blocking = Rhi.GetCounters().BlockingUploads;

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
		const auto Allocations = [&] { const auto Stats = Rdg.GetTransientStats(); return Stats.BufferCreates + Stats.BufferReuses; };
		const auto Before = Allocations();
		const auto Warm = static_cast<unsigned>(Rdg.GetSlotCount());
		Require(Warm + 8 <= Rounds, "enough standalone reuse rounds");
		FPoolSample Baseline{};
		for (unsigned Round = 0; Round < Rounds; ++Round)
		{
			if (Round == Warm) Baseline = DrainPool();
			auto Graph = Begin();
			const auto Out = Round == 0 ? Graph.ImportExternalBuffer("Result", Dest.Handle, DestDesc, ERHIBufferState::Undefined)
				: Graph.ImportExternalBuffer("Result", Dest.Handle, DestDesc);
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
			Require(Graph.Execute(Tasks), "initial data submit");
			const auto S = Snapshot();
			Check(S.Stats.TransientBufferCount == Count && S.Stats.CulledPassCount == 1
				&& S.Stats.PlacementQueryCount <= 1 && !S.Passes.front().bAlive,
				"culled initial data must not allocate");
			if (Round >= Warm) CheckHotGraph(S.Stats, Count, false);
		}
		CheckHotPool("cpu-write", Baseline, DrainPool(), Rounds - Warm, Count, false);
		const auto Uploads = Rhi.GetCounters().BlockingUploads - Blocking;
		Check(Uploads == 0 && Allocations() - Before == Rounds * Count, "unexpected blocking upload or allocation");
		std::vector<std::uint32_t> Actual(WordCount);
		Require(Rhi.ReadbackBuffer(Dest.Handle, std::as_writable_bytes(std::span(Actual))), "prefix readback");
		Check(Actual == Expected, "initial data changed across buffers, caller lifetime or render slot reuse");
		std::printf("RDG initial data frames=%u live=%u words=%zu blocking=%llu match=%d\n",
			Rounds, Count, Actual.size(), static_cast<unsigned long long>(Uploads), Actual == Expected);
	}

	// Same descriptions, pass count and GPU work in both cases. Moving the
	// copies changes only the intervals that the heap planner must place.
	static constexpr unsigned LiveBytes = 64;

	void DeclareBuffers(FRDGBuilder& Graph, unsigned Count, bool Overlap, unsigned Round,
		FRHIBufferHandle Result, const FRHIBufferDesc& DestDesc, std::span<FRHIBufferHandle> Recorded)
	{
		auto Desc = Buffer(LiveBytes);
		Desc.Usage = ERHIBufferUsage::TransferSrc | ERHIBufferUsage::TransferDst;
		const auto Out = Round ? Graph.ImportExternalBuffer("Result", Result, DestDesc)
			: Graph.ImportExternalBuffer("Result", Result, DestDesc, ERHIBufferState::Undefined);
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
					C.CommandList.CopyBuffer(C.GetRHIBuffer(Source), C.GetRHIBuffer(Out), LiveBytes, 0,
						(Round * Count + I) * LiveBytes);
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
					Recorded[I] = C.GetRHIBuffer(B);
					C.CommandList.FillBuffer(Recorded[I], 0, LiveBytes, Round * Count + I + 1);
				};
			}), "fill setup");
			if (!Overlap) Copy(I);
		}
		if (Overlap) for (unsigned I = 0; I < Count; ++I) Copy(I);
	}

	void LiveBuffers(unsigned Count, bool Overlap)
	{
		const unsigned Warm = Count == 1024 ? static_cast<unsigned>(Rdg.GetSlotCount()) : 0;
		const unsigned Measured = Warm ? 8 : 1;
		const unsigned Rounds = Warm + Measured;
		std::vector<FRHIBufferHandle> Handles(Rounds * Count);
		auto DestDesc = Buffer(Rounds * Count * LiveBytes);
		DestDesc.Usage = ERHIBufferUsage::TransferSrc | ERHIBufferUsage::TransferDst;
		FOutput Dest{Rhi, Rdg, Rhi.CreateBuffer(DestDesc)};
		Require(Dest.Handle.IsValid(), "stress output");
		FPoolSample Baseline{};
		(void)Tasks.Advance(++Frame);
		auto Start = FClock::now();
		double ScheduleMs = 0;
		unsigned PlanHits = 0;
		for (unsigned Round = 0; Round < Rounds; ++Round)
		{
			if (Warm && Round == Warm)
			{
				Baseline = DrainPool();
				Start = FClock::now();
			}
			FRDGBuilder Graph(Rdg, {ERDGQueuePolicy::GraphicsOnly, false});
			Observe(Graph);
			DeclareBuffers(Graph, Count, Overlap, Round, Dest.Handle, DestDesc,
				std::span(Handles).subspan(Round * Count, Count));
			const auto Declared = FClock::now();
			Require(Graph.Execute(Tasks), "live submit");
			if (Round >= Warm) ScheduleMs += Ms(Declared, FClock::now());
			const auto Stats = Rdg.GetLastCompileStats();
			Check(Stats.TransientBufferCount == Count && Stats.ExecutedPassCount == Count * 2
				&& Stats.SubmitBatchCount == 1 && Stats.UnaliasedTransientBytes && Stats.PlacementQueryCount <= 1,
				"live buffer count, placement or batch count");
			if (Round < Warm) Check(!Stats.bReusedPlacementPlan, "placement plan reused after lifetime or count change");
			else if (Warm)
			{
				PlanHits += Stats.bReusedPlacementPlan;
				CheckHotGraph(Stats, Count, true);
			}
		}
		const auto Scheduled = FClock::now();
		const auto End = DrainPool();
		const auto Drained = FClock::now();
		// Each graph owns a unique slice of one persistent output. Read it only after freezing the counters.
		std::vector<std::uint32_t> Words(Rounds * Count * LiveBytes / sizeof(std::uint32_t));
		Require(Rhi.ReadbackBuffer(Dest.Handle, std::as_writable_bytes(std::span(Words))), "live readback");
		const auto Done = FClock::now();
		unsigned Bad = 0;
		for (std::size_t I = 0; I < Words.size(); ++I)
		{
			if (Words[I] != I / (LiveBytes / sizeof(std::uint32_t)) + 1) ++Bad;
		}
		// A shared memory offset must never collapse two objects into the same handle.
		for (unsigned Round = 0; Round < Rounds; ++Round)
		{
			auto Set = std::span(Handles).subspan(Round * Count, Count);
			std::sort(Set.begin(), Set.end(), [](auto A, auto B)
			{
				return std::pair{A.Index, A.Generation} < std::pair{B.Index, B.Generation};
			});
			Check(std::all_of(Set.begin(), Set.end(), [](auto H) { return H.IsValid(); })
				&& std::adjacent_find(Set.begin(), Set.end()) == Set.end(), "duplicate or missing handle in one graph");
			if (Warm && Round >= Warm)
				Check(std::equal(Set.begin(), Set.end(), Handles.begin() + (Round - Warm) * Count),
					"steady graph replaced objects on the same slot");
		}
		const auto S = Snapshot();
		const auto Aliases = std::count_if(S.Passes.begin(), S.Passes.end(),
			[](const auto& Pass) { return Pass.bNeedsAliasingBarrier; });
		Check(!Bad, "live buffer contents across warm and measured graphs");
		Check(Overlap ? Aliases == 0 && S.Stats.AliasedHeapBytes >= S.Stats.UnaliasedTransientBytes
			: Aliases == Count - 1 && S.Stats.AliasedHeapBytes * Count == S.Stats.UnaliasedTransientBytes,
			"overlap must retain independent ranges, disjoint intervals can reuse the first range");
		if (Warm) CheckHotPool(Overlap ? "resident" : "alias", Baseline, End, Measured, Count, true);
		std::printf("RDG live=%u overlap=%d passes=%u heap=%llu/%llu alias_barriers=%zu bad=%u queries=%u "
			"warm=%u measured=%u plan_hits=%u schedule_ms=%.3f schedule_avg_ms=%.3f declare_dispatch_ms=%.3f "
			"drain_ms=%.3f readback_ms=%.3f total_ms=%.3f\n", Count, Overlap,
			S.Stats.ExecutedPassCount, static_cast<unsigned long long>(S.Stats.AliasedHeapBytes),
			static_cast<unsigned long long>(S.Stats.UnaliasedTransientBytes),
			static_cast<std::size_t>(Aliases), Bad, S.Stats.PlacementQueryCount, Warm, Measured, PlanHits, ScheduleMs, ScheduleMs / Measured,
			Ms(Start, Scheduled), Ms(Scheduled, Drained), Ms(Drained, Done), Ms(Start, Done));
	}

	void PoolRecovery()
	{
		auto Image = Texture();
		Image.Usage = ERHITextureUsage::TransferSrc | ERHITextureUsage::TransferDst | ERHITextureUsage::Sampled;
		using FPixels = std::array<std::uint32_t, 8 * 8>;
		auto Source = Buffer(sizeof(FPixels));
		Source.Memory = ERHIMemoryUsage::CpuToGpu;
		Source.Usage = ERHIBufferUsage::TransferSrc;
		auto Output = Buffer(2 * sizeof(FPixels));
		Output.Usage = ERHIBufferUsage::TransferSrc | ERHIBufferUsage::TransferDst;
		FOutput Dest{Rhi, Rdg, Rhi.CreateBuffer(Output)};
		Require(Dest.Handle.IsValid(), "recovery destination");
		std::array<FPixels, 2> Expected{}, Actual{};
		const auto Epoch = Rhi.GetCurrentFrameEpoch();
		// Fail separately at the upload and readback passes, after acquiring pooled resources.
		// Skip the other slots so both successful retries exercise the failed slot itself.
		for (unsigned Round = 0; Round < 4; ++Round)
		{
			if (Round) SkipOtherSlots();
			FRDGBuilder Graph(Rdg, { ERDGQueuePolicy::GraphicsOnly, false });
			Observe(Graph);
			FPixels Pixels{};
			std::iota(Pixels.begin(), Pixels.end(), 0x10203000u + 256 * Round);
			if (Round >= 2) Expected[Round - 2] = Pixels;
			const auto Src = Graph.CreateTransientBuffer(Source, std::as_bytes(std::span(Pixels)));
			const auto Tex = Graph.CreateTransientTexture(Image);
			const auto Out = Round == 3 ? Graph.ImportExternalBuffer("Recovery", Dest.Handle, Output)
				: Graph.ImportExternalBuffer("Recovery", Dest.Handle, Output, ERHIBufferState::Undefined);
			Require(Graph.AddPass("PoolUpload", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				if (!P.ReadBuffer(Src, ERHIBufferState::TransferSrc) || !P.WriteTexture(Tex, ERHITextureState::TransferDst))
					return {};
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.CopyBufferToTexture(C.GetRHIBuffer(Src), C.GetRHITexture(Tex));
					if (!Round) throw std::runtime_error("pool upload failure");
				};
			}), "pool upload");
			const auto Offset = Round == 3 ? sizeof(FPixels) : 0;
			Require(Graph.AddPass("PoolRead", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				if (!P.ReadTexture(Tex, ERHITextureState::TransferSrc) || !P.WriteBuffer(Out, ERHIBufferState::TransferDst))
					return {};
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.CopyTextureToBuffer(C.GetRHITexture(Tex), C.GetRHIBuffer(Out), {}, Offset);
					if (Round == 1) throw std::runtime_error("pool read failure");
				};
			}), "pool read");
			const auto Execution = Graph.Execute(Tasks);
			if (Round < 2)
				Check(Execution && !Rdg.WaitForSubmissions() && Execution.GetStatus() == ERDGSubmitStatus::Failed,
					"pooled recording failure was lost");
			else Require(Execution && Rdg.WaitForSubmissions() && Execution.GetStatus() == ERDGSubmitStatus::Accepted,
				"failed slot did not recover");
			if (Round < 2) Check(Rhi.GetCurrentFrameEpoch() == Epoch, "failed graph reached the device");
		}
		const auto Stats = Rdg.GetLastCompileStats();
		Check(Stats.bReusedPlacementPlan && !Stats.PlacementQueryCount && NoChurn(Stats.Transient, FRDGTransientStats{})
			&& Stats.Transient.TextureReuses == 1 && Stats.Transient.BufferReuses == 1 && Stats.Transient.HeapReuses == 1,
			"recovered slot did not reuse texture, heap and upload buffer");
		Require(Rhi.ReadbackBuffer(Dest.Handle, std::as_writable_bytes(std::span(Actual))), "pool recovery readback");
		Check(Actual == Expected, "stale upload or texture after failed graph");
	}

	void TransientPools()
	{
		const auto Empty = DrainPool();
		InitialBufferData();
		for (const unsigned Count : {64u, 256u, 1024u})
		{
			LiveBuffers(Count, true);
			LiveBuffers(Count, false);
		}
		PoolRecovery();
		const auto Full = DrainPool();
		// Age in actual graph executions, independent of task ticks and cancelled declarations.
		const auto Tick = Tasks.Frame();
		constexpr unsigned Idle = 64;
		for (unsigned I = 0; I < Idle; ++I)
		{
			FRDGBuilder Skip(Rdg);
			Observe(Skip);
			Skip.Abort();
		}
		for (unsigned I = 1; I <= Idle + Rdg.GetSlotCount(); ++I)
		{
			FRDGBuilder Graph(Rdg);
			Observe(Graph);
			Require(Graph.Execute(Tasks), "idle graph");
			if (I == Idle - 1) Check(Rdg.GetTransientStats().TextureDestroys == Full.Pool.TextureDestroys,
				"aborted declarations aged the most recent texture");
		}
		const auto Trimmed = DrainPool();
		const auto& A = Empty.Device;
		const auto& B = Trimmed.Device;
		const auto& P = Empty.Pool;
		const auto& Q = Trimmed.Pool;
		Check(Tasks.Frame() == Tick && B.LiveTextureCount == A.LiveTextureCount && B.LiveBufferCount == A.LiveBufferCount
			&& B.LiveAliasingHeapCount == A.LiveAliasingHeapCount && B.LiveAliasingHeapBytes == A.LiveAliasingHeapBytes
			&& B.BufferCreates - A.BufferCreates == B.BufferDestroys - A.BufferDestroys
			&& B.TextureCreates - A.TextureCreates == B.TextureDestroys - A.TextureDestroys
			&& B.HeapCreates - A.HeapCreates == B.HeapDestroys - A.HeapDestroys,
			"idle transient objects or heaps leaked in RHI");
		Check(Q.BufferCreates - P.BufferCreates == Q.BufferDestroys - P.BufferDestroys
			&& Q.TextureCreates - P.TextureCreates == Q.TextureDestroys - P.TextureDestroys
			&& Q.HeapCreates - P.HeapCreates == Q.HeapDestroys - P.HeapDestroys
			&& Q.BufferDestroys > Full.Pool.BufferDestroys && Q.TextureDestroys > Full.Pool.TextureDestroys
			&& Q.HeapDestroys > Full.Pool.HeapDestroys, "idle RDG pool did not retire all resource classes");
		std::printf("RDG pool idle=%zu retired_buffers=%llu retired_textures=%llu retired_heaps=%llu\n",
			Idle + Rdg.GetSlotCount(), static_cast<unsigned long long>(Q.BufferDestroys - Full.Pool.BufferDestroys),
			static_cast<unsigned long long>(Q.TextureDestroys - Full.Pool.TextureDestroys),
			static_cast<unsigned long long>(Q.HeapDestroys - Full.Pool.HeapDestroys));
	}

	void PassDeclarations()
	{
		using T = ERHITextureState;
		using B = ERHIBufferState;
		for (unsigned Kind = 0; Kind < 19; ++Kind)
		{
			auto Graph = Begin();
			const auto Tex = Graph.CreateTransientTexture(Texture());
			const auto Buf = Graph.CreateTransientBuffer(Buffer());
			auto Sampled = Texture();
			Sampled.Usage = ERHITextureUsage::Sampled;
			const auto OnlySampled = Graph.CreateTransientTexture(Sampled);
			const auto OnlyColor = Graph.CreateTransientTexture(FRHITextureDesc{});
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
				case 10: Accepted = P.ReadTexture(OnlyColor, T::TransferSrc); break;
				case 11: Accepted = P.WriteTexture(OnlySampled); break;
				case 12: Accepted = P.WriteBuffer(Buf, B::TransferDst); break;
				case 13: Accepted = P.ReadBuffer(Buf, B::UniformRead); break;
				case 14: Accepted = P.ReadBuffer(Buf, B::VertexInput); break;
				case 15: Accepted = P.ReadBuffer(Buf, B::IndexInput); break;
				case 16: Accepted = P.ReadBuffer(Buf, B::IndirectRead); break;
				case 17: Accepted = P.ReadTexture(OnlyColor, T::DepthReadOnly); break;
				case 18: Accepted = P.WriteTexture(OnlySampled, T::StorageWrite); break;
				}
				Failed = P.HasError();
				return [](const FRDGPassContext&) {};
			}, Keep);
			const bool Fault = Graph.HasBuildError();
			// Never submit malformed declarations on a backend that still accepts them.
			if (!Fault) Graph.Abort();
			else Check(!Graph.Execute(Tasks), "faulted declaration must reject submit");
			std::printf("RDG conflict kind=%u accepted=%d error=%d added=%d fault=%d\n",
				Kind, Accepted, Failed, Added, Fault);
			Check(!Accepted && Failed && !Added && Fault, "conflicting or invalid pass access");
		}
		{
			auto Present = Begin();
			const auto Color = Present.CreateTransientTexture(FRHITextureDesc{});
			Require(Present.SetPresentSource(Color), "declare presentation");
			Require(Present.AddPass("ColorOnly", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				Require(P.WriteTexture(Color), "color");
				return [](const FRDGPassContext&) {};
			}), "color pass");
			Check(!Present.Execute(Tasks), "present must require transfer source usage");
		}
		if (Rhi.GetCapabilities().bSupportsAsyncComputeBatches)
		{
			auto Compute = Begin();
			const auto Target = Compute.CreateTransientTexture(Texture());
			Check(!Compute.AddPass("WrongQueue", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				Require(P.WriteTexture(Target), "color");
				P.SetFlags(ERDGPassFlags::AsyncCompute);
				return [](const FRDGPassContext&) {};
			}) && Compute.HasBuildError(), "late queue flag accepted a graphics attachment");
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
			Check(!FirstRead.Execute(Tasks), "merged write hid an uninitialized present-source read");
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
			Require(Graph.Execute(Tasks), "schedule undeclared lookup");
			const auto Submitted = Rdg.WaitForSubmissions();
			Check(!Submitted && Resolved == 3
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
			FRDGBuilder Graph(Rdg, { ERDGQueuePolicy::GraphicsOnly, Enabled });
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
		// IDs decrease here. The newest result follows execution order, not the highest ID.
		std::vector<FRDGBuilder> Pending;
		for (unsigned I = 0; I < 6; ++I)
		{
			FRDGBuilder Graph(Rdg);
			Observe(Graph);
			Require(Graph.AddPass("Reverse", [](IRDGPassBuilder&) -> FRDGExecuteFn
			{
				return [](const FRDGPassContext&) {};
			}, Keep), "reverse timing declaration");
			Pending.push_back(std::move(Graph));
		}
		std::fill(LastSource.begin(), LastSource.end(), 0);
		while (!Pending.empty())
		{
			auto Graph = std::move(Pending.back());
			Pending.pop_back();
			const auto Source = std::exchange(LastSource[Graph.GetSlot()], Graph.GetGraphId());
			Require(ExecuteAndDrain(Graph), "reverse timing execution");
			std::vector<FRDGPassGpuTiming> Times;
			const bool Available = Rdg.GetLastGraphGpuTimings(Times);
			if (Capacity && Source)
			{
				Check(Available && Times.size() == 1 && Times.front().GraphId == Source
					&& Times.front().PassName == "Reverse", "reverse timing source was discarded");
			}
			else Check(!Available && Times.empty(), "reverse timing published a stale source");
		}
		std::printf("RDG timing switch capacity=%u slots=%zu\n", Capacity, Rdg.GetSlotCount());
	}

	void SlotPreparation(const FWorkerPool& Pool)
	{
		// Cancellation, a false return, and an exception must leave the device untouched.
		for (unsigned Kind = 0; Kind < 4; ++Kind)
		{
			const auto Epoch = Rhi.GetCurrentFrameEpoch();
			auto Graph = Begin();
			const auto Index = Graph.GetSlot();
			struct FProbe { std::atomic<unsigned> Calls{0}, Records{0}; };
			auto Probe = std::make_shared<FProbe>();
			Require(Graph.OnSlotReady([this, Probe, Index, Kind, &Pool]
			{
				if (Pool.GetCurrentWorkerIndex() >= 0 || !Rhi.IsSlotComplete(Index)) return false;
				++Probe->Calls;
				if (Kind == 2) throw std::runtime_error("slot preparation failure");
				return Kind == 3;
			}), "slot callback declaration");
			Require(Graph.AddPass("Prepared", [Probe](IRDGPassBuilder&) -> FRDGExecuteFn
			{
				return [Probe](const FRDGPassContext&) { if (Probe->Calls == 1) ++Probe->Records; };
			}, Keep), "prepared graph");
			Check(!Probe->Calls, "slot callback ran while declaring");
			if (!Kind) Graph.Abort();
			else if (Kind < 3) Check(!Graph.Execute(Tasks) && !Graph, "failed preparation scheduled a submit");
			else Require(ExecuteAndDrain(Graph), "slot callback recovery");
			Check(Probe->Calls.load() == (Kind ? 1u : 0u) && Probe->Records.load() == (Kind == 3 ? 1u : 0u), "slot readiness ordering");
			if (Kind < 3) Check(Rhi.GetCurrentFrameEpoch() == Epoch, "failed preparation reached device");
		}
	}

	void Reentrancy(const FWorkerPool& Pool)
	{
		const auto Before = Rhi.GetCurrentFrameEpoch();
		for (bool Execute : {false, true})
		{
			auto First = Begin();
			const auto Buf = First.CreateTransientBuffer(Buffer());
			bool Submitted = false;
			const bool Added = First.AddPass("CloseDuringSetup", [&](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				(void)P.WriteBuffer(Buf);
				if (Execute) Submitted = First.Execute(Tasks);
				else First.Abort();
				return [](const FRDGPassContext&) {};
			}, Keep);
			Check(!Submitted && (!Added || First.IsValid()), "reentrant setup executed its owner");
			First.Abort();
			Check(Rdg.WaitForSubmissions() && Before == Rhi.GetCurrentFrameEpoch(), "setup reached device");
		}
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
		Require(ExecuteAndDrain(Clean), "control before reentrant preparation");
		const auto PreviousGraph = Snapshot().GraphId;
		for (bool Throw : {false, true})
		{
			auto Graph = Begin();
			auto Probe = std::make_shared<const int>(0);
			std::weak_ptr<const int> Token = Probe;
			Require(Graph.OnSlotReady([this, Throw]
			{
				if (Throw) throw std::runtime_error("preparation failure");
				Rdg.Shutdown();
				return true;
			}), "declare reentrant preparation");
			Require(Graph.AddPass("RejectedPreparation", [&](IRDGPassBuilder&) -> FRDGExecuteFn
			{
				return [Capture = std::move(Probe)](const FRDGPassContext&) { (void)Capture; };
			}, Keep), "capture before rejected preparation");
			Check(!Graph.Execute(Tasks) && Rdg.IsInitialized() && Token.expired(), "preparation failure must drain captures");
			FRDGGraphInspectSnapshot Previous{};
			Check(Rdg.GetLastCompiledGraphSnapshot(Previous) && Previous.GraphId == PreviousGraph,
				"failed dispatch replaced the published snapshot");
		}
		auto Recovery = Begin();
		Check(ExecuteAndDrain(Recovery), "recovery after rejected reentrancy");
	}

	void DriverWait(const FWorkerPool& Pool)
	{
		// Keep all workers occupied. Opening more graphs than physical slots must
		// never wait for a previous recording. Execution can help retire its slot.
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

		constexpr unsigned PassCount = 257;
		auto Helped = std::make_shared<std::atomic<unsigned>>(0);
		FRDGBuilder First(Rdg);
		Observe(First);
		const auto FirstSlot = Slot;
		const auto* FrozenCount = First.AllocObject<std::shared_ptr<const unsigned>>(std::make_shared<const unsigned>(PassCount));
		Require(FrozenCount != nullptr, "driver graph input");
		std::weak_ptr<const unsigned> Input = *FrozenCount;
		for (unsigned I = 0; I < PassCount; ++I)
		{
			Require(First.AddPass("DriverRecord", [&](IRDGPassBuilder&) -> FRDGExecuteFn
			{
				return [Helped, FrozenCount, I, &Pool](const FRDGPassContext&)
				{
					if (Pool.GetCurrentWorkerIndex() < 0 && I < **FrozenCount) ++*Helped;
				};
			}, Keep), "driver pass");
		}
		const auto FirstRun = First.Execute(Tasks);
		Require(FirstRun && FirstRun.Task.IsValid(), "driver graph");
		Check(!Input.expired() && !First.AllocObject<unsigned>(0), "pending execution lost input or allowed allocation");
		std::vector<FRDGBuilder> Pending;
		for (std::size_t N = 0; N < Rdg.GetSlotCount(); ++N)
		{
			Pending.emplace_back(Rdg);
			Observe(Pending.back());
		}
		Check(!Helped->load() && Slot == FirstSlot && !Gate->TimedOut, "declaration waited for physical slot");
		auto Next = Pending.back().Execute(Tasks);
		if (Next) Tasks.Wait(Next.Task);
		Gate->Exit.release(Workers);
		Tasks.Wait();
		Check(Next && Rdg.WaitForSubmissions() && !Gate->TimedOut && Helped->load() == PassCount && Input.expired(),
			"driver failed to help slot reuse while workers were occupied");
	}

	// Both modes copy one packet per graph. Setup borrows it synchronously and only
	// the returned recorders capture it by value. No dispatch or device work here.
	void CompareSnapshotOwnership()
	{
		struct FPacket
		{
			FRDGBufferHandle Target;
			std::array<std::uint32_t, 64> Words;
		};
		FPacket Packet{};
		std::iota(Packet.Words.begin(), Packet.Words.end(), 0x12340000u);
		const auto Epoch = Rhi.GetCurrentFrameEpoch();
		constexpr unsigned Warmup = 2, Samples = 12;
		using FTimes = std::array<double, Samples>;
		const auto Median = [](FTimes Values)
		{
			std::sort(Values.begin(), Values.end());
			return (Values[Samples / 2 - 1] + Values[Samples / 2]) * 0.5;
		};
		for (const unsigned Fanout : {1u, 16u, 128u, 1024u})
		{
			const auto Batch = std::clamp(1024u / Fanout, 1u, 64u);
			std::vector<FRDGBuilder> Drafts(Batch);
			std::array<FTimes, 2> Build{}, Cleanup{};
			auto Desc = Buffer(Fanout * sizeof(std::uint32_t));
			Desc.Usage = ERHIBufferUsage::TransferDst;
			for (unsigned Round = 0; Round < Warmup + Samples; ++Round)
			{
				for (unsigned Step = 0; Step < 2; ++Step)
				{
					const unsigned Mode = (Round + Step) % 2;
					const auto Start = FClock::now();
					for (auto& Graph : Drafts)
					{
						Graph = FRDGBuilder(Rdg, {ERDGQueuePolicy::GraphicsOnly, false});
						Packet.Target = Graph.CreateTransientBuffer(Desc);
						Require(Packet.Target.IsValid(), "snapshot benchmark target");
						const auto Declare = [&](auto Input)
						{
							Require(Input != nullptr, "snapshot benchmark allocation");
							for (unsigned I = 0; I < Fanout; ++I)
							{
								Require(Graph.AddPass("Snapshot.Fill", [&](IRDGPassBuilder& P) -> FRDGExecuteFn
								{
									if (!P.WriteBuffer(Input->Target, ERHIBufferState::TransferDst)) return {};
									return [Input, I](const FRDGPassContext& C)
									{
										C.CommandList.FillBuffer(C.GetRHIBuffer(Input->Target), I * sizeof(std::uint32_t),
											sizeof(std::uint32_t), Input->Words[I % Input->Words.size()]);
									};
								}, Keep), "snapshot benchmark declaration");
							}
						};
						if (Mode) Declare(Graph.AllocObject<FPacket>(Packet));
						else Declare(std::make_shared<const FPacket>(Packet));
					}
					const auto Built = FClock::now();
					for (const auto& Graph : Drafts) Observe(Graph);
					const auto BeforeAbort = FClock::now();
					for (auto& Graph : Drafts) Graph.Abort();
					const auto Done = FClock::now();
					if (Round >= Warmup)
					{
						Build[Mode][Round - Warmup] = Ms(Start, Built) * 1000 / Batch;
						Cleanup[Mode][Round - Warmup] = Ms(BeforeAbort, Done) * 1000 / Batch;
					}
				}
			}
			std::printf("RDG snapshot fanout=%u bytes=%zu graphs_per_sample=%u samples=%u "
				"shared_build_us=%.3f graph_build_us=%.3f shared_abort_us=%.3f graph_abort_us=%.3f\n",
				Fanout, sizeof(FPacket), Batch, Samples, Median(Build[0]), Median(Build[1]),
				Median(Cleanup[0]), Median(Cleanup[1]));
		}
		Check(Rhi.GetCurrentFrameEpoch() == Epoch, "snapshot declaration benchmark submitted device work");
	}

	// Hold the GPU command stream and submission order constant. Measure only CPU
	// recording including dispatch/join, with slot admission and readback outside.
	void CompareRecording(const FWorkerPool& Pool, unsigned Lists, unsigned Commands)
	{
		constexpr unsigned Samples = 5;
		constexpr std::array<unsigned, 3> Grain{0, 1, 8};
		std::array<std::array<double, Samples>, Grain.size()> Times{};
		std::vector<std::uint32_t> Output(Lists * Commands);
		std::vector<FRHICommandListHandle> Handles(Lists);
		auto Desc = Buffer(Output.size() * sizeof(std::uint32_t));
		Desc.Usage = ERHIBufferUsage::TransferDst | ERHIBufferUsage::TransferSrc;
		for (unsigned Round = 0; Round <= Samples; ++Round)
		{
			for (unsigned Step = 0; Step < Grain.size(); ++Step)
			{
				const unsigned Mode = (Round + Step) % Grain.size();
				(void)Tasks.Advance(++Frame);
				Require(Rhi.BeginFrameSlot(0), "recording cost admission");
				const auto Dst = Rhi.CreateBuffer(Desc);
				Require(Dst.IsValid(), "recording cost destination");
				struct FRelease
				{
					IRHI& Rhi;
					FRHIBufferHandle Dst;
					~FRelease() { Rhi.DestroyBuffer(Dst); }
				} Release{Rhi, Dst};
				const unsigned Seed = 1 + Round * 5 + Mode;
				std::fill(Handles.begin(), Handles.end(), FRHICommandListHandle{});
				const auto Record = [&](std::size_t First, std::size_t End)
				{
					for (auto I = First; I < End; ++I)
					{
						auto* List = Rhi.AcquireCommandList(0, Pool.GetCurrentParallelSlot());
						if (!List) continue;
						List->Begin();
						for (unsigned N = 0; N < Commands; ++N)
						{
							const auto Word = static_cast<unsigned>(I) * Commands + N;
							List->FillBuffer(Dst, Word * 4, 4, Seed + Word);
						}
						const auto ListResult = List->End();
						if (ListResult.Executable) Handles[I] = ListResult.Handle;
					}
				};
				const auto Start = FClock::now();
				if (!Grain[Mode]) Record(0, Lists);
				else
				{
					const auto Join = Tasks.ParallelFor("Compare.Record", Lists, Grain[Mode],
						[&](FTaskBuilder&) { return Record; });
					Require(Join.IsValid(), "recording cost scheduling");
					Tasks.Wait(Join);
				}
				const auto Elapsed = Ms(Start, FClock::now());
				if (Round) Times[Mode][Round - 1] = Elapsed;
				FRHISubmitBatch Batch{};
				Batch.CommandLists = Handles;
				Require(Rhi.SubmitBatches(0, std::span{&Batch, 1}), "recording cost submission");
				Require(Rhi.ReadbackBuffer(Dst, std::as_writable_bytes(std::span(Output))), "recording cost readback");
				for (unsigned N = 0; N < Output.size(); ++N)
					Require(Output[N] == Seed + N, "serial/parallel recording disagreement");
			}
		}
		for (auto& Values : Times) std::sort(Values.begin(), Values.end());
		std::printf("RHI recording lists=%u commands_per_list=%u n=%u serial_us=%.2f task_us=%.2f group8_us=%.2f match=1\n",
			Lists, Commands, Samples, Times[0][Samples / 2] * 1000, Times[1][Samples / 2] * 1000,
			Times[2][Samples / 2] * 1000);
	}

	void Run(const FWorkerPool& Pool)
	{
		Require(!Tasks.Frame(), "application task graph unexpectedly advanced");
		FRDGBuilder Early(Rdg);
		Observe(Early);
		const auto Epoch = Rhi.GetCurrentFrameEpoch();
		Check(!Early.Execute(Tasks) && !Early && !Tasks.Frame() && Rhi.GetCurrentFrameEpoch() == Epoch,
			"execution before the first Advance reached the scheduler or device");
		CopyGraphs(EDriver::BeforeAdvance, 1);
		CopyGraphs(EDriver::SingleEpoch, 257);
		CopyGraphs(EDriver::Graphics, 37);
		CopyGraphs(EDriver::Alternate, 17);
		ParallelDeclarations(Pool);
		RecordingOverlap(Pool);
		FrozenRecording(Pool);
		Ownership();
		Require(Rdg.CreateOrResizeRenderTarget("Target", Texture()), "create target");
		StaleHandles();
		SetupFailures();
		Imports();
		Pruning();
		PassDeclarations();
		PassVisibility();
		TimingPolicy();
		SparseTargets();
		Restart(Pool);
		TransientPools();
		SlotPreparation(Pool);
		Reentrancy(Pool);
		DriverWait(Pool);
		CompareSnapshotOwnership();
	}
};

class FRDGGraphStressApp final : public FEngineBase
{
	int OnRun() override
	{
		auto Rhi = GetRHI();
		auto Rdg = GetRDGService();
		if (!Rhi || !Rdg) return 1;
		// Default device width is valid for a standalone RHI client, but RDG also
		// needs a recording slot for the driver helping the worker pool.
		if (WorkerPool().GetParallelSlotCount() > 1)
		{
			if (!Rhi->Initialize(FRHIInitDesc{})) return 1;
			const bool Rejected = Rhi->GetParallelWorkerSlots() == 1 && !Rdg->Initialize(WorkerPool())
				&& !Rdg->IsInitialized() && Rhi->IsInitialized();
			if (Rdg->IsInitialized()) Rdg->Shutdown();
			Rhi->ShutdownDevice();
			if (!Rejected) return 1;
		}
		FRHIInitDesc Desc{};
		Desc.FramesInFlight = 2;
		Desc.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
		if (!Rhi->Initialize(std::move(Desc))) return 1;
		if (Rhi->GetSwapchainInfo().Surface != ERHISurfaceStatus::Unsupported || !Rdg->Initialize(WorkerPool()))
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
		auto Validation = Rhi->GetCounters().ValidationErrors;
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
			FRDGBuilder Graph(*Rdg);
			if (!Graph || Graph.GetSlot() >= Seen.size() || Rdg->GetSlotCount() != Seen.size())
			{
				Stress.Check(false, "invalid render slot");
				break;
			}
			Stress.Observe(Graph);
			++Seen[Graph.GetSlot()];
			Stress.Check(Graph.Execute(TaskSystem()) && !Graph, "overlapped graph");
		}
		Stress.Check(Seen == std::array<unsigned, 3>{32, 32, 32}, "unused GPU slot");
		Stress.Check(Rdg->WaitForSubmissions(), "ring drain");
		std::printf("RDG CPU slots=%zu GPU slot use=%u/%u/%u\n",
			TaskSystem().FramesInFlight(), Seen[0], Seen[1], Seen[2]);
		Rdg->Shutdown();
		try
		{
			Stress.CompareRecording(WorkerPool(), 4, 1);
			Stress.CompareRecording(WorkerPool(), 64, 1);
			Stress.CompareRecording(WorkerPool(), 64, 32);
		}
		catch (const std::exception& E)
		{
			std::printf("Recording comparison failed: %s\n", E.what());
			++Stress.Failures;
		}
		Validation += Rhi->GetCounters().ValidationErrors;
		Stress.Check(Validation == 0, "ring validation");
		Rhi->ShutdownDevice();
		std::printf("RDG summary failures=%d validation=%llu\n", Stress.Failures,
			static_cast<unsigned long long>(Validation));
		return Stress.Failures ? 1 : 0;
	}
};
} // namespace
MAHO_IMPLEMENT_ENGINE(FRDGGraphStressApp)
