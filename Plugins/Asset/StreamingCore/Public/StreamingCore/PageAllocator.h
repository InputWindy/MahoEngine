// Adapted from Maho2 StreamingCore (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <utility>
#include <type_traits>
#include <vector>

namespace Maho::Streaming
{

/// @brief "No page" (`0xFFFFFFFF`), returned by every allocation that could not be satisfied.
inline constexpr std::uint32_t KPageAllocatorInvalidPage = 0xFFFFFFFFu;

/// @brief Frames a page is protected from eviction after its last use (`15`).
inline constexpr std::uint32_t KPageFreeThresholdDefault = 15u;

inline constexpr std::uint32_t KPageMipLevelBits = 4u;

/// @brief Four-bit mip range used to break ties within a frame.
inline constexpr std::uint64_t KPageMipLevelMask = (std::uint64_t{ 1 } << KPageMipLevelBits) - 1u;

/// @brief Why a page pool refused an allocation (the enumeration a regression asserts against).
enum class EPageRefusalType : std::uint8_t
{
	None              = 0, ///< not refused
	Hysteresis        = 1, ///< the LRU page was touched inside the 15-frame band
	AllLocked         = 2, ///< every remaining page is locked / pinned root
	Exhausted         = 3, ///< the pool has no page left at all (an impossible state with correct accounting)
	InvalidPage       = 4, ///< an out-of-range page index was passed in
	DoubleFree        = 5, ///< `Free` on a page that is not allocated
	NotLocked         = 6, ///< `UnlockPage` on a page that is not locked
	AlreadyRoot       = 7, ///< `SetPinnedRoot` restated the same value
	Count             = 8,
};

/// @brief Stable textual name of a refusal reason.
[[nodiscard]] constexpr const char* ToString(EPageRefusalType Type) noexcept
{
	switch (Type)
	{
	case EPageRefusalType::None:        return "None";
	case EPageRefusalType::Hysteresis:  return "Hysteresis";
	case EPageRefusalType::AllLocked:   return "AllLocked";
	case EPageRefusalType::Exhausted:   return "Exhausted";
	case EPageRefusalType::InvalidPage: return "InvalidPage";
	case EPageRefusalType::DoubleFree:  return "DoubleFree";
	case EPageRefusalType::NotLocked:   return "NotLocked";
	case EPageRefusalType::AlreadyRoot: return "AlreadyRoot";
	case EPageRefusalType::Count:       break;
	}
	return "Unknown";
}

/// @brief Everything a page pool publishes (plain words: it crosses a DLL boundary as bytes).
struct FPageAllocatorStats
{
	std::uint64_t Allocations          = 0; ///< successful `Allocate` calls
	std::uint64_t EvictedPages         = 0; ///< of those, how many RECYCLED a live page
	std::uint64_t FreshAllocations     = 0; ///< of those, how many took a never-used page
	std::uint64_t RefusedAllocations   = 0; ///< `Allocate` returned `KPageAllocatorInvalidPage`
	std::uint64_t DeferredByHysteresis = 0; ///< refusals whose reason was the 15-frame band
	std::uint64_t DoubleFreeRejections = 0; ///< `Free` on an unallocated page
	std::uint64_t InvalidPageRejections = 0;
	std::uint64_t Touches              = 0;
	std::uint64_t Locks                = 0;
	std::uint64_t Unlocks              = 0;
	std::uint64_t RootPins             = 0;
	std::uint64_t CompactPasses        = 0; ///< `FCompactLruPagePool::CompactLRU` sweeps
	std::uint32_t LivePages            = 0;
	std::uint32_t LockedPages          = 0;
	std::uint32_t RootPages            = 0;
	std::uint32_t FreePages            = 0; ///< pages present in the LRU heap (i.e. evictable at some point)
	std::uint32_t PeakLivePages        = 0;
	std::uint32_t MaxHeapDepth         = 0; ///< tallest heap ever reached (an O(log N) sanity observable)
	std::uint32_t PoolPages            = 0;
};

static_assert(std::is_trivially_copyable_v<FPageAllocatorStats>,
	"a stats block is copied out by value across the DLL boundary");

/// @brief The general-purpose physical page pool: O(log N) eviction, deterministic tie order.
class FBinaryHeapPageAllocator
{
public:
	FBinaryHeapPageAllocator() = default;

