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
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using FClock = std::chrono::steady_clock;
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
	int Failures = 0;

	void Check(bool Ok, const char* Label)
	{
		if (!Ok)
		{
			++Failures;
			std::printf("RDG FAIL frame=%llu %s\n", static_cast<unsigned long long>(Frame), Label);
		}
	}

	FRDGFrame Begin()
	{
		(void)Tasks.Advance(++Frame);
		auto Graph = Rdg.BeginFrame(Tasks);
		Require(static_cast<bool>(Graph), "BeginFrame");
		Slot = Graph->GetFrameSlot();
		return Graph;
	}

	bool Submit(FRDGFrame& Graph)
	{
		const bool Scheduled = Graph.Submit();
		const bool Ok = Rdg.WaitForSubmissions();
		return Scheduled && Ok && Rdg.LastSubmitSucceeded();
	}

	FRDGGraphInspectSnapshot Snapshot()
	{
		FRDGGraphInspectSnapshot S;
		Require(Rdg.GetLastCompiledGraphSnapshot(S) && S.FrameNumber == Frame, "snapshot");
		return S;
	}

	void StaleHandles()
	{
		FRDGTextureHandle OldT;
		FRDGBufferHandle OldB;
		{
			auto Graph = Begin();
			OldT = Graph->CreateTransientTexture(Texture());
			OldB = Graph->CreateTransientBuffer(Buffer());
			Require(OldT.IsValid() && OldB.IsValid(), "initial handles");
			Require(Submit(Graph), "initial empty submit");
		}
		// Round one crosses slots. Round two uses the original slot after recycling.
		for (unsigned Round = 1; Round <= 2; ++Round)
		{
			auto Graph = Begin();
			const auto NewT = Graph->CreateTransientTexture(Texture(16));
			const auto NewB = Graph->CreateTransientBuffer(Buffer(128));
			const auto Selected = Graph->CreateTransientTexture(Texture(32));
			Require(Graph->SetPresentSource(Selected), "valid present source");
			const bool Replaced = Graph->SetPresentSource(OldT);
			const auto Width = Graph->GetTextureExtent(OldT).Width;
			const auto Size = Graph->GetBufferSize(OldB);
			bool ReadT = false, ReadB = false;
			const bool Added = Graph->AddPass("Stale", [&](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				ReadT = P.ReadTexture(OldT);
				ReadB = P.ReadBuffer(OldB);
				return [](const FRDGPassContext&) {};
			});
			std::printf("RDG stale delta=%u slot=%zu oldT=%u/%llu newT=%u/%llu oldB=%u/%llu newB=%u/%llu "
						"resolved=%u/%llu replaced=%d read=%d/%d add=%d fault=%d\n",
				Round, Slot, OldT.Index, static_cast<unsigned long long>(OldT.Generation), NewT.Index, static_cast<unsigned long long>(NewT.Generation),
				OldB.Index, static_cast<unsigned long long>(OldB.Generation), NewB.Index, static_cast<unsigned long long>(NewB.Generation),
				Width, static_cast<unsigned long long>(Size), Replaced, ReadT, ReadB, Added, Graph->HasBuildError());
			Check(!Replaced && Graph->GetPresentSource() == Selected, "stale present source must not replace selection");
			Check(!Width && !Size, "stale handles must not resolve to new resources");
			Check(!ReadT && !ReadB && !Added && Graph->HasBuildError(), "stale reads must fault the frame");
			// Never send a graph with an unexpectedly accepted stale alias to the driver.
			if (!Graph->HasBuildError()) Graph.Abort();
			else Check(!Graph.Submit(), "faulted graph must be rejected");
		}
	}

	void SetupFailures()
	{
		for (unsigned Kind = 0; Kind < 4; ++Kind)
		{
			std::atomic<int> Recorded{0};
			auto Graph = Begin();
			Require(Graph->AddPass("Admitted", [&](IRDGPassBuilder&) -> FRDGExecuteFn
			{
				return [&](const FRDGPassContext&) { ++Recorded; };
			}, Keep), "setup control");
			bool Added = false, Threw = false;
			try
			{
				if (Kind == 0)
					Added = Graph->AddPass("MissingSetup", {}, Keep);
				else
					Added = Graph->AddPass("InvalidSetup", [Kind](IRDGPassBuilder& P) -> FRDGExecuteFn
					{
						if (Kind == 1) throw std::runtime_error("injected setup error");
						if (Kind == 2) (void)P.WriteTexture({});
						if (Kind == 3) (void)P.WriteBuffer({UINT32_MAX, 1});
						return [](const FRDGPassContext&) {};
					}, Keep);
			}
			catch (...) { Threw = true; }
			const bool Fault = Graph->HasBuildError();
			const bool Accepted = Submit(Graph);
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
			const auto External = [&] { return Graph->ImportExternalTexture("Aliased", RhiTarget,
				Texture(), ERHITextureState::Undefined); };
			const auto Named = [&] { return Graph->ImportRenderTarget("Target"); };
			const auto A = Reverse ? External() : Named();
			const auto B = Reverse ? Named() : External();
			Require(A.IsValid() && B.IsValid(), "imports");
			Require(Graph->AddPass("Write", [A](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				(void)P.WriteTexture(A);
				return [](const FRDGPassContext&) {};
			}), "import write");
			Require(Graph->AddPass("Read", [B](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				(void)P.ReadTexture(B);
				return [](const FRDGPassContext&) {};
			}, Keep), "import read");
			Require(Submit(Graph), "import submit");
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
		const auto A = Graph->ImportExternalTexture("A", RhiTarget, Texture(), ERHITextureState::ShaderRead);
		const auto B = Graph->ImportExternalTexture("B", RhiTarget, Texture(), ERHITextureState::ShaderRead);
		Check(A.IsValid() && A == B, "consistent texture import deduplication");
		const auto Bad = Graph->ImportExternalTexture("C", RhiTarget, Texture(16), ERHITextureState::ColorAttachment);
		std::printf("RDG conflict texture accepted=%d fault=%d\n", Bad.IsValid(), Graph->HasBuildError());
		Check(!Bad.IsValid() && Graph->HasBuildError(), "contradictory texture descriptor and state");
		Graph.Abort();

		const auto Raw = Rhi.CreateBuffer(Buffer());
		Require(Raw.IsValid(), "external buffer");
		auto Next = Begin();
		const auto BA = Next->ImportExternalBuffer("A", Raw, Buffer());
		const auto BB = Next->ImportExternalBuffer("B", Raw, Buffer());
		Check(BA.IsValid() && BA == BB, "consistent buffer import deduplication");
		const auto BadB = Next->ImportExternalBuffer("C", Raw, Buffer(128), ERHIBufferState::StorageReadWrite);
		std::printf("RDG conflict buffer accepted=%d fault=%d\n", BadB.IsValid(), Next->HasBuildError());
		Check(!BadB.IsValid() && Next->HasBuildError(), "contradictory buffer descriptor and state");
		Next.Abort();
		Rhi.DestroyBuffer(Raw);
	}

	void Restart(const FWorkerPool& Pool)
	{
		Check(Rdg.Initialize(Pool) && Rdg.GetFramesInFlight() == Rhi.GetFramesInFlight(),
			"frame configuration must come from the device");
		auto Late = Begin();
		(void)Tasks.Advance(++Frame);
		Check(!Late.Submit(), "do not submit an earlier frame in a different task epoch");

		unsigned Hijacked = 0, StillValid = 0, Resolved = 0;
		for (int Iter = 0; Iter < 12; ++Iter)
		{
			auto Old = Begin();
			auto T = Old->CreateTransientTexture(Texture());
			auto B = Old->CreateTransientBuffer(Buffer());
			Rdg.Shutdown();
			FRDGGraphInspectSnapshot SnapshotAfterStop;
			Check(!Rdg.GetLastCompiledGraphSnapshot(SnapshotAfterStop), "stale snapshot after shutdown");
			if (Old || Old.Get() || Old.IsValid()) ++StillValid;
			Require(Rdg.Initialize(Pool), "restart after abort");
			if (Iter % 2 == 1) (void)Tasks.Advance(++Frame);
			auto Next = Begin();
			Require(Next->CreateTransientTexture(Texture(16)).IsValid()
				&& Next->CreateTransientBuffer(Buffer(128)).IsValid(), "restarted resources");
			if (Next->GetTextureExtent(T).Width || Next->GetBufferSize(B)) ++Resolved;
			bool Stolen = false;
			switch (Iter % 3)
			{
			case 0: Old.Abort(); break;
			case 1: Stolen = Old.Submit(); break;
			default: Old = std::move(Next); Next = std::move(Old); break;
			}
			const bool NextOk = Submit(Next);
			if (!NextOk || Stolen) ++Hijacked;
		}
		std::printf("RDG restarts=12 stale_frames=%u hijacked=%u stale_resources=%u\n", StillValid, Hijacked, Resolved);
		Check(!StillValid && !Hijacked && !Resolved, "old scopes and resources must expire on shutdown");
	}

	void SparseTargets()
	{
		auto Graph = Begin();
		Check(Graph->GetSwapchainExtent().Width == Rhi.GetSwapchainExtent().Width
			&& Rdg.GetSwapchainExtent().Height == Rhi.GetSwapchainExtent().Height,
			"headless graph fabricated a swapchain extent");
		const auto First = Graph->ImportRenderTarget("Target");
		Require(First.IsValid() && Rdg.CreateOrResizeRenderTarget("Target", Texture(24)), "resize");
		Check(First == Graph->ImportRenderTarget("Target") && Graph->GetTextureExtent(First).Width == 8,
			"a frame must retain its first import across resize");
		Graph.Abort();
		auto Next = Begin();
		Check(Next->GetTextureExtent(Next->ImportRenderTarget("Target")).Width == 24, "resize visible next frame");
		Next.Abort();
		auto Last = Begin();
		Require(Rdg.DestroyRenderTarget("Target"), "remove before first import");
		Check(!Last->ImportRenderTarget("Target").IsValid(), "removed target must not be resurrected by a snapshot");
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
				auto Open = Rdg.BeginFrame(Tasks);
				Require(Open.IsValid(), "sparse graph");
				if (Count) Require(Open->ImportRenderTarget(Names.back()).IsValid(), "one active target");
				if (N >= 16) Samples[N - 16] = 1000.0 * Ms(Start, FClock::now());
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
		auto Scratch = Graph->CreateTransientBuffer(Buffer());
		for (unsigned I = 0; I < DeadCount; ++I)
		{
			const auto Next = Graph->CreateTransientBuffer(Buffer());
			Require(Graph->AddPass("DeadBranch", [&, I, Scratch, Next](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				if (I) (void)P.ReadBuffer(Scratch);
				(void)P.WriteBuffer(Next);
				return [&](const FRDGPassContext&) { ++Recorded; };
			}), "dead branch setup");
			Scratch = Next;
		}
		auto Shared = Graph->CreateTransientBuffer(Buffer());
		for (unsigned I = 0; I < 4; ++I)
		{
			Require(Graph->AddPass("LiveBranch", [&, I, Shared](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				if (I == 0 || I == 3) (void)P.WriteBuffer(Shared);
				else (void)P.ReadBuffer(Shared);
				return [&](const FRDGPassContext&) { ++Recorded; };
			}, Keep), "live branch setup");
		}
		const auto Start = FClock::now();
		Require(Submit(Graph), "prune submit");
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
			const auto Bad = Graph->CreateTransientBuffer(Invalid, std::span(Data).first(Size));
			Check(!Bad.IsValid() && Graph->HasBuildError(), "invalid initial data must fault the graph");
			Check(!Submit(Graph) && Rhi.GetCurrentFrameEpoch() == Epoch, "invalid initial data reached submission");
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
			const auto Out = Graph->ImportExternalBuffer("Result", Dest.Handle, DestDesc, ERHIBufferState::Undefined);
			Require(Out.IsValid(), "initial data output import");
			const std::array<std::uint32_t, Width> Zero{};
			const auto Unused = Graph->CreateTransientBuffer(Desc, std::as_bytes(std::span(Zero)));
			const auto Dead = Graph->CreateTransientBuffer(DestDesc);
			Require(Unused.IsValid() && Dead.IsValid(), "dead initial data");
			Require(Graph->AddPass("DeadUpload", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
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
					Src = Graph->CreateTransientBuffer(Desc, std::as_bytes(std::span(Words).first(Length)));
					Words.fill(0xdeadbeefu);
				}
				Require(Src.IsValid() && Graph->GetBufferSize(Src) == Desc.SizeBytes, "initial data capacity");
				Require(Graph->AddPass("ReadPrefix", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
				{
					Require(P.ReadBuffer(Src, ERHIBufferState::TransferSrc)
						&& P.WriteBuffer(Out, ERHIBufferState::TransferDst), "initial data copy access");
					return [=](const FRDGPassContext& C)
					{
						C.CommandList.CopyBuffer(C.GetRHIBuffer(Src), C.GetRHIBuffer(Out), Bytes, 0, Offset);
					};
				}), "initial data copy setup");
			}
			Require(Graph.Submit(), "initial data submit");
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
		const auto Out = Graph->ImportExternalBuffer("Result", Dest.Handle, DestDesc, ERHIBufferState::Undefined);
		Require(Out.IsValid(), "stress output import");
		std::vector<FRDGBufferHandle> Buffers(Count);
		const auto Copy = [&](unsigned I)
		{
			const auto Source = Buffers[I];
			Require(Graph->AddPass("Copy", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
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
			const auto B = Buffers[I] = Graph->CreateTransientBuffer(Desc);
			Require(B.IsValid(), "transient declaration");
			Require(Graph->AddPass("Fill", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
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
		Require(Graph.Submit(), "live submit");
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
			const auto Tex = Graph->CreateTransientTexture(Texture());
			const auto Buf = Graph->CreateTransientBuffer(Buffer());
			bool Accepted = false, Failed = false;
			const bool Added = Graph->AddPass("Conflict", [&](IRDGPassBuilder& P) -> FRDGExecuteFn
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
			const bool Fault = Graph->HasBuildError();
			// Never submit malformed declarations on a backend that still accepts them.
			if (!Fault) Graph.Abort();
			else Check(!Graph.Submit(), "faulted declaration must reject submit");
			std::printf("RDG conflict kind=%u accepted=%d error=%d added=%d fault=%d\n",
				Kind, Accepted, Failed, Added, Fault);
			Check(!Accepted && Failed && !Added && Fault, "conflicting or invalid pass access");
		}
		{
			auto FirstRead = Begin();
			const auto Target = FirstRead->CreateTransientTexture(Texture());
			Require(FirstRead->SetPresentSource(Target), "present source");
			Require(FirstRead->AddPass("LoadUndefined", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				Require(P.ReadTexture(Target, T::ColorAttachment) && P.WriteTexture(Target)
					&& P.WriteTexture(Target, T::ColorAttachment), "same attachment state");
				return [](const FRDGPassContext&) {};
			}), "mixed attachment access");
			Check(!FirstRead.Submit(), "merged write hid an uninitialized present-source read");
		}
		auto Graph = Begin();
		auto Desc = Texture();
		Desc.Usage = Desc.Usage | ERHITextureUsage::Storage;
		Desc.DebugName = "Image";
		const auto Tex = Graph->CreateTransientTexture(Desc);
		const auto Buf = Graph->CreateTransientBuffer(Buffer());
		Require(Graph->AddPass("Init", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
		{
			Require(P.WriteTexture(Tex, T::StorageWrite) && P.WriteBuffer(Buf), "initial writes");
			Require(P.WriteTexture(Tex, T::StorageWrite) && P.WriteBuffer(Buf, B::Undefined), "same writes");
			return [](const FRDGPassContext&) {};
		}), "init");
		for (bool WriteFirst : {false, true})
		{
			Require(Graph->AddPass("Repeated", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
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
		Require(Graph->AddPass("Observer", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
		{
			Require(P.ReadBuffer(Buf, B::StorageReadWrite) && P.ReadTexture(Tex, T::StorageWrite), "observe");
			Require(P.ReadBuffer(Buf, B::StorageReadWrite) && P.ReadTexture(Tex, T::StorageWrite), "same reads");
			return [](const FRDGPassContext&) {};
		}, Keep), "observer");
		Require(Submit(Graph), "duplicate access submit");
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
			const auto Tex = Graph->CreateTransientTexture(Texture());
			const auto Buf = Graph->CreateTransientBuffer(Buffer());
			std::atomic<unsigned> Resolved{0};
			Require(Graph->AddPass("Owner", [=, &Resolved](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				if (!P.WriteTexture(Tex) || !P.WriteBuffer(Buf)) return {};
				return [=, &Resolved](const FRDGPassContext& C)
				{
					if (C.GetRHITexture(Tex).IsValid() && C.GetRHIBuffer(Buf).IsValid()) Resolved |= 1;
				};
			}, Keep), "pass-local owner");
			Require(Graph->AddPass("Undeclared", [=, &Resolved](IRDGPassBuilder&) -> FRDGExecuteFn
			{
				return [=, &Resolved](const FRDGPassContext& C)
				{
					const bool Visible = Kind ? C.GetRHITexture(Tex).IsValid() : C.GetRHIBuffer(Buf).IsValid();
					Resolved |= Visible ? 4u : 2u;
				};
			}, Keep), "undeclared lookup");
			Require(Graph.Submit(), "schedule undeclared lookup");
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
		const auto RunTimed = [&](const char* Name, bool Enabled, const char* Expected)
		{
			(void)Tasks.Advance(++Frame);
			auto Graph = Rdg.BeginFrame(Tasks, { ERDGQueuePolicy::GraphicsOnly, Enabled });
			Require(static_cast<bool>(Graph), "timing frame");
			Require(Graph->AddPass(Name, [](IRDGPassBuilder&) -> FRDGExecuteFn
			{
				return [](const FRDGPassContext&) {};
			}, Keep), "timing pass");
			Require(Submit(Graph), "timing submit");
			Check(Snapshot().Stats.TimedPassCount == (Enabled && Capacity ? 1u : 0u), "interval count");
			std::vector<FRDGPassGpuTiming> Results{{ "stale", 1.0 }};
			const bool Available = Rdg.GetLastFrameGpuTimings(Results);
			if (Capacity && Expected)
			{
				Check(Available && Results.size() == 1 && Results.front().PassName == Expected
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
		std::printf("RDG timing switch capacity=%u slots=%zu\n", Capacity, Rdg.GetFramesInFlight());
	}

	void Reentrancy(const FWorkerPool& Pool)
	{
		// These callbacks intentionally violate the non-reentrancy contract. Every case
		// must fail closed without publishing the partial graph or mutating another frame.
		(void)Tasks.Advance(++Frame);
		auto First = Rdg.BeginFrame(Tasks);
		Require(First.IsValid(), "reentrancy begin");
		const auto Buf = First->CreateTransientBuffer(Buffer());
		bool Reopened = false;
		const bool Added = First->AddPass("AbortDuringSetup", [&](IRDGPassBuilder& P) -> FRDGExecuteFn
		{
			(void)P.WriteBuffer(Buf);
			First.Abort();
			Reopened = Rdg.BeginFrame(Tasks).IsValid();
			return [](const FRDGPassContext&) {};
		});
		Check(!Added && !First && !Reopened, "abort and nested reopen during setup");

		auto Second = Begin();
		const bool Kept = Second->AddPass("ShutdownDuringSetup", [&](IRDGPassBuilder&) -> FRDGExecuteFn
		{
			Rdg.Shutdown();
			return [](const FRDGPassContext&) {};
		});
		Check(!Kept && !Second && !Rdg.IsInitialized(), "setup callback revived a closed service");
		Require(Rdg.Initialize(Pool), "restart after setup shutdown");
		auto Clean = Begin();
		Require(Submit(Clean), "control before binder");
		const auto PreviousFrame = Snapshot().FrameNumber;
		for (bool Throw : {false, true})
		{
			auto Graph = Begin();
			auto Probe = std::make_shared<int>(0);
			std::weak_ptr<int> Token = Probe;
			Require(Graph->AddPass("ClaimFailure", [&, Throw](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				P.AddCpuClaim([this, Throw](FTaskBuilder&)
				{
					if (Throw) throw std::runtime_error("claim failure");
					Rdg.Shutdown();
				});
				return [Capture = std::move(Probe)](const FRDGPassContext&) { ++*Capture; };
			}, Keep), "declare binder");
			Check(!Graph.Submit() && Rdg.IsInitialized() && Token.expired(), "binder failure must drain captures");
			FRDGGraphInspectSnapshot Previous{};
			Check(Rdg.GetLastCompiledGraphSnapshot(Previous) && Previous.FrameNumber == PreviousFrame,
				"failed dispatch replaced the published snapshot");
		}
		auto Recovery = Begin();
		Check(Submit(Recovery), "recovery after rejected reentrancy");
	}

	void Run(const FWorkerPool& Pool)
	{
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
		std::array<unsigned, 3> Seen{};
		for (unsigned N = 0; N < 96; ++N)
		{
			const auto Adv = TaskSystem().Advance(++Stress.Frame);
			auto Frame = Rdg->BeginFrame(TaskSystem());
			if (!Frame || Frame->GetFrameSlot() >= Seen.size())
			{
				Stress.Check(false, "invalid render slot");
				break;
			}
			++Seen[Frame->GetFrameSlot()];
			Stress.Check(Frame->GetFrameSlot() == Adv.Frame % Seen.size(), "render slot derived from CPU ring");
			Stress.Check(Frame.Submit(), "overlapped frame");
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
