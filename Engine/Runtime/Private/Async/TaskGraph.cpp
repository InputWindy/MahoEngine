// Adapted from InputWindy/Maho2 (73e19235), Engine/Core/Private/Task/TaskGraph.cpp.
// Copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
#include <Runtime/Async/TaskGraph.h>

#if defined(_MSC_VER)
#  pragma warning(disable: 4324) // intentional cache-line separation for hot counters
#endif

#include <Core/Diagnostics/Assertion.h>
#include <Runtime/Async/TaskTrace.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace Maho
{
namespace
{

constexpr std::uint32_t KChunkBits         = 10;                  // 1024 nodes per chunk
constexpr std::uint32_t KChunkSize         = 1u << KChunkBits;
constexpr std::uint32_t KChunkMask         = KChunkSize - 1u;
constexpr std::uint32_t KMaxChunks         = 1024;                // up to 1M live nodes
#if MAHO_DO_CHECK || MAHO_WITH_TRACE
constexpr std::size_t   KDebugNameBufSize  = 64;
#endif
#if MAHO_WITH_TRACE
std::atomic<std::uint64_t> NextTraceGraph{1};
#endif
constexpr int           KStallWatchdogSec  = 3;

struct FSubsequentList
{
	static constexpr std::size_t KInlineCap = 4;

	std::array<std::uint32_t, KInlineCap> Inline{};
	std::uint32_t                         InlineCount = 0;
	std::vector<std::uint32_t>            Overflow;

	void Add(std::uint32_t NodeIndex)
	{
		if (InlineCount < KInlineCap)
		{
			Inline[InlineCount++] = NodeIndex;
		}
		else
		{
			Overflow.push_back(NodeIndex);
		}
	}

	void Clear() noexcept
	{
		InlineCount = 0;
		Overflow.clear();
	}

	void MoveTo(FSubsequentList& Out) noexcept
	{
		Out.Inline      = Inline;
		Out.InlineCount = InlineCount;
		Out.Overflow    = std::move(Overflow);
		InlineCount     = 0;
		Overflow.clear();
	}

	template <typename TFn>
	void ForEach(TFn&& Fn) const
	{
		for (std::uint32_t I = 0; I < InlineCount; ++I)
		{
			Fn(Inline[I]);
		}
		for (std::uint32_t Idx : Overflow)
		{
			Fn(Idx);
		}
	}
};

#if MAHO_DO_CHECK || MAHO_WITH_TRACE
void CopyDebugName(char (&Dst)[KDebugNameBufSize], std::string_view Src) noexcept
{
	if (Src.empty())
	{
		Dst[0] = '\0';
		return;
	}
	const std::size_t Len = std::min(Src.size(), KDebugNameBufSize - 1u);
	std::memcpy(Dst, Src.data(), Len);
	Dst[Len] = '\0';
}
#endif

} // namespace

struct FTaskGraph::FImpl
{
	struct alignas(64) FTaskNode
	{
		// ODD while live (1, 3, 5...), EVEN once completed (2, 4, 6...).
		std::atomic<std::uint32_t> Generation{ 0 };

		// Unmet predecessors + 1 registration token held during Submit().
		std::atomic<std::int32_t>  Unmet{ 0 };

		mutable std::mutex         EdgeMutex;
		bool                       bClosed = true;
		FSubsequentList            Subsequents;

		FImpl*                     Owner = nullptr;
		std::uint32_t              Index = FTaskHandle::KInvalidIndex;
		FTaskCallable              Body;
#if MAHO_DO_CHECK || MAHO_WITH_TRACE
		char                       DebugName[KDebugNameBufSize]{};
#endif
	};

	struct FNodeChunk
	{
		std::array<FTaskNode, KChunkSize> Nodes;
	};

	explicit FImpl(FWorkerPool& InPool)
		: Pool(InPool)
	{
		for (auto& Slot : Chunks)
		{
			Slot.store(nullptr, std::memory_order_relaxed);
		}
	}

	~FImpl()
	{
		for (auto& Slot : Chunks)
		{
			delete Slot.load(std::memory_order_relaxed);
			Slot.store(nullptr, std::memory_order_relaxed);
		}
	}

	FWorkerPool&                                     Pool;
#if MAHO_WITH_TRACE
	const std::uint64_t TraceGraph = NextTraceGraph.fetch_add(1, std::memory_order_relaxed);
#endif
	std::array<std::atomic<FNodeChunk*>, KMaxChunks> Chunks;

	std::mutex                                       AllocMutex;
	std::uint32_t                                    NextFreshIndex = 0;
	std::vector<std::uint32_t>                       FreeSlots;

	// Closing and entering Submit share one atomic transition. In particular
	// there is no gap before allocation in which the host can see a drained graph.
	static constexpr std::uint64_t Closed = std::uint64_t{1} << 63;
	std::atomic<std::uint64_t> Admission{0};

	bool EnterSubmit() noexcept
	{
		auto State = Admission.load(std::memory_order_acquire);
		while (!(State & Closed))
		{
			if (Admission.compare_exchange_weak(State, State + 1, std::memory_order_acq_rel))
				return true;
		}
		return false;
	}

	struct FSubmission
	{
		FImpl& Graph;
		FTaskCallable& Body;
		~FSubmission()
		{
			Body.Reset(); // Also covers failure while allocating the slot.
			Graph.Admission.fetch_sub(1, std::memory_order_release);
		}
	};

	alignas(64) std::atomic<std::uint64_t>           Outstanding{ 0 };
	alignas(64) std::atomic<std::uint32_t>           SleepingWaiters{ 0 };
	std::mutex                                       WaitMutex;
	std::condition_variable                          WaitCv;

	[[nodiscard]] FTaskNode* GetNode(std::uint32_t Index) const noexcept
	{
		const std::uint32_t ChunkIdx = Index >> KChunkBits;
		if (ChunkIdx >= KMaxChunks)
		{
			return nullptr;
		}
		FNodeChunk* Chunk = Chunks[ChunkIdx].load(std::memory_order_acquire);
		return (Chunk != nullptr) ? &Chunk->Nodes[Index & KChunkMask] : nullptr;
	}

	FTaskNode* AllocateSlot()
	{
		std::lock_guard Lock(AllocMutex);
		if (!FreeSlots.empty())
		{
			const std::uint32_t ReusedIdx = FreeSlots.back();
			FreeSlots.pop_back();
			return GetNode(ReusedIdx);
		}

		const std::uint32_t FreshIdx = NextFreshIndex;
		const std::uint32_t ChunkIdx = FreshIdx >> KChunkBits;
		MAHO_VERIFY(ChunkIdx < KMaxChunks);

		if (Chunks[ChunkIdx].load(std::memory_order_relaxed) == nullptr)
		{
			// A worker returning a node to the free list must never allocate.
			FreeSlots.reserve(FreshIdx + KChunkSize);
			auto* NewChunk = new FNodeChunk();
			for (std::uint32_t Offset = 0; Offset < KChunkSize; ++Offset)
			{
				FTaskNode& Node = NewChunk->Nodes[Offset];
				Node.Owner = this;
				Node.Index = (ChunkIdx << KChunkBits) | Offset;
			}
			Chunks[ChunkIdx].store(NewChunk, std::memory_order_release);
		}

		++NextFreshIndex;
		return GetNode(FreshIdx);
	}

	void RecycleSlot(std::uint32_t Index)
	{
		std::lock_guard Lock(AllocMutex);
		FreeSlots.push_back(Index);
	}

	[[nodiscard]] bool IsNodeCompleted(FTaskHandle Handle) const noexcept
	{
		if (!Handle.IsValid())
		{
			return true;
		}
		const FTaskNode* Node = GetNode(Handle.Index);
		if (Node == nullptr)
		{
			return true;
		}
		return Node->Generation.load(std::memory_order_acquire) != Handle.Generation;
	}

	void AttachSubsequent(FTaskHandle PredHandle, FTaskNode& Succ)
	{
		FTaskNode* Pred = GetNode(PredHandle.Index);
		if (Pred == nullptr)
		{
			return;
		}
		if (Pred->Generation.load(std::memory_order_acquire) != PredHandle.Generation)
		{
			return;
		}

		std::lock_guard Lock(Pred->EdgeMutex);
		if (Pred->bClosed || Pred->Generation.load(std::memory_order_acquire) != PredHandle.Generation)
		{
			return;
		}
		// Count only successfully registered edges before releasing the parent.
		Pred->Subsequents.Add(Succ.Index);
		Succ.Unmet.fetch_add(1, std::memory_order_relaxed);
	}

	static void ExecuteEntry(void* RawNode)
	{
		auto* FirstNode = static_cast<FTaskNode*>(RawNode);
		FirstNode->Owner->ExecuteChain(FirstNode);
	}

	void DispatchNode(FTaskNode* Node)
	{
		Pool.Enqueue(FWorkItem{ &FImpl::ExecuteEntry, static_cast<void*>(Node), this });
	}

	void DumpStalledNodes() const
	{
		std::fprintf(stderr, "[Maho TaskGraph] Stall watchdog (>%ds): outstanding=%llu\n",
			KStallWatchdogSec,
			static_cast<unsigned long long>(Outstanding.load(std::memory_order_acquire)));

		std::uint32_t Printed = 0;
		for (std::uint32_t ChunkIdx = 0; ChunkIdx < KMaxChunks; ++ChunkIdx)
		{
			const FNodeChunk* Chunk = Chunks[ChunkIdx].load(std::memory_order_acquire);
			if (Chunk == nullptr)
			{
				break;
			}
			for (const FTaskNode& Node : Chunk->Nodes)
			{
				// A stall diagnostic must not wait for the thread being diagnosed.
				std::unique_lock Lock(Node.EdgeMutex, std::try_to_lock);
				if (!Lock)
					continue;
				const std::uint32_t Gen = Node.Generation.load(std::memory_order_acquire);
				if ((Gen & 1u) != 0u) // ODD => still live
				{
#if MAHO_DO_CHECK || MAHO_WITH_TRACE
					const char* Label = (Node.DebugName[0] != '\0') ? Node.DebugName : "(unnamed)";
#else
					const char* Label = "(stripped)";
#endif
					std::fprintf(stderr, "  live node #%u gen=%u unmet=%d name='%s'\n",
						Node.Index, Gen, Node.Unmet.load(std::memory_order_relaxed), Label);
					if (++Printed >= 32u)
					{
						std::fprintf(stderr, "  ... (truncated)\n");
						std::fflush(stderr);
						return;
					}
				}
			}
		}
		std::fflush(stderr);
	}

	void ExecuteChain(FTaskNode* Current)
	{
		while (Current != nullptr)
		{
			const std::uint32_t LiveGen = Current->Generation.load(std::memory_order_relaxed);
			const FTaskHandle   MyHandle{ Current->Index, LiveGen };

#if MAHO_WITH_TRACE
			FTaskTrace& Trace   = GetTaskTrace();
			const bool bTraceOn = Trace.IsCapturingTasks();
			const std::int64_t StartUs = bTraceOn ? FTaskTrace::NowMicros() : 0;
			char TraceNameCopy[KDebugNameBufSize]{};
			if (bTraceOn)
			{
				CopyDebugName(TraceNameCopy, Current->DebugName);
			}
#endif

			FTaskCallable Body = std::move(Current->Body);
			try
			{
				if (Body)
				{
					Body();
				}
			}
			catch (const std::exception& Error)
			{
#if MAHO_DO_CHECK || MAHO_WITH_TRACE
				char Msg[512];
				std::snprintf(Msg, sizeof(Msg), "FTaskGraph: task '%s' threw: %s",
					Current->DebugName[0] != '\0' ? Current->DebugName : "(unnamed)",
					Error.what());
				ReportError(Msg);
#else
				ReportError(Error.what());
#endif
			}
			catch (...)
			{
#if MAHO_DO_CHECK || MAHO_WITH_TRACE
				char Msg[512];
				std::snprintf(Msg, sizeof(Msg), "FTaskGraph: task '%s' threw unknown exception",
					Current->DebugName[0] != '\0' ? Current->DebugName : "(unnamed)");
				ReportError(Msg);
#else
				ReportError("FTaskGraph: task threw unknown exception");
#endif
			}

			// CRITICAL: destroy the closure and ALL captured objects BEFORE marking the node complete
			// (advancing Generation / decrementing Outstanding). Guarantees Wait() + FreeLibrary can
			// never race a still-running closure destructor.
			Body.Reset();

#if MAHO_WITH_TRACE
			if (bTraceOn)
			{
				const std::int64_t EndUs = FTaskTrace::NowMicros();
				try
				{
					Trace.RecordGraphExecution(TraceGraph, MyHandle, TraceNameCopy,
						static_cast<std::uint32_t>(Pool.GetCurrentParallelSlot()),
						StartUs, EndUs - StartUs);
				}
				catch (...) { ReportError("FTaskGraph: unable to record execution trace"); }
			}
#else
			(void)MyHandle;
#endif

			FSubsequentList ReadyWalk;
			{
				std::lock_guard Lock(Current->EdgeMutex);
				Current->bClosed = true;
				Current->Subsequents.MoveTo(ReadyWalk);
				std::uint32_t NextGen = LiveGen + 1u;
				if (NextGen == 0)
				{
					NextGen = 2u;
				}
				Current->Generation.store(NextGen, std::memory_order_release);
			}

			const std::uint32_t FinishedIdx = Current->Index;

			FTaskNode* NextInline = nullptr;
			ReadyWalk.ForEach([this, &NextInline](std::uint32_t SuccIndex)
			{
				FTaskNode* Succ = GetNode(SuccIndex);
				if (Succ->Unmet.fetch_sub(1, std::memory_order_acq_rel) == 1)
				{
					if (NextInline == nullptr)
					{
						NextInline = Succ;
					}
					else
					{
						// Under queue allocation pressure the worker can run this
						// ready branch itself rather than strand all its successors.
						try { DispatchNode(Succ); }
						catch (...) { ExecuteChain(Succ); }
					}
				}
			});

			RecycleSlot(FinishedIdx);

			if (SleepingWaiters.load(std::memory_order_seq_cst) > 0)
			{
				std::lock_guard Lock(WaitMutex);
				// Publish the new count before waking a full-graph waiter.
				// Destruction synchronizes with the last notifier below.
				Outstanding.fetch_sub(1, std::memory_order_acq_rel);
				WaitCv.notify_all();
			}
			else
			{
				// Last graph access. A non-null continuation owns a count.
				Outstanding.fetch_sub(1, std::memory_order_acq_rel);
			}
			Current = NextInline;
		}
	}

	template <typename TPredicate>
	void WaitUntil(TPredicate&& IsDone)
	{
		auto LastProgressTime = std::chrono::steady_clock::now();
		std::uint64_t LastOutstanding = Outstanding.load(std::memory_order_relaxed);
		bool bDumpedThisStall = false;

		while (!IsDone())
		{
			if (Pool.TryHelpOne(this))
			{
				LastProgressTime = std::chrono::steady_clock::now();
				bDumpedThisStall = false;
				continue;
			}

			bool bDoneInSpin = false;
			for (int Spin = 0; Spin < 16; ++Spin)
			{
				if (IsDone())
				{
					bDoneInSpin = true;
					break;
				}
				if (Pool.TryHelpOne(this))
				{
					LastProgressTime = std::chrono::steady_clock::now();
					bDumpedThisStall = false;
					break;
				}
				std::this_thread::yield();
			}
			if (bDoneInSpin || IsDone())
			{
				break;
			}

			{
				std::unique_lock Lock(WaitMutex);
				SleepingWaiters.fetch_add(1, std::memory_order_seq_cst);
				if (!IsDone())
				{
					WaitCv.wait_for(Lock, std::chrono::microseconds(200), [&]() { return IsDone(); });
				}
				SleepingWaiters.fetch_sub(1, std::memory_order_seq_cst);
			}

			const std::uint64_t CurOutstanding = Outstanding.load(std::memory_order_relaxed);
			if (CurOutstanding != LastOutstanding)
			{
				LastOutstanding  = CurOutstanding;
				LastProgressTime = std::chrono::steady_clock::now();
				bDumpedThisStall = false;
			}
			else if (!bDumpedThisStall
				&& (std::chrono::steady_clock::now() - LastProgressTime) >= std::chrono::seconds(KStallWatchdogSec))
			{
				bDumpedThisStall = true;
				DumpStalledNodes();
			}
		}
	}
};

FTaskGraph::FTaskGraph(FWorkerPool& InPool)
	: Impl(std::make_unique<FImpl>(InPool))
{
}

FTaskGraph::~FTaskGraph()
{
	Close();
	Wait();
	// A spinning waiter may have observed zero before notify_all returned.
	std::lock_guard Lock(Impl->WaitMutex);
}

void FTaskGraph::Close() noexcept
{
	Impl->Admission.fetch_or(FImpl::Closed, std::memory_order_acq_rel);
}

bool FTaskGraph::IsDrained() const noexcept
{
	return Impl->Admission.load(std::memory_order_acquire) == FImpl::Closed
		&& GetOutstandingCount() == 0;
}

FTaskHandle FTaskGraph::Submit(FTaskCallable Body, std::span<const FTaskHandle> Predecessors,
	std::string_view DebugName, std::uint64_t TraceFrame)
{
	if (!Impl->EnterSubmit())
		return KInvalidTaskHandle;
	FImpl::FSubmission Submission{*Impl, Body};
	FImpl::FTaskNode* Node = Impl->AllocateSlot();

	std::uint32_t LiveGen = 0;
	{
		std::lock_guard Lock(Node->EdgeMutex);
		std::uint32_t Prev = Node->Generation.load(std::memory_order_relaxed);
		LiveGen = (Prev == 0) ? 1u : (Prev + 1u);
		if ((LiveGen & 1u) == 0u)
		{
			LiveGen += 1u;
		}
		if (LiveGen == 0)
		{
			LiveGen = 1u;
		}

		Node->Body = std::move(Body);
#if MAHO_DO_CHECK || MAHO_WITH_TRACE
		CopyDebugName(Node->DebugName, DebugName);
#endif
		Node->Subsequents.Clear();
		Node->bClosed = false;
		Node->Unmet.store(1, std::memory_order_relaxed);
		Node->Generation.store(LiveGen, std::memory_order_release);
	}

	Impl->Outstanding.fetch_add(1, std::memory_order_acq_rel);

	const FTaskHandle Handle{ Node->Index, LiveGen };

#if MAHO_WITH_TRACE
	if (GetTaskTrace().IsCapturingTasks())
	{
		try
		{
			GetTaskTrace().RecordGraphSubmit(Impl->TraceGraph, Handle, TraceFrame, DebugName,
				Predecessors.data(), Predecessors.size());
		}
		catch (...) { ReportError("FTaskGraph: unable to record submission trace"); }
	}
#else
	(void)DebugName;
	(void)TraceFrame;
#endif

	try
	{
		for (const FTaskHandle& Pred : Predecessors)
		{
			if (Pred.IsValid() && Pred != Handle)
				Impl->AttachSubsequent(Pred, *Node);
		}
	}
	catch (...)
	{
		// Earlier parents may already reference this index. Retire the empty
		// node through the usual dependency path after releasing its captures.
		Node->Body.Reset();
		if (Node->Unmet.fetch_sub(1, std::memory_order_acq_rel) == 1)
			Impl->ExecuteChain(Node);
		throw;
	}

	if (Node->Unmet.fetch_sub(1, std::memory_order_acq_rel) == 1)
	{
		try { Impl->DispatchNode(Node); }
		catch (...)
		{
			Node->Body.Reset();
			Impl->ExecuteChain(Node);
			throw;
		}
	}

	return Handle;
}

bool FTaskGraph::IsCompleted(FTaskHandle Handle) const noexcept
{
	return Impl->IsNodeCompleted(Handle);
}

void FTaskGraph::Wait(FTaskHandle Handle)
{
	if (!Handle.IsValid())
	{
		return;
	}
	Impl->WaitUntil([this, Handle]() noexcept { return Impl->IsNodeCompleted(Handle); });
}

void FTaskGraph::Wait(std::span<const FTaskHandle> Handles)
{
	if (Handles.empty())
	{
		Impl->WaitUntil([this]() noexcept
		{
			return (Impl->Admission.load(std::memory_order_acquire) & ~FImpl::Closed) == 0
				&& GetOutstandingCount() == 0;
		});
		return;
	}

	Impl->WaitUntil([this, Handles]() noexcept
	{
		for (const FTaskHandle& H : Handles)
		{
			if (!Impl->IsNodeCompleted(H))
			{
				return false;
			}
		}
		return true;
	});
}

std::uint64_t FTaskGraph::GetOutstandingCount() const noexcept
{
	return Impl->Outstanding.load(std::memory_order_acquire);
}

} // namespace Maho