	/// @brief Sizes the pool and puts every page into the heap with key `0` (never used).
	void Initialize(std::uint32_t PageCount, std::uint32_t InPageFreeThreshold = KPageFreeThresholdDefault)
	{
		// Build replacements before touching a live allocator. The identity
		// permutation is already a valid heap of untouched pages.
		std::vector<FPageRecord> NewRecords(PageCount);
		std::vector<std::uint32_t> NewHeap(PageCount), NewReverse(PageCount);
		for (std::uint32_t Page = 0; Page < PageCount; ++Page)
		{
			NewHeap[Page] = Page;
			NewReverse[Page] = Page;
		}
		Records.swap(NewRecords);
		HeapPages.swap(NewHeap);
		PageToHeap.swap(NewReverse);
		HeapSize = PageCount;
		PageFreeThreshold = InPageFreeThreshold;
		LivePages = 0;
		LockedPages = 0;
		RootPages = 0;
		Stats = FPageAllocatorStats{};
		Stats.PoolPages = PageCount;
		Stats.FreePages = PageCount;
		Stats.MaxHeapDepth = HeapDepth();
	}

	[[nodiscard]] bool IsInitialized() const noexcept { return !Records.empty(); }
	[[nodiscard]] std::uint32_t GetPageCount() const noexcept
	{
		return static_cast<std::uint32_t>(Records.size());
	}
	[[nodiscard]] std::uint32_t GetPageFreeThreshold() const noexcept { return PageFreeThreshold; }

	/// @brief Takes the least-recently-used page that is allowed to leave, or `KPageAllocatorInvalidPage`.
	[[nodiscard]] std::uint32_t Allocate(std::uint32_t DesiredMipLevel, std::uint64_t Frame,
		std::uint32_t OwnerId = 0u)
	{
		EPageRefusalType Refusal = EPageRefusalType::None;
		const std::uint32_t Page = AcquireCandidate(Frame, Refusal);
		if (Page == KPageAllocatorInvalidPage)
		{
			CountRefusal(Refusal);
			return KPageAllocatorInvalidPage;
		}
		Commit(Page, DesiredMipLevel, Frame, OwnerId);
		return Page;
	}

	/// @brief Fills `OutPages` with as many pages of the working set as the pool can honour.
	[[nodiscard]] std::uint32_t AllocateWorkingSet(std::uint32_t RequestedPages, std::uint32_t DesiredMipLevel,
		std::uint64_t Frame, std::uint32_t OwnerId, std::span<std::uint32_t> OutPages)
	{
		const std::uint32_t Limit = (std::min)(RequestedPages,
			static_cast<std::uint32_t>(OutPages.size()));
		std::uint32_t Granted = 0;
		for (std::uint32_t Index = 0; Index < Limit; ++Index)
		{
			const std::uint32_t Page = Allocate(DesiredMipLevel, Frame, OwnerId);
			if (Page == KPageAllocatorInvalidPage)
			{
				break;
			}
			OutPages[Index] = Page;
			++Granted;
		}
		return Granted;
	}

	/// @brief Frees `Page`; `false` (counted) on a double free or an out-of-range index.
	[[nodiscard]] bool Free(std::uint32_t Page)
	{
		if (!IsValidPage(Page))
		{
			++Stats.InvalidPageRejections;
			return false;
		}
		FPageRecord& Record = Records[Page];
		if (!Record.bAllocated)
		{
			++Stats.DoubleFreeRejections;
			return false;
		}
		Record.bAllocated = false;
		Record.OwnerId    = 0;
		--LivePages;
		if (Record.bLocked || Record.bRoot)
		{
			return true;
		}
		if (PageToHeap[Page] != KPageAllocatorInvalidPage)
		{
			UpdateKey(PageToHeap[Page]);
		}
		return true;
	}

	/// @brief Marks `Page` used this frame at `MipLevel` (moves it down the heap).
	void Touch(std::uint32_t Page, std::uint64_t Frame, std::uint32_t MipLevel)
	{
		if (!IsValidPage(Page))
		{
			++Stats.InvalidPageRejections;
			return;
		}
		FPageRecord& Record = Records[Page];
		Record.LastUsedFrame = Frame;
		Record.MipLevel      = MipLevel & static_cast<std::uint32_t>(KPageMipLevelMask);
		Record.bEverUsed     = true;
		++Stats.Touches;
		if (Record.bLocked || Record.bRoot)
		{
			return;
		}
		if (PageToHeap[Page] == KPageAllocatorInvalidPage)
		{
			Insert(Page);
		}
		else
		{
			UpdateKey(PageToHeap[Page]);
		}
	}

	/// @brief Pins `Page` out of the eviction heap (`false` + `NotLocked` on a double lock).
	[[nodiscard]] bool LockPage(std::uint32_t Page)
	{
		if (!IsValidPage(Page))
		{
			++Stats.InvalidPageRejections;
			return false;
		}
		FPageRecord& Record = Records[Page];
		if (Record.bLocked)
		{
			++Stats.InvalidPageRejections;
			return false;
		}
		if (PageToHeap[Page] != KPageAllocatorInvalidPage)
		{
			RemoveAt(PageToHeap[Page]);
		}
		Record.bLocked = true;
		++LockedPages;
		++Stats.Locks;
		return true;
	}

