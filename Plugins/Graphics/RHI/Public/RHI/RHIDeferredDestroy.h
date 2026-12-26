// Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Optional epoch-based delay before invalidating GPU handles. The backend
///        also pins recorded resources and waits for graphics and compute retirement.
///        Callers own the lifetime of indirect references until submission.
/// @note Threading: every mutating and observing call is serialized by an internal mutex, so one queue may
///       be fed from a streaming thread and flushed from the render thread. The `IRHI&`-taking calls must
///       not be made concurrently with `IRHI::ShutdownDevice` (the same rule the RHI itself has).
/// @note The class is deliberately NOT copyable / movable: a move would relocate the mutex and the handle
///       vector while another thread is inside `Flush`, which is a data race no assertion could catch.
#pragma once

#include <RHI/IRHI.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief Default "frames of slack" a retired handle keeps before it may be released (`3`).
///
/// Optional retention policy, independent of the number of frames in flight.
inline constexpr std::uint64_t KDefaultDeferredDestroyDelayFrames = 3;

/// @brief Which `IRHI::Destroy*` entry point an enqueued handle belongs to.
/// @note Named `...Type` (never `Kind`) exactly like every other classification enum in the codebase.
enum class EDeferredDestroyResourceType : std::uint8_t
{
	Buffer          = 0,
	Texture         = 1,
	Pipeline        = 2,
	ComputePipeline = 3,
};

/// @brief One retired handle waiting for its epoch gate to open.
///
/// Stored as plain `{Index, Generation}` words instead of the typed handle so ONE vector can hold all four
/// resource families: the conversion happens exactly once, on the way back out to `IRHI::Destroy*`, so a
/// buffer can never be fed to `DestroyTexture` by accident.
struct FDeferredDestroyEntry
{
	EDeferredDestroyResourceType Type       = EDeferredDestroyResourceType::Buffer;
	std::uint32_t                Index      = 0;
	std::uint32_t                Generation = 0; ///< `0` == invalid handle (released immediately)
	std::uint64_t                SubmitEpoch = 0; ///< the epoch the caller observed when it retired it
	std::uint64_t                WaitEpoch   = 0; ///< release once `IsFrameEpochComplete(WaitEpoch)`
};

static_assert(std::is_trivially_copyable_v<FDeferredDestroyEntry>
		&& sizeof(FDeferredDestroyEntry) <= 32,
	"a deferred-destroy entry must stay a small trivially-copyable record (no cross-DLL owning pointer)");

/// @brief Epoch-gated FIFO of GPU handles retired by a feature (buffer / texture / pipeline).
class FRHIDeferredDestroyQueue
{
public:
	/// @param InDelayFrames Extra epochs of slack added to the submit epoch (`3` by default).
	explicit FRHIDeferredDestroyQueue(
		std::uint64_t InDelayFrames = KDefaultDeferredDestroyDelayFrames) noexcept
		: DelayFrames(InDelayFrames)
	{
	}

	FRHIDeferredDestroyQueue(const FRHIDeferredDestroyQueue&)            = delete;
	FRHIDeferredDestroyQueue& operator=(const FRHIDeferredDestroyQueue&) = delete;
	FRHIDeferredDestroyQueue(FRHIDeferredDestroyQueue&&)                 = delete;
	FRHIDeferredDestroyQueue& operator=(FRHIDeferredDestroyQueue&&)      = delete;
	~FRHIDeferredDestroyQueue()                                          = default;

	// ── Configuration ──────────────────────────────────────────────────────────────────────

	/// @brief Sets the slack added to every subsequently enqueued handle's submit epoch.
	void SetDelayFrames(std::uint64_t InDelayFrames) noexcept
	{
		const std::lock_guard Lock(Mutex);
		DelayFrames = InDelayFrames;
	}

	[[nodiscard]] std::uint64_t GetDelayFrames() const noexcept
	{
		const std::lock_guard Lock(Mutex);
		return DelayFrames;
	}

	// ── Enqueue (explicit epoch context) ───────────────────────────────────────────────────

