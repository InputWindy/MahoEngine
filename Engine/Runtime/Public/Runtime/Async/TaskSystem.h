// Adapted from InputWindy/Maho2 (73e19235), Engine/Core/Public/Core/Task/TaskSystem.h.
// Copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief One-stop frame-aware task execution environment (`FTaskSystem`):
///   - Private decentralized `FTaskGraph` + Pimpl `FMemoryAccessLedger` (exact byte-interval overlap + GC)
///   - Mode 1: static signature-recorded `FTaskBuffer` + zero-alloc linear-arena `FTaskSupplies`
///   - Mode 2: dynamic two-phase closure tasks (`AddTask(Name, SetupFn)`) with move-only captures
///   - Mode 3: chunked `ParallelFor` (`GrainSize` slicing for 10k+ ECS workloads with 1 ledger slot + implicit Join)
///   - Submit-thread ownership check (`MAHO_DO_CHECK`) catching accidental concurrent submits on scratch state.
#pragma once

#include <Core/Diagnostics/Assertion.h>
#include <Runtime/Async/AccessLedger.h>
#include <Runtime/Async/EventChannel.h>
#include <Runtime/Async/TaskBuffer.h>
#include <Runtime/Async/TaskBuilder.h>
#include <Runtime/Async/TaskGraph.h>
#include <Runtime/Async/TaskTrace.h>
#include <Runtime/Async/WorkerPool.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <memory>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace Maho
{

struct FFrameAdvance
{
	std::uint64_t Frame        = 0;
	std::size_t   Slot         = 0;
	std::uint64_t RetiredFrame = 0;
};

class FTaskSystem
{
public:
	FTaskSystem(FWorkerPool& InPool, std::size_t InFramesInFlight = 2)
		: K(InFramesInFlight == 0 ? 1 : InFramesInFlight)
		, Ledger(K)
		, Graph(InPool)
	{
	}

	~FTaskSystem()
	{
		Shutdown();
	}

	FTaskSystem(const FTaskSystem&) = delete;
	FTaskSystem& operator=(const FTaskSystem&) = delete;

	// The host closes on the submission thread. Never wait in a module fence.
	void Close() noexcept
	{
		bClosed = true;
		Graph.Close();
	}

	[[nodiscard]] bool IsDrained() const noexcept { return bClosed && Graph.IsDrained(); }

	void Shutdown()
	{
		Graph.Wait();
		InFlightFrames.clear();
		Ledger.Clear();
		ScratchBuilder.Reset();
		OneShotSupplies.Clear();
	}

	/// @brief Opens a new monotonic frame, retires `Frame - K` (with work-helping), and periodically
	///        reclaims expired ledger slots.
	FFrameAdvance Advance(std::uint64_t Frame)
	{
		FSubmitGuard Guard(bInSubmit);
		if (bClosed)
		{
			return {};
		}
		MAHO_CHECKF(Frame > CurrentFrame,
			"FTaskSystem::Advance: frame numbers must strictly increase (got %llu after %llu)",
			static_cast<unsigned long long>(Frame),
			static_cast<unsigned long long>(CurrentFrame));
		if (Frame <= CurrentFrame)
		{
			return {};
		}

		std::uint64_t RetiredFrame = 0;
		while (!InFlightFrames.empty() && (Frame - InFlightFrames.front().Frame) >= K)
		{
			RetiredFrame = InFlightFrames.front().Frame;
			if (!InFlightFrames.front().Handles.empty())
			{
				Graph.Wait(InFlightFrames.front().Handles);
			}
			InFlightFrames.pop_front();
		}

		if (RetiredFrame > 0 && (Frame % K) == 0)
		{
			(void)Ledger.CollectExpiredSlots(Frame);
		}

		InFlightFrames.push_back(FFrameRecord{ Frame, {} });
		CurrentFrame = Frame;
		return FFrameAdvance{ CurrentFrame, Slot(), RetiredFrame };
	}

	/// @brief Mode 1: Submits a pre-recorded `FTaskBuffer` with this frame's concrete `Supplies`.
	std::size_t Submit(const FTaskBuffer& Buffer, FTaskSupplies& Supplies)
	{
		FSubmitGuard Guard(bInSubmit);
		if (bClosed || InFlightFrames.empty())
		{
			return 0;
		}
		MAHO_CHECKF(Buffer.IsReady(), "FTaskBuffer must be finalized with End() before Submit()");
		if (!Buffer.IsReady())
		{
			return 0;
		}

		if (Buffer.RecordedSlot() != KAnySlot && Buffer.RecordedSlot() != Slot())
		{
			ReportError("FTaskSystem::Submit: FTaskBuffer was recorded for a different ring slot");
			return 0;
		}

		auto SupplySpan = Supplies.Items();
		for (FErasedSupply& S : SupplySpan)
		{
			S.Used = 0;
		}

		FSubmissionBatch Batch(Graph, InFlightFrames.back().Handles);
		std::size_t SubmittedCount = 0;
		for (const FTaskBuffer::FRecord& Rec : Buffer.Entries())
		{
			FErasedSupply* Matched = nullptr;
			for (FErasedSupply& Candidate : SupplySpan)
			{
				if (Candidate.TypeId == Rec.TypeId && Candidate.Used < Candidate.Capacity)
				{
					Matched = &Candidate;
					break;
				}
			}

			if (Matched == nullptr)
			{
				ReportError("FTaskSystem::Submit: insufficient supply capacity for recorded task type");
				return SubmittedCount;
			}

			const std::size_t ElemIndex = Matched->Used++;
			const FTaskHandle Handle    = Matched->SubmitOne(
				Supplies.PayloadAt(Matched->ArenaOffset), ElemIndex, CurrentFrame,
				Ledger, Graph, ScratchPredecessors);

			Batch.Track(Handle);
			++SubmittedCount;
		}

		for (const FErasedSupply& S : SupplySpan)
		{
			if (S.Used < S.Capacity)
			{
				ReportError("FTaskSystem::Submit: unused supply entries remained after buffer submission");
			}
		}

		Buffer.NoteSubmitted();
		return SubmittedCount;
	}

	/// @brief Mode 2: Dynamic two-phase closure submission (supports move-only captures!).
	template <typename TSetupFn>
	FTaskHandle AddTask(std::string_view Name, TSetupFn&& Setup)
	{
		FSubmitGuard Guard(bInSubmit);
		if (bClosed || InFlightFrames.empty())
		{
			return KInvalidTaskHandle;
		}

		ScratchBuilder.Reset();
		auto ExecuteFn = std::forward<TSetupFn>(Setup)(ScratchBuilder);

		const std::span<const FAccessClaim> Claims = ScratchBuilder.DeclaredClaims();
		ScratchPredecessors.clear();
		Ledger.DerivePredecessors(CurrentFrame, Claims, ScratchPredecessors);

		for (const FTaskHandle& Extra : ScratchBuilder.ExplicitPredecessors())
		{
			if (Extra.IsValid()
				&& std::find(ScratchPredecessors.begin(), ScratchPredecessors.end(), Extra)
					== ScratchPredecessors.end())
			{
				ScratchPredecessors.push_back(Extra);
			}
		}

		FSubmissionBatch Batch(Graph, InFlightFrames.back().Handles);
		const FTaskHandle Handle = Batch.Track(Graph.Submit(
			std::move(ExecuteFn), ScratchPredecessors, Name, CurrentFrame));
		Ledger.Commit(Handle, CurrentFrame, Claims);
		return Handle;
	}

	/// @brief Mode 3: Chunked ParallelFor for large contiguous workloads (e.g. 10k+ ECS components).
	///
	/// Registers ONE range claim in the ledger (O(1) ledger work regardless of `Count`), fans out
	/// `ceil(Count / GrainSize)` independent chunk tasks in parallel, and commits ONE lightweight
	/// join handle back to the ledger so any downstream task reading/writing the same range or any
	/// element inside it automatically waits for all chunks to complete!
	///
	/// Example:
	///   System.ParallelFor("SimBodies", Bodies.size(), 256, [&](FTaskBuilder& B) {
	///       auto Writable = B.WriteSpan(Bodies);
	///       return [Writable, Dt](std::size_t Begin, std::size_t End) {
	///           for (std::size_t I = Begin; I < End; ++I) { Writable[I].Position += ...; }
	///       };
	///   });
	template <typename TSetupFn>
	FTaskHandle ParallelFor(std::string_view Name, std::size_t Count, std::size_t GrainSize, TSetupFn&& Setup)
	{
		FSubmitGuard Guard(bInSubmit);
		if (bClosed || InFlightFrames.empty() || Count == 0)
		{
			return KInvalidTaskHandle;
		}
		if (GrainSize == 0)
		{
			GrainSize = 64;
		}

		ScratchBuilder.Reset();
		auto ChunkFn = std::forward<TSetupFn>(Setup)(ScratchBuilder);

		const std::span<const FAccessClaim> Claims = ScratchBuilder.DeclaredClaims();
		ScratchPredecessors.clear();
		Ledger.DerivePredecessors(CurrentFrame, Claims, ScratchPredecessors);

		for (const FTaskHandle& Extra : ScratchBuilder.ExplicitPredecessors())
		{
			if (Extra.IsValid()
				&& std::find(ScratchPredecessors.begin(), ScratchPredecessors.end(), Extra)
					== ScratchPredecessors.end())
			{
				ScratchPredecessors.push_back(Extra);
			}
		}

		const std::size_t NumChunks = 1u + (Count - 1u) / GrainSize;

		FSubmissionBatch Batch(Graph, InFlightFrames.back().Handles);
		// Single-chunk fast path: no join node needed at all.
		if (NumChunks == 1)
		{
			const FTaskHandle OnlyHandle = Batch.Track(Graph.Submit(
				[Fn = std::move(ChunkFn), Count]() mutable { Fn(0, Count); },
				ScratchPredecessors, Name, CurrentFrame));
			Ledger.Commit(OnlyHandle, CurrentFrame, Claims);
			return OnlyHandle;
		}

		// Copyable functors have private per-chunk state regardless of their
		// size. Move-only functors must support simultaneous calls.
		using FChunkFn = std::decay_t<decltype(ChunkFn)>;
		if constexpr (std::is_copy_constructible_v<FChunkFn>)
		{
			for (std::size_t ChunkIdx = 0; ChunkIdx < NumChunks; ++ChunkIdx)
			{
				const std::size_t Begin = ChunkIdx * GrainSize;
				const std::size_t End   = Begin + std::min(GrainSize, Count - Begin);
				const FTaskHandle ChunkHandle = Graph.Submit(
					[Fn = ChunkFn, Begin, End]() mutable { Fn(Begin, End); },
					ScratchPredecessors, Name, CurrentFrame);
				Batch.Track(ChunkHandle);
			}
		}
		else
		{
			auto SharedFn = std::make_shared<FChunkFn>(std::move(ChunkFn));
			for (std::size_t ChunkIdx = 0; ChunkIdx < NumChunks; ++ChunkIdx)
			{
				const std::size_t Begin = ChunkIdx * GrainSize;
				const std::size_t End   = Begin + std::min(GrainSize, Count - Begin);
				const FTaskHandle ChunkHandle = Graph.Submit(
					[SharedFn, Begin, End]() { (*SharedFn)(Begin, End); },
					ScratchPredecessors, Name, CurrentFrame);
				Batch.Track(ChunkHandle);
			}
		}

		// Lightweight join node (empty body) acts as the single frontier handle in the ledger.
		const FTaskHandle JoinHandle = Batch.Join(Name, CurrentFrame);
		Ledger.Commit(JoinHandle, CurrentFrame, Claims);
		return JoinHandle;
	}

	/// @brief Convenience Mode 1 single-shot dispatch without pre-recording a buffer.
	template <auto Func, typename... TSupplied>
	FTaskHandle Dispatch(TSupplied... Args)
	{
		FSubmitGuard Guard(bInSubmit);
		if (bClosed || InFlightFrames.empty())
		{
			return KInvalidTaskHandle;
		}
		// The erased submit/destroy functions may live in a plugin. They are
		// needed only during binding, never by the already submitted nodes.
		struct FResetSupplies
		{
			FTaskSupplies& Supplies;
			~FResetSupplies() { Supplies.Clear(); }
		} Reset{ OneShotSupplies };
		OneShotSupplies.Add<Func>(std::move(Args)...);
		FErasedSupply& S = OneShotSupplies.Items()[0];

		FSubmissionBatch Batch(Graph, InFlightFrames.back().Handles);
		for (std::size_t I = 0; I < S.Capacity; ++I)
		{
			Batch.Track(S.SubmitOne(OneShotSupplies.PayloadAt(S.ArenaOffset), I, CurrentFrame,
				Ledger, Graph, ScratchPredecessors));
		}
		return Batch.Join(TStaticTask<Func>::DebugLabel(), CurrentFrame);
	}

	void Wait() { Graph.Wait(); }
	void Wait(FTaskHandle Handle) { Graph.Wait(Handle); }

	std::size_t CollectExpiredLedgerSlots()
	{
		FSubmitGuard Guard(bInSubmit);
		return Ledger.CollectExpiredSlots(CurrentFrame);
	}

	[[nodiscard]] std::uint64_t Frame() const noexcept { return CurrentFrame; }
	[[nodiscard]] std::size_t   Slot() const noexcept { return static_cast<std::size_t>(CurrentFrame % K); }
	[[nodiscard]] std::size_t   FramesInFlight() const noexcept { return K; }
	[[nodiscard]] std::size_t   LedgerActiveEntries() const noexcept { return Ledger.ActiveEntryCount(); }
	[[nodiscard]] std::size_t   LedgerTrackedSlots() const noexcept { return Ledger.TrackedSlotCount(); }

private:
	// A user copy, ledger update or allocation can throw after some nodes
	// have already been published. Finish just this batch before control
	// returns to a caller that may release its data or submit another writer.
	struct FSubmissionBatch
	{
		FTaskGraph& Graph;
		std::vector<FTaskHandle>& Handles;
		const std::size_t First = Handles.size();
		const int Exceptions = std::uncaught_exceptions();

		std::span<const FTaskHandle> Published() const noexcept
		{
			return std::span<const FTaskHandle>(Handles).subspan(First);
		}

		FTaskHandle Track(FTaskHandle Handle)
		{
			try { Handles.push_back(Handle); }
			catch (...)
			{
				Graph.Wait(Handle);
				throw;
			}
			return Handle;
		}

		FTaskHandle Join(std::string_view Name, std::uint64_t Frame)
		{
			const auto Nodes = Published();
			if (Nodes.empty())
				return KInvalidTaskHandle;
			if (Nodes.size() == 1)
				return Nodes.front();
			return Track(Graph.Submit(FTaskCallable{}, Nodes, Name, Frame));
		}

		~FSubmissionBatch()
		{
			if (std::uncaught_exceptions() > Exceptions && !Published().empty())
				Graph.Wait(Published());
		}
	};

	struct FSubmitGuard
	{
#if MAHO_DO_CHECK
		std::atomic<bool>& Flag;
		explicit FSubmitGuard(std::atomic<bool>& InFlag)
			: Flag(InFlag)
		{
			const bool bAlready = Flag.exchange(true, std::memory_order_acq_rel);
			MAHO_CHECKF(!bAlready,
				"FTaskSystem: concurrent or re-entrant submission detected! Submit/AddTask/ParallelFor "
				"must be called serially from the driving submission thread.");
		}
		~FSubmitGuard() { Flag.store(false, std::memory_order_release); }
#else
		explicit FSubmitGuard(std::atomic<bool>&) noexcept {}
#endif
	};

	struct FFrameRecord
	{
		std::uint64_t            Frame = 0;
		std::vector<FTaskHandle> Handles;
	};

	std::size_t              K            = 2;
	std::uint64_t            CurrentFrame = 0;
	bool                     bClosed      = false;
	std::atomic<bool>        bInSubmit{ false };
	FMemoryAccessLedger      Ledger;
	FTaskGraph               Graph;
	std::deque<FFrameRecord> InFlightFrames;
	FTaskBuilder             ScratchBuilder;
	std::vector<FTaskHandle> ScratchPredecessors;
	FTaskSupplies            OneShotSupplies;
};

} // namespace Maho