	/// @brief Releases a lock and re-inserts the page with the CURRENT frame (so it is not evicted at once).
	[[nodiscard]] bool UnlockPage(std::uint32_t Page, std::uint64_t Frame)
	{
		if (!IsValidPage(Page))
		{
			++Stats.InvalidPageRejections;
			return false;
		}
		FPageRecord& Record = Records[Page];
		if (!Record.bLocked)
		{
			++Stats.InvalidPageRejections;
			return false;
		}
		Record.bLocked = false;
		Record.bEverUsed = true;
		--LockedPages;
		++Stats.Unlocks;
		Record.LastUsedFrame = Frame;
		if (!Record.bRoot && PageToHeap[Page] == KPageAllocatorInvalidPage)
		{
			Insert(Page);
		}
		return true;
	}

	/// @brief Marks `Page` a pinned ROOT: never evicted, never in the heap, for the pool's lifetime.
	[[nodiscard]] bool SetPinnedRoot(std::uint32_t Page, bool bRoot)
	{
		if (!IsValidPage(Page))
		{
			++Stats.InvalidPageRejections;
			return false;
		}
		FPageRecord& Record = Records[Page];
		if (Record.bRoot == bRoot)
		{
			++Stats.InvalidPageRejections;
			return false;
		}
		Record.bRoot = bRoot;
		if (bRoot)
		{
			++RootPages;
			++Stats.RootPins;
			if (PageToHeap[Page] != KPageAllocatorInvalidPage)
			{
				RemoveAt(PageToHeap[Page]);
			}
		}
		else
		{
			--RootPages;
			if (!Record.bLocked && PageToHeap[Page] == KPageAllocatorInvalidPage)
			{
				Insert(Page);
			}
		}
		return true;
	}

	[[nodiscard]] std::uint32_t GetLivePageCount() const noexcept { return LivePages; }
	[[nodiscard]] std::uint32_t GetLockedPageCount() const noexcept { return LockedPages; }
	[[nodiscard]] std::uint32_t GetRootPageCount() const noexcept { return RootPages; }
	[[nodiscard]] std::uint32_t GetHeapSize() const noexcept { return HeapSize; }

	/// @brief `LockedPages / PageCount`, the value the regulator zeroes the bias above.
	[[nodiscard]] float GetLockedFraction() const noexcept
	{
		return Records.empty() ? 0.0f
								: static_cast<float>(LockedPages) / static_cast<float>(Records.size());
	}

	/// @brief Pages that are allocated AND fresh (`LastUsedFrame + threshold >= Frame`).
	[[nodiscard]] std::uint32_t GetVisiblePageCount(std::uint64_t Frame) const noexcept
	{
		std::uint32_t Count = 0;
		for (const FPageRecord& Record : Records)
		{
			if (!Record.bAllocated)
			{
				continue;
			}
			const std::uint64_t Age = (Frame > Record.LastUsedFrame) ? (Frame - Record.LastUsedFrame) : 0u;
			Count += (Age <= PageFreeThreshold) ? 1u : 0u;
		}
		return Count;
	}

	/// @brief `GetVisiblePageCount(Frame) / PageCount` in `[0, 1]`.
	[[nodiscard]] float GetVisibleResidency(std::uint64_t Frame) const noexcept
	{
		return Records.empty() ? 0.0f
								: static_cast<float>(GetVisiblePageCount(Frame))
									/ static_cast<float>(Records.size());
	}

	/// @brief How many allocated pages are still alive (the leak observable: `0` after a clean shutdown).
	[[nodiscard]] std::uint32_t CountAllocatedPages() const noexcept { return LivePages; }
	[[nodiscard]] bool IsLeakFree() const noexcept { return LivePages == 0u; }

	[[nodiscard]] const FPageAllocatorStats& GetStats() const noexcept { return Stats; }

	/// @brief One physical page's state (public, because `GetPageRecord` publishes a borrowed pointer until reinitialization).
	struct FPageRecord
	{
		std::uint64_t LastUsedFrame = 0;
		std::uint32_t OwnerId       = 0;
		std::uint32_t MipLevel      = 0;
		bool          bAllocated    = false;
		bool          bLocked       = false;
		bool          bRoot         = false;
		bool          bEverUsed     = false;
	};

	[[nodiscard]] const FPageRecord* GetPageRecord(std::uint32_t Page) const noexcept
	{
		return IsValidPage(Page) ? &Records[Page] : nullptr;
	}