	/// @brief Retires `Handle` after the submission that last used it.
	/// @param SubmitEpoch The epoch the caller saw when it issued that work
	///                    (`IRHI::GetCurrentFrameEpoch()`, or the value it stored earlier).
	///                    `0` means "ask the RHI right now".
	/// @param RHI         The device the handle belongs to (used ONLY to resolve `SubmitEpoch == 0`).
	///
	/// The release epoch is `(SubmitEpoch > 0 ? SubmitEpoch : RHI.GetCurrentFrameEpoch()) + DelayFrames`:
	/// the gate is a MONOTONIC epoch comparison, so `Flush` can never release a handle whose last submit is
	/// still running -- even if that submit landed on a different ring slot than the caller expects.
	void EnqueueBuffer(FRHIBufferHandle Handle, std::uint64_t SubmitEpoch, const IRHI& RHI)
	{
		Enqueue(EDeferredDestroyResourceType::Buffer, Handle.Index, Handle.Generation, SubmitEpoch, RHI);
	}

	void EnqueueTexture(FRHITextureHandle Handle, std::uint64_t SubmitEpoch, const IRHI& RHI)
	{
		Enqueue(EDeferredDestroyResourceType::Texture, Handle.Index, Handle.Generation, SubmitEpoch, RHI);
	}

	void EnqueuePipeline(FRHIPipelineHandle Handle, std::uint64_t SubmitEpoch, const IRHI& RHI)
	{
		Enqueue(EDeferredDestroyResourceType::Pipeline, Handle.Index, Handle.Generation, SubmitEpoch, RHI);
	}

	void EnqueueComputePipeline(FRHIComputePipelineHandle Handle, std::uint64_t SubmitEpoch,
		const IRHI& RHI)
	{
		Enqueue(EDeferredDestroyResourceType::ComputePipeline, Handle.Index, Handle.Generation,
			SubmitEpoch, RHI);
	}

	// ── Enqueue (ambient RHI, for header-only call sites) ──────────────────────────────────
	//
	// The two-argument forms resolve `Maho::GetRHI()` internally, so a feature's `Public/` header can
	// retire a handle without threading an `IRHI&` through its whole call chain. When no RHI is installed
	// the entry is still recorded with the supplied epoch. Always drain on the same device
	// that created the handle, before shutting it down. Delay arithmetic saturates at UINT64_MAX.

	void EnqueueBuffer(FRHIBufferHandle Handle, std::uint64_t SubmitEpoch)
	{
		EnqueueWithAmbientRHI(EDeferredDestroyResourceType::Buffer, Handle.Index, Handle.Generation,
			SubmitEpoch);
	}

	void EnqueueTexture(FRHITextureHandle Handle, std::uint64_t SubmitEpoch)
	{
		EnqueueWithAmbientRHI(EDeferredDestroyResourceType::Texture, Handle.Index, Handle.Generation,
			SubmitEpoch);
	}

	void EnqueuePipeline(FRHIPipelineHandle Handle, std::uint64_t SubmitEpoch)
	{
		EnqueueWithAmbientRHI(EDeferredDestroyResourceType::Pipeline, Handle.Index, Handle.Generation,
			SubmitEpoch);
	}

	void EnqueueComputePipeline(FRHIComputePipelineHandle Handle, std::uint64_t SubmitEpoch)
	{
		EnqueueWithAmbientRHI(EDeferredDestroyResourceType::ComputePipeline, Handle.Index,
			Handle.Generation, SubmitEpoch);
	}

	// ── Draining ───────────────────────────────────────────────────────────────────────────

	/// @brief Destroys every entry whose epoch gate is open. Safe to call once per frame.
	/// @return How many handles were actually released (`0` on a frame where nothing is ready yet).
	/// @note Destruction happens OUTSIDE the internal lock (a `Destroy*` call marshals onto the RHI thread
	///       and may take a while), and in FIFO order, so a queue's release order is deterministic.
	[[nodiscard]] std::size_t Flush(IRHI& RHI)
	{
		std::vector<FDeferredDestroyEntry> Ready;
		{
			const std::lock_guard Lock(Mutex);
			const auto Completed = RHI.GetCompletedFrameEpoch();
			std::size_t First = 0;
			while (First < Entries.size() && Entries[First].WaitEpoch > Completed) ++First;
			if (First == Entries.size()) return 0;
			// Allocate before touching Entries. Stable compaction keeps both orders.
			Ready.reserve(Entries.size() - First);
			std::size_t Write = First;
			for (std::size_t I = First; I < Entries.size(); ++I)
			{
				if (Entries[I].WaitEpoch <= Completed) Ready.push_back(Entries[I]);
				else Entries[Write++] = Entries[I];
			}
			Entries.resize(Write);
		}

		Destroy(Ready, RHI);
		return Ready.size();
	}