	/// @brief Snapshot of the stats with the derived gauges refreshed (call before publishing them).
	void RefreshStats() noexcept
	{
		Stats.LivePages    = LivePages;
		Stats.LockedPages  = LockedPages;
		Stats.RootPages    = RootPages;
		Stats.FreePages    = HeapSize;
		Stats.PoolPages    = static_cast<std::uint32_t>(Records.size());
		Stats.PeakLivePages = (std::max)(Stats.PeakLivePages, LivePages);
	}

	/// @brief O(N) audit of the heap's structural invariants (`false` = a bug, not a policy refusal).
	[[nodiscard]] bool Validate() const noexcept
	{
		if (HeapSize > Records.size() || HeapPages.size() != Records.size()
			|| PageToHeap.size() != Records.size()) return false;
		std::uint32_t Live = 0, Locks = 0, Roots = 0;
		for (std::uint32_t I = 0; I < Records.size(); ++I)
		{
			const auto& R = Records[I];
			Live += R.bAllocated;
			Locks += R.bLocked;
			Roots += R.bRoot;
			const auto Slot = PageToHeap[I];
			if (R.bLocked || R.bRoot)
			{
				if (Slot != KPageAllocatorInvalidPage) return false;
			}
			else if (Slot >= HeapSize || HeapPages[Slot] != I) return false;
		}
		if (Live != LivePages || Locks != LockedPages || Roots != RootPages) return false;
		for (std::uint32_t Index = 0; Index < HeapSize; ++Index)
		{
			const std::uint32_t Page = HeapPages[Index];
			if (Page >= Records.size())
			{
				return false;
			}
			if (PageToHeap[Page] != Index)
			{
				return false;
			}
			if (Records[Page].bLocked || Records[Page].bRoot)
			{
				return false;
			}
			if (Index > 0u)
			{
				const std::uint32_t Parent = (Index - 1u) / 2u;
				if (HeapLess(Page, HeapPages[Parent]))
				{
					return false;
				}
			}
		}
		return true;
	}

private:
	[[nodiscard]] bool IsValidPage(std::uint32_t Page) const noexcept
	{
		return Page < static_cast<std::uint32_t>(Records.size());
	}

	// Compare the original records. Packing a used bit and a mip nibble
	// into the epoch loses the five high bits of a 64-bit frame counter.
	[[nodiscard]] bool HeapLess(std::uint32_t Lhs, std::uint32_t Rhs) const noexcept
	{
		const auto& A = Records[Lhs];
		const auto& B = Records[Rhs];
		if (A.bEverUsed != B.bEverUsed) return !A.bEverUsed;
		if (A.LastUsedFrame != B.LastUsedFrame) return A.LastUsedFrame < B.LastUsedFrame;
		if (A.MipLevel != B.MipLevel) return A.MipLevel < B.MipLevel;
		return Lhs < Rhs;
	}

	[[nodiscard]] std::uint32_t HeapDepth() const noexcept
	{
		std::uint32_t Depth = 0;
		std::uint32_t Span  = HeapSize;
		while (Span > 0u)
		{
			++Depth;
			Span >>= 1;
		}
		return Depth;
	}

	void SwapSlots(std::uint32_t Lhs, std::uint32_t Rhs) noexcept
	{
		std::swap(HeapPages[Lhs], HeapPages[Rhs]);
		PageToHeap[HeapPages[Lhs]] = Lhs;
		PageToHeap[HeapPages[Rhs]] = Rhs;
	}

	void SiftUp(std::uint32_t Index) noexcept
	{
		while (Index > 0u)
		{
			const std::uint32_t Parent = (Index - 1u) / 2u;
			if (!HeapLess(HeapPages[Index], HeapPages[Parent]))
			{
				return;
			}
			SwapSlots(Index, Parent);
			Index = Parent;
		}
	}

	void SiftDown(std::uint32_t Index) noexcept
	{
		while (true)
		{
			if (Index >= HeapSize / 2u) return;
			const std::uint32_t Left  = Index * 2u + 1u;
			const std::uint32_t Right = Left + 1u;
			std::uint32_t Smallest = Index;
			if (Left < HeapSize
				&& HeapLess(HeapPages[Left], HeapPages[Smallest]))
			{
				Smallest = Left;
			}
			if (Right < HeapSize
				&& HeapLess(HeapPages[Right], HeapPages[Smallest]))
			{
				Smallest = Right;
			}
			if (Smallest == Index)
			{
				return;
			}
			SwapSlots(Index, Smallest);
			Index = Smallest;
		}
	}

	void Insert(std::uint32_t Page) noexcept
	{
		if (HeapSize >= HeapPages.size())
		{
			return;
		}
		HeapPages[HeapSize] = Page;
		PageToHeap[Page]    = HeapSize;
		++HeapSize;
		SiftUp(HeapSize - 1u);
		Stats.MaxHeapDepth = (std::max)(Stats.MaxHeapDepth, HeapDepth());
	}

	void RemoveAt(std::uint32_t Index) noexcept
	{
		if (Index >= HeapSize)
		{
			return;
		}
		const std::uint32_t Removed = HeapPages[Index];
		--HeapSize;
		PageToHeap[Removed] = KPageAllocatorInvalidPage;
		if (Index != HeapSize)
		{
			HeapPages[Index] = HeapPages[HeapSize];
			PageToHeap[HeapPages[Index]] = Index;
			SiftDown(Index);
			SiftUp(Index);
		}
	}

	void UpdateKey(std::uint32_t Index) noexcept
	{
		SiftDown(Index);
		SiftUp(Index);
	}

	[[nodiscard]] std::uint32_t AcquireCandidate(std::uint64_t Frame, EPageRefusalType& OutRefusal)
	{
		OutRefusal = EPageRefusalType::None;
		if (HeapSize == 0u)
		{
			OutRefusal = (LockedPages + RootPages >= Records.size()) ? EPageRefusalType::AllLocked
																	: EPageRefusalType::Exhausted;
			return KPageAllocatorInvalidPage;
		}

		const std::uint32_t Page = HeapPages[0];
		if (!Records[Page].bEverUsed)
		{
			RemoveAt(0);
			return Page;
		}

		const std::uint64_t LastUsed = Records[Page].LastUsedFrame;
		const bool bAged = Frame > LastUsed && Frame - LastUsed > PageFreeThreshold;
		if (!bAged)
		{
			OutRefusal = EPageRefusalType::Hysteresis;
			return KPageAllocatorInvalidPage;
		}
		RemoveAt(0);
		return Page;
	}

	void Commit(std::uint32_t Page, std::uint32_t DesiredMipLevel, std::uint64_t Frame,
		std::uint32_t OwnerId)
	{
		FPageRecord& Record = Records[Page];
		if (Record.bAllocated)
		{
			++Stats.EvictedPages;
		}
		else
		{
			++Stats.FreshAllocations;
			++LivePages;
		}
		Record.bAllocated    = true;
		Record.bEverUsed     = true;
		Record.OwnerId       = OwnerId;
		Record.MipLevel      = DesiredMipLevel & static_cast<std::uint32_t>(KPageMipLevelMask);
		Record.LastUsedFrame = Frame;
		++Stats.Allocations;
		Stats.PeakLivePages = (std::max)(Stats.PeakLivePages, LivePages);
		Insert(Page);
	}

	void CountRefusal(EPageRefusalType Refusal)
	{
		++Stats.RefusedAllocations;
		if (Refusal == EPageRefusalType::Hysteresis)
		{
			++Stats.DeferredByHysteresis;
		}
	}

	std::vector<FPageRecord>  Records;
	std::vector<std::uint32_t> HeapPages;
	/// @brief Page -> heap index (`KPageAllocatorInvalidPage` when the page is not in the heap).
	std::vector<std::uint32_t> PageToHeap;
	std::uint32_t              HeapSize          = 0;
	std::uint32_t              PageFreeThreshold = KPageFreeThresholdDefault;
	std::uint32_t              LivePages         = 0;
	std::uint32_t              LockedPages       = 0;
	std::uint32_t              RootPages         = 0;
	FPageAllocatorStats        Stats;
};

inline constexpr std::uint32_t KCompactLruIndexNone = 0xFFFFFFFFu;

inline constexpr std::uint32_t KCompactLruFlagReferenced = 0x80000000u;

inline constexpr std::uint32_t KCompactLruIndexMask = 0x7FFFFFFFu;

/// @brief High-throughput LRU pool for NanoMesh physical pages (double-bit + one-pass compaction).
class FCompactLruPagePool
{
public:
	FCompactLruPagePool() = default;

	void Initialize(std::uint32_t PageCount)
	{
		if (PageCount > KCompactLruIndexMask) throw std::length_error("LRU page index range");
		std::vector<std::uint32_t> Reverse(PageCount), Order(PageCount);
		for (std::uint32_t I = 0; I < PageCount; ++I)
		{
			const auto Page = PageCount - 1u - I;
			Reverse[Page] = I;
			Order[I] = Page;
		}
		PageToLru.swap(Reverse);
		LRUToPage.swap(Order);
		LivePages = FrontCursor = 0;
		PageCountTotal = MaxObservedLength = PageCount;
		Stats = {};
		Stats.PoolPages = Stats.FreePages = PageCount;
	}