	/// @brief Releases EVERY remaining handle, including the ones still gated.
	///
	/// @warning The caller MUST have already returned from `IRHI::WaitIdle()` (that is the whole point of
	///          the name). This is the `Shutdown` path: it exists so a plugin can prove "0 pending, 0 leaked
	///          handles" instead of logging a leak it cannot attribute.
	/// @return How many handles were released.
	[[nodiscard]] std::size_t FlushAllAfterWaitIdle(IRHI& RHI)
	{
		std::vector<FDeferredDestroyEntry> Remaining;
		{
			const std::lock_guard Lock(Mutex);
			Remaining.swap(Entries);
		}

		Destroy(Remaining, RHI);
		return Remaining.size();
	}

	// ── Observation ────────────────────────────────────────────────────────────────────────

	/// @brief How many handles are still waiting for their epoch gate (an assertion, not a policy).
	[[nodiscard]] std::size_t GetPendingCount() const noexcept
	{
		const std::lock_guard Lock(Mutex);
		return Entries.size();
	}

	[[nodiscard]] bool IsEmpty() const noexcept { return GetPendingCount() == 0; }

	/// @brief Copy of the pending entries, in FIFO order (diagnostics / tests; never required to drain).
	[[nodiscard]] std::vector<FDeferredDestroyEntry> GetPendingEntries() const
	{
		const std::lock_guard Lock(Mutex);
		return Entries;
	}

private:
	// ── Internals ──────────────────────────────────────────────────────────────────────────

	void Enqueue(EDeferredDestroyResourceType Type, std::uint32_t Index, std::uint32_t Generation,
		std::uint64_t SubmitEpoch, const IRHI& RHI)
	{
		const std::uint64_t Base = (SubmitEpoch > 0) ? SubmitEpoch : RHI.GetCurrentFrameEpoch();

		// An invalid handle carries no GPU object at all: retiring one would only make `Flush` return a
		// count that does not correspond to a real resource, so it is dropped at the door.
		if (Generation == 0)
		{
			return;
		}

		const std::lock_guard Lock(Mutex);
		Entries.push_back(FDeferredDestroyEntry{ Type, Index, Generation, SubmitEpoch,
			Base > UINT64_MAX - DelayFrames ? UINT64_MAX : Base + DelayFrames });
	}

	void EnqueueWithAmbientRHI(EDeferredDestroyResourceType Type, std::uint32_t Index,
		std::uint32_t Generation, std::uint64_t SubmitEpoch)
	{
		if (Generation == 0)
		{
			return;
		}

		const auto RHI = GetRHI();
		const std::uint64_t Base = ((SubmitEpoch > 0) ? SubmitEpoch
			: (RHI ? RHI->GetCurrentFrameEpoch() : 0));

		const std::lock_guard Lock(Mutex);
		Entries.push_back(FDeferredDestroyEntry{ Type, Index, Generation, SubmitEpoch,
			Base > UINT64_MAX - DelayFrames ? UINT64_MAX : Base + DelayFrames });
	}

	// Batch only consecutive like resources. Fixed scratch bounds stack use and
	// needs no further allocations after we take ownership of the ready entries.
	static void Destroy(std::span<const FDeferredDestroyEntry> Ready, IRHI& RHI)
	{
		using T = EDeferredDestroyResourceType;
		const auto Batch = [&]<class Handle>(T Type)
		{
			std::array<Handle, 512> Handles;
			std::size_t Count = 0;
			while (Count < Handles.size() && Count < Ready.size() && Ready[Count].Type == Type)
			{
				Handles[Count] = { Ready[Count].Index, Ready[Count].Generation };
				++Count;
			}
			if constexpr (std::is_same_v<Handle, FRHIBufferHandle>) RHI.DestroyResources({}, {Handles.data(), Count});
			else RHI.DestroyResources({Handles.data(), Count}, {});
			Ready = Ready.subspan(Count);
		};
		while (!Ready.empty())
		{
			const auto& Entry = Ready.front();
			switch (Entry.Type)
			{
			case T::Buffer:  Batch.template operator()<FRHIBufferHandle>(T::Buffer); continue;
			case T::Texture: Batch.template operator()<FRHITextureHandle>(T::Texture); continue;
			case T::Pipeline: RHI.DestroyPipeline({Entry.Index, Entry.Generation}); break;
			case T::ComputePipeline: RHI.DestroyComputePipeline({Entry.Index, Entry.Generation}); break;
			}
			Ready = Ready.subspan(1);
		}
	}

	mutable std::mutex                Mutex;
	std::uint64_t                     DelayFrames = KDefaultDeferredDestroyDelayFrames;
	std::vector<FDeferredDestroyEntry> Entries;
};

} // namespace Maho