	[[nodiscard]] bool IsInitialized() const noexcept { return PageCountTotal != 0u; }
	[[nodiscard]] std::uint32_t GetPageCount() const noexcept { return PageCountTotal; }
	[[nodiscard]] std::uint32_t GetLivePageCount() const noexcept { return LivePages; }
	[[nodiscard]] std::uint32_t GetLruLength() const noexcept
	{
		return static_cast<std::uint32_t>(LRUToPage.size());
	}

	/// @brief Takes the least-recently-used page out of the pool, or `KPageAllocatorInvalidPage`.
	[[nodiscard]] std::uint32_t Allocate()
	{
		while (FrontCursor < LRUToPage.size() && LRUToPage[FrontCursor] == KCompactLruIndexNone)
		{
			++FrontCursor;
		}
		if (FrontCursor >= LRUToPage.size())
		{
			++Stats.RefusedAllocations;
			Stats.FreePages = 0;
			return KPageAllocatorInvalidPage;
		}
		const std::uint32_t Entry = LRUToPage[FrontCursor];
		if ((Entry & KCompactLruFlagReferenced) != 0u)
		{
			++Stats.RefusedAllocations;
			++Stats.DeferredByHysteresis;
			return KPageAllocatorInvalidPage;
		}
		const std::uint32_t Page = Entry & KCompactLruIndexMask;
		LRUToPage[FrontCursor] = KCompactLruIndexNone;
		PageToLru[Page]        = KCompactLruIndexNone;
		++FrontCursor;
		++LivePages;
		++Stats.Allocations;
		++Stats.EvictedPages;
		Refresh();
		return Page;
	}

	/// Grows the physical page range. Allocation exceptions leave the old
	/// mapping intact. Page 0x7fffffff is reserved: its marked form is None.
	[[nodiscard]] std::uint32_t AllocateFresh()
	{
		if (PageCountTotal >= KCompactLruIndexMask)
		{
			++Stats.RefusedAllocations;
			return KPageAllocatorInvalidPage;
		}
		PageToLru.push_back(KCompactLruIndexNone);
		const auto Page = PageCountTotal++;
		++LivePages;
		++Stats.Allocations;
		++Stats.FreshAllocations;
		Refresh();
		return Page;
	}

	/// Returns a checked-out page, protected until the next CompactLRU.
	[[nodiscard]] bool Free(std::uint32_t Page)
	{
		if (Page >= PageToLru.size())
		{
			++Stats.InvalidPageRejections;
			return false;
		}
		if (PageToLru[Page] != KCompactLruIndexNone)
		{
			++Stats.DoubleFreeRejections;
			return false;
		}
		Append(Page);
		--LivePages;
		Refresh();
		return true;
	}

	/// Moves an evictable page to the tail and protects it during this update.
	void Touch(std::uint32_t Page)
	{
		if (Page >= PageToLru.size())
		{
			++Stats.InvalidPageRejections;
			return;
		}
		if (PageToLru[Page] != KCompactLruIndexNone) Append(Page);
		++Stats.Touches;
	}

	/// Ends this update. Only this explicit boundary clears the reference bits.
	std::uint32_t CompactLRU() noexcept { return Compact(true); }

	[[nodiscard]] const FPageAllocatorStats& GetStats() const noexcept { return Stats; }
	[[nodiscard]] std::uint32_t GetMaxObservedLength() const noexcept { return MaxObservedLength; }

	/// @brief O(N) audit: every entry maps back to itself, and no page owns two slots.
	[[nodiscard]] bool Validate() const noexcept
	{
		if (PageToLru.size() != PageCountTotal || FrontCursor > LRUToPage.size()) return false;
		std::uint32_t Live = 0;
		for (std::uint32_t Page = 0; Page < PageCountTotal; ++Page)
		{
			const auto Slot = PageToLru[Page];
			if (Slot == KCompactLruIndexNone) ++Live;
			else if (Slot < FrontCursor || Slot >= LRUToPage.size()
				|| (LRUToPage[Slot] & KCompactLruIndexMask) != Page) return false;
		}
		if (Live != LivePages) return false;
		for (std::size_t I = 0; I < LRUToPage.size(); ++I)
		{
			const auto Entry = LRUToPage[I];
			if (Entry == KCompactLruIndexNone) continue;
			const auto Page = Entry & KCompactLruIndexMask;
			if (Page >= PageToLru.size() || PageToLru[Page] != I) return false;
		}
		return true;
	}

private:
	void Refresh() noexcept
	{
		Stats.LivePages = LivePages;
		Stats.PoolPages = PageCountTotal;
		Stats.FreePages = PageCountTotal - LivePages;
		Stats.PeakLivePages = (std::max)(Stats.PeakLivePages, LivePages);
	}

	void Append(std::uint32_t Page)
	{
		// Reclaim holes without ending the update. Repeated touches cannot
		// grow the order vector beyond two entries per physical page.
		if (LRUToPage.size() >= 2ull * PageCountTotal) Compact(false);
		const auto Previous = PageToLru[Page];
		const auto Slot = static_cast<std::uint32_t>(LRUToPage.size());
		LRUToPage.push_back(Page | KCompactLruFlagReferenced);
		if (Previous != KCompactLruIndexNone) LRUToPage[Previous] = KCompactLruIndexNone;
		PageToLru[Page] = Slot;
		MaxObservedLength = (std::max)(MaxObservedLength, Slot + 1u);
	}

	std::uint32_t Compact(bool Release) noexcept
	{
		std::uint32_t Write = 0;
		for (const auto Entry : LRUToPage)
		{
			if (Entry == KCompactLruIndexNone) continue;
			const auto Page = Entry & KCompactLruIndexMask;
			LRUToPage[Write] = Release ? Page : Entry;
			PageToLru[Page] = Write++;
		}
		LRUToPage.resize(Write);
		++Stats.CompactPasses;
		FrontCursor = 0;
		return Write;
	}

	std::vector<std::uint32_t> LRUToPage;
	std::vector<std::uint32_t> PageToLru;
	std::uint32_t              PageCountTotal = 0;
	std::uint32_t              LivePages      = 0;
	std::uint32_t              FrontCursor    = 0;
	std::uint32_t              MaxObservedLength = 0;
	FPageAllocatorStats        Stats;
};

struct FResidencyRegulatorConfig
{
	/// @brief Below this visible residency the pool is UNDER-used and the bias is released (`0.90`).
	float LowerResidencyBound = 0.90f;
	/// @brief Above this visible residency the pool is OVER-subscribed and the bias is raised (`0.95`).
	float UpperResidencyBound = 0.95f;
	/// @brief Proportional gain per update (`0.2`, from the task plan's formula).
	float AdjustmentRate = 0.2f;
	/// @brief The bias ceiling (`4.0`), i.e. at most a 16x resolution reduction.
	float MaxMipBias = 4.0f;
	/// @brief Above this locked fraction the bias is forced to `0` (`0.65`): the pool is pinned, not busy,
	float LockedFractionLimit = 0.65f;
	/// @brief `false` (default) reproduces the task plan's `bias += rate * (residency - 0.95)` verbatim;
	bool bUseDeadband = false;
};

/// @brief Closed-loop residency regulator: visible residency in, `GlobalMipBias` out.
class FResidencyRegulator
{
public:
	FResidencyRegulator() = default;
	explicit FResidencyRegulator(const FResidencyRegulatorConfig& InConfig) noexcept : Config(InConfig)
	{
	}

	/// @brief Publishes one frame's measurements and advances the controller.
	void Update(float VisibleResidency, float LockedFraction) noexcept
	{
		const float Residency = std::isfinite(VisibleResidency)
			? (std::clamp)(VisibleResidency, 0.0f, 1.0f) : 0.0f;
		const float Locked = std::isfinite(LockedFraction) ? (std::clamp)(LockedFraction, 0.0f, 1.0f) : 0.0f;

		const float Previous = Bias;
		if (Config.bUseDeadband && Bias > 0.0f && Residency < Config.LowerResidencyBound)
		{
			Bias -= Config.AdjustmentRate * (Config.LowerResidencyBound - Residency);
		}
		else
		{
			Bias += Config.AdjustmentRate * (Residency - Config.UpperResidencyBound);
		}
		Bias = (std::clamp)(Bias, 0.0f, (std::max)(0.0f, Config.MaxMipBias));
		if (Locked > Config.LockedFractionLimit)
		{
			Bias = 0.0f;
			++LockedResetFrames;
		}

		LastDelta     = Bias - Previous;
		LastResidency = Residency;
		LastLocked    = Locked;
		++Updates;
		SumAbsDelta += std::fabs(LastDelta);
		MaxAbsDelta  = (std::max)(MaxAbsDelta, std::fabs(LastDelta));
		if (HasPrevious && (LastDelta > 0.0f) != (PreviousDelta > 0.0f) && LastDelta != 0.0f
			&& PreviousDelta != 0.0f)
		{
			++DirectionFlips;
		}
		PreviousDelta = LastDelta;
		HasPrevious   = true;
		if (Residency + 0.01f >= Config.UpperResidencyBound)
		{
			++ConvergedFrames;
		}
	}

	void Reset() noexcept
	{
		Bias          = 0.0f;
		LastDelta     = 0.0f;
		PreviousDelta = 0.0f;
		LastResidency = 0.0f;
		LastLocked    = 0.0f;
		Updates       = 0;
		SumAbsDelta   = 0.0;
		MaxAbsDelta   = 0.0f;
		ConvergedFrames = 0;
		LockedResetFrames = 0;
		DirectionFlips = 0;
		HasPrevious   = false;
	}

	/// @brief The bias the consumer adds to its requested mip level (higher = coarser = less pressure).
	[[nodiscard]] float GetGlobalMipBias() const noexcept { return Bias; }

	/// @brief `2^bias`: the factor a consumer multiplies its LOD ERROR threshold by.
	[[nodiscard]] float GetLodErrorScale() const noexcept { return std::exp2(Bias); }

	/// @brief Multiplier a consumer applies to its requested RESOLUTION (`2^-bias`, in `(0, 1]`).
	[[nodiscard]] float GetResolutionScale() const noexcept { return std::exp2(-Bias); }

	[[nodiscard]] float GetLastDelta() const noexcept { return LastDelta; }
	[[nodiscard]] float GetLastResidency() const noexcept { return LastResidency; }
	[[nodiscard]] float GetLastLockedFraction() const noexcept { return LastLocked; }
	[[nodiscard]] std::uint64_t GetUpdateCount() const noexcept { return Updates; }
	[[nodiscard]] std::uint64_t GetConvergedFrameCount() const noexcept { return ConvergedFrames; }
	[[nodiscard]] std::uint64_t GetLockedResetFrameCount() const noexcept { return LockedResetFrames; }
	[[nodiscard]] std::uint64_t GetDirectionFlipCount() const noexcept { return DirectionFlips; }
	[[nodiscard]] double GetAverageAbsDelta() const noexcept
	{
		return (Updates > 0u) ? (SumAbsDelta / static_cast<double>(Updates)) : 0.0;
	}
	[[nodiscard]] float GetMaxAbsDelta() const noexcept { return MaxAbsDelta; }
	[[nodiscard]] const FResidencyRegulatorConfig& GetConfig() const noexcept { return Config; }
	void SetConfig(const FResidencyRegulatorConfig& InConfig) noexcept { Config = InConfig; }

	/// @brief Whether the controller is within `Tolerance` of its setpoint (the convergence assertion).
	[[nodiscard]] bool IsConverged(float Tolerance = 0.01f) const noexcept
	{
		return std::fabs(LastResidency - Config.UpperResidencyBound) <= (std::max)(Tolerance, 0.0f);
	}

private:
	FResidencyRegulatorConfig Config;
	float                     Bias              = 0.0f;
	float                     LastDelta         = 0.0f;
	float                     PreviousDelta     = 0.0f;
	float                     LastResidency     = 0.0f;
	float                     LastLocked        = 0.0f;
	float                     MaxAbsDelta       = 0.0f;
	double                    SumAbsDelta       = 0.0;
	std::uint64_t             Updates           = 0;
	std::uint64_t             ConvergedFrames   = 0;
	std::uint64_t             LockedResetFrames = 0;
	std::uint64_t             DirectionFlips    = 0;
	bool                      HasPrevious       = false;
};

/// @brief Connects a page pool to the regulator: one call per frame, one source of truth.
struct FResidencyLoopSample
{
	float         VisibleResidency = 0.0f;
	float         LockedFraction   = 0.0f;
	float         MipBias          = 0.0f;
	float         ResolutionScale  = 1.0f;
	std::uint32_t VisiblePages     = 0;
	std::uint32_t LockedPages      = 0;
	std::uint32_t LivePages        = 0;
	std::uint32_t PoolPages        = 0;
};

static_assert(std::is_trivially_copyable_v<FResidencyLoopSample>,
	"a loop sample is published as bytes (CSV / telemetry)");

/// @brief Samples the pool, updates the regulator, and returns everything a consumer needs this frame.
[[nodiscard]] inline FResidencyLoopSample UpdateResidencyLoop(FBinaryHeapPageAllocator& Allocator,
	FResidencyRegulator& Regulator, std::uint64_t Frame)
{
	FResidencyLoopSample Sample;
	Sample.PoolPages        = Allocator.GetPageCount();
	Sample.VisiblePages     = Allocator.GetVisiblePageCount(Frame);
	Sample.LockedPages      = Allocator.GetLockedPageCount();
	Sample.LivePages        = Allocator.GetLivePageCount();
	Sample.VisibleResidency = (Sample.PoolPages != 0u)
		? (static_cast<float>(Sample.VisiblePages) / static_cast<float>(Sample.PoolPages)) : 0.0f;
	Sample.LockedFraction   = Allocator.GetLockedFraction();
	Regulator.Update(Sample.VisibleResidency, Sample.LockedFraction);
	Sample.MipBias         = Regulator.GetGlobalMipBias();
	Sample.ResolutionScale = Regulator.GetResolutionScale();
	return Sample;
}

} // namespace Maho::Streaming
