// Adapted from Maho2 StreamingCore (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <ranges>
#include <span>
#include <type_traits>
#include <vector>

namespace Maho::Streaming
{

/// @brief How many of the 32 resource-id bits the request KIND occupies (`2` -> 4 categories).
inline constexpr std::uint32_t KStreamingRequestCategoryBits = 2u;

/// @brief Number of request categories (`4`): VT page / NanoMesh page / SDF brick / surface-cache card.
inline constexpr std::uint32_t KStreamingRequestCategoryCount = 1u << KStreamingRequestCategoryBits;

/// @brief Bit 30 of word 0 selects the category (`Category << 30`).
inline constexpr std::uint32_t KStreamingRequestCategoryShift = 32u - KStreamingRequestCategoryBits;

/// @brief Bits `[0 .. 29]` of word 0: the resource id (`2^30 - 1` is the largest legal id).
inline constexpr std::uint32_t KStreamingResourceIdMask = (1u << KStreamingRequestCategoryShift) - 1u;

/// @brief Bits of word 1 that hold `NumPages` (`12` -> up to 4095 pages per request).
inline constexpr std::uint32_t KStreamingNumPagesBits = 12u;

/// @brief The largest number of contiguous pages one request may cover (`4095`).
inline constexpr std::uint32_t KStreamingMaxPagesPerRequest = (1u << KStreamingNumPagesBits) - 1u;

/// @brief Bits `[0 .. 11]` of word 1: the page count.
inline constexpr std::uint32_t KStreamingNumPagesMask = KStreamingMaxPagesPerRequest;

/// @brief Bits `[12 .. 31]` of word 1: the first page index (`2^20 - 1`).
inline constexpr std::uint32_t KStreamingPageStartShift = KStreamingNumPagesBits;

/// @brief The largest first-page index a request may name (`1 048 575`).
inline constexpr std::uint32_t KStreamingMaxPageStart = (1u << (32u - KStreamingNumPagesBits)) - 1u;

/// @brief The quantizer's floor (`1`): `0` is reserved as "empty" by the GPU hash table.
inline constexpr std::uint32_t KStreamingMinPriority = 1u;

/// @brief The quantizer's ceiling (`0xFFFFFFE0`): the top 32 values are reserved for parent promotion.
inline constexpr std::uint32_t KStreamingMaxPriorityBeforeParents = 0xFFFFFFE0u;

/// @brief How many priority values the parent closure may consume (`32`).
inline constexpr std::uint32_t KStreamingReservedParentPrioritySlots =
	std::numeric_limits<std::uint32_t>::max() - KStreamingMaxPriorityBeforeParents + 1u;

/// @brief The compile-time proof that a parent bump can never leave the priority word.
static_assert(KStreamingMaxPriorityBeforeParents + (KStreamingReservedParentPrioritySlots - 1u)
		== std::numeric_limits<std::uint32_t>::max(),
	"the reserved top slots must be exactly the headroom above the quantizer ceiling");
static_assert(KStreamingReservedParentPrioritySlots == 32u,
	"UE 5.6 reserves 32 priority values for the parent closure (+1 .. +31)");

/// @brief The ONE streaming request record (16 B, `std430`-friendly, trivially copyable).
struct alignas(16) FStreamingRequestGpu
{
	std::uint32_t ResourceId_Category  = 0;
	std::uint32_t PageStart_NumPages   = 0;
	std::uint32_t QuantizedPriority    = KStreamingMinPriority;
	std::uint32_t Reserved             = 0;

	/// @brief The request category (`0 .. 3`).
	[[nodiscard]] constexpr std::uint32_t GetCategory() const noexcept
	{
		return (ResourceId_Category >> KStreamingRequestCategoryShift) & (KStreamingRequestCategoryCount - 1u);
	}

	/// @brief The resource id the request addresses (page tables are per resource).
	[[nodiscard]] constexpr std::uint32_t GetResourceId() const noexcept
	{
		return ResourceId_Category & KStreamingResourceIdMask;
	}

	/// @brief The first page index of the range.
	[[nodiscard]] constexpr std::uint32_t GetPageStart() const noexcept
	{
		return (PageStart_NumPages >> KStreamingPageStartShift) & KStreamingMaxPageStart;
	}

	/// @brief How many contiguous pages the request covers (`>= 1` for a legal request).
	[[nodiscard]] constexpr std::uint32_t GetNumPages() const noexcept
	{
		return PageStart_NumPages & KStreamingNumPagesMask;
	}

	/// @brief `(ResourceId, PageStart)`, the tie-break pair of the 6-dimension sort key.
	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return GetNumPages() != 0u && GetPageStart() <= KStreamingMaxPageStart;
	}
};

static_assert(std::is_trivially_copyable_v<FStreamingRequestGpu>,
	"a streaming request crosses the CPU <-> GPU boundary as raw bytes");
static_assert(alignof(FStreamingRequestGpu) == 16,
	"the request must start on a vec4 boundary for the compaction kernel's 4-word stride");
static_assert(sizeof(FStreamingRequestGpu) == 16,
	"the request is exactly one vec4 (3 protocol words + 1 pad) -- a 12 B stride would break the shift");
static_assert(offsetof(FStreamingRequestGpu, ResourceId_Category) == 0, "ABI: word 0 is the id + category");
static_assert(offsetof(FStreamingRequestGpu, PageStart_NumPages) == 4, "ABI: word 1 is the page range");
static_assert(offsetof(FStreamingRequestGpu, QuantizedPriority) == 8, "ABI: word 2 is the priority");

/// @brief Packs the protocol words of a request (the ONLY place the bit fields are written).
[[nodiscard]] constexpr FStreamingRequestGpu MakeStreamingRequest(std::uint32_t Category,
	std::uint32_t ResourceId, std::uint32_t PageStart, std::uint32_t NumPages,
	std::uint32_t QuantizedPriority) noexcept
{
	if (Category >= KStreamingRequestCategoryCount || ResourceId > KStreamingResourceIdMask
		|| PageStart > KStreamingMaxPageStart || !NumPages || NumPages > KStreamingMaxPagesPerRequest)
		return {};
	FStreamingRequestGpu Request;
	Request.ResourceId_Category =
		((Category & (KStreamingRequestCategoryCount - 1u)) << KStreamingRequestCategoryShift)
		| (ResourceId & KStreamingResourceIdMask);
	Request.PageStart_NumPages = ((PageStart & KStreamingMaxPageStart) << KStreamingPageStartShift)
		| (NumPages & KStreamingNumPagesMask);
	Request.QuantizedPriority = QuantizedPriority;
	return Request;
}

/// @brief `floatBitsToUint(Priority) >> 2`, with the negative / NaN guard the GLSL form spells
[[nodiscard]] constexpr std::uint32_t StreamingPriorityBits(float Priority) noexcept
{
	const float Sanitized = (Priority > 0.0f) ? Priority : 0.0f;
	return std::bit_cast<std::uint32_t>(Sanitized) >> 2;
}

/// @brief Quantizes a float priority into the frozen 32-bit request priority word.
[[nodiscard]] constexpr std::uint32_t QuantizeStreamingPriority(std::uint32_t Category,
	float Priority) noexcept
{
	const std::uint32_t Combined =
		((Category & (KStreamingRequestCategoryCount - 1u)) << KStreamingRequestCategoryShift)
		| StreamingPriorityBits(Priority);
	return (std::clamp)(Combined, KStreamingMinPriority, KStreamingMaxPriorityBeforeParents);
}

/// @brief True when `Priority + Bump` still fits the priority word without touching the category bits.
[[nodiscard]] constexpr bool IsStreamingPriorityPromotable(std::uint32_t Priority,
	std::uint32_t Bump = 1u) noexcept
{
	return Priority <= KStreamingMaxPriorityBeforeParents && Bump <= KStreamingReservedParentPrioritySlots
		&& Priority <= std::numeric_limits<std::uint32_t>::max() - Bump;
}

/// @brief The parent-closure priority of `Priority`: `+1`, saturated at the reserved ceiling.
[[nodiscard]] constexpr std::uint32_t PromoteStreamingPriority(std::uint32_t Priority,
	std::uint32_t Bump = 1u) noexcept
{
	const std::uint64_t Sum = static_cast<std::uint64_t>(Priority) + static_cast<std::uint64_t>(Bump);
	return (Sum > KStreamingMaxPriorityBeforeParents) ? KStreamingMaxPriorityBeforeParents
													: static_cast<std::uint32_t>(Sum);
}

/// @brief Bit layout of the packed key (highest bit = most important).
inline constexpr std::uint32_t KStreamingSortKeyLockedBit    = 63u;
inline constexpr std::uint32_t KStreamingSortKeyStreamingBit = 62u;
inline constexpr std::uint32_t KStreamingSortKeyProducerShift = 59u;
inline constexpr std::uint32_t KStreamingSortKeyProducerBits  = 3u;
inline constexpr std::uint32_t KStreamingSortKeyProducerMax   = 7u;
inline constexpr std::uint32_t KStreamingSortKeyInvalidateBit = 58u;
inline constexpr std::uint32_t KStreamingSortKeyPagePriorityBits = 58u;

/// @brief The `PagePriority` field mask (`2^58 - 1`).
inline constexpr std::uint64_t KStreamingSortKeyPagePriorityMask =
	(std::uint64_t{ 1 } << KStreamingSortKeyPagePriorityBits) - 1u;

/// @brief The inputs of the key (one dimension per field, all clamped, none implicit).
struct FStreamingSortKeyInput
{
	bool          bLocked          = false;
	bool          bStreaming       = false;
	std::uint32_t ProducerPriority = 0; ///< `0 .. 7` (UE's `EVTProducerPriority`)
	bool          bInvalidate      = false;
	std::uint32_t HitCount         = 1;
	std::uint32_t MipLevel         = 0;
	std::uint32_t ResourceId       = 0; ///< NOT packed: the deterministic tie-break below
	std::uint32_t PageIndex        = 0; ///< NOT packed: the deterministic tie-break below
};

/// @brief `PagePriority = HitCount * (1 + MipLevel)`, saturated to the 58-bit field.
[[nodiscard]] constexpr std::uint64_t ComputeStreamingPagePriority(std::uint32_t HitCount,
	std::uint32_t MipLevel) noexcept
{
	const std::uint64_t Product = static_cast<std::uint64_t>(HitCount)
		* (static_cast<std::uint64_t>(MipLevel) + 1u);
	return (Product > KStreamingSortKeyPagePriorityMask) ? KStreamingSortKeyPagePriorityMask : Product;
}

/// @brief Packs the 6-dimension key: `Locked > Streaming > Producer > Invalidate > PagePriority`.
[[nodiscard]] constexpr std::uint64_t PackStreamingSortKey(const FStreamingSortKeyInput& In) noexcept
{
	std::uint64_t Key = 0;
	if (In.bLocked)
	{
		Key |= (std::uint64_t{ 1 } << KStreamingSortKeyLockedBit);
	}
	if (In.bStreaming)
	{
		Key |= (std::uint64_t{ 1 } << KStreamingSortKeyStreamingBit);
	}
	const std::uint64_t Producer = static_cast<std::uint64_t>((std::min)(In.ProducerPriority,
		KStreamingSortKeyProducerMax));
	Key |= (Producer << KStreamingSortKeyProducerShift);
	if (In.bInvalidate)
	{
		Key |= (std::uint64_t{ 1 } << KStreamingSortKeyInvalidateBit);
	}
	Key |= ComputeStreamingPagePriority(In.HitCount, In.MipLevel) & KStreamingSortKeyPagePriorityMask;
	return Key;
}

/// @brief A packed key plus its identity, so the ordering is TOTAL (never depends on insertion order).
struct FStreamingSortKey
{
	std::uint64_t Packed     = 0;
	std::uint32_t ResourceId = 0;
	std::uint32_t PageIndex  = 0;
};

static_assert(std::is_trivially_copyable_v<FStreamingSortKey> && sizeof(FStreamingSortKey) == 16,
	"a sort key is a plain 16 B value: it is stored in arrays and compared on a hot path");

/// @brief Builds the full key (packed priority + identity tie-break).
[[nodiscard]] constexpr FStreamingSortKey MakeStreamingSortKey(const FStreamingSortKeyInput& In) noexcept
{
	FStreamingSortKey Key;
	Key.Packed     = PackStreamingSortKey(In);
	Key.ResourceId = In.ResourceId;
	Key.PageIndex  = In.PageIndex;
	return Key;
}

/// @brief `true` when `Lhs` must be PROCESSED BEFORE `Rhs`.
[[nodiscard]] constexpr bool IsStreamingSortKeyBefore(const FStreamingSortKey& Lhs,
	const FStreamingSortKey& Rhs) noexcept
{
	if (Lhs.Packed != Rhs.Packed)
	{
		return Lhs.Packed > Rhs.Packed;
	}
	if (Lhs.ResourceId != Rhs.ResourceId)
	{
		return Lhs.ResourceId < Rhs.ResourceId;
	}
	return Lhs.PageIndex < Rhs.PageIndex;
}

/// @brief `std::sort` comparator form of `IsStreamingSortKeyBefore`.
struct FStreamingSortKeyLess
{
	[[nodiscard]] constexpr bool operator()(const FStreamingSortKey& Lhs,
		const FStreamingSortKey& Rhs) const noexcept
	{
		return IsStreamingSortKeyBefore(Lhs, Rhs);
	}
};

/// The priority product cannot recover the original hit count or mip.
/// Expose only the five dimensions actually encoded in the ordering key.
struct FStreamingPriorityFields
{
	bool bLocked = false, bStreaming = false, bInvalidate = false;
	std::uint32_t ProducerPriority = 0;
	std::uint64_t PagePriority = 0;
};

[[nodiscard]] constexpr FStreamingPriorityFields UnpackStreamingSortKey(std::uint64_t Packed) noexcept
{
	FStreamingPriorityFields Out;
	Out.bLocked    = (Packed >> KStreamingSortKeyLockedBit) != 0u;
	Out.bStreaming = ((Packed >> KStreamingSortKeyStreamingBit) & 1u) != 0u;
	Out.ProducerPriority = static_cast<std::uint32_t>(
		(Packed >> KStreamingSortKeyProducerShift) & KStreamingSortKeyProducerMax);
	Out.bInvalidate = ((Packed >> KStreamingSortKeyInvalidateBit) & 1u) != 0u;
	Out.PagePriority = Packed & KStreamingSortKeyPagePriorityMask;
	return Out;
}

[[nodiscard]] constexpr std::uint32_t MurmurMix32(std::uint32_t Hash) noexcept
{
	Hash ^= Hash >> 16;
	Hash *= 0x85ebca6bu;
	Hash ^= Hash >> 13;
	Hash *= 0xc2b2ae35u;
	Hash ^= Hash >> 16;
	return Hash;
}

[[nodiscard]] constexpr std::uint32_t MurmurAdd32(std::uint32_t Hash, std::uint32_t Element) noexcept
{
	Element *= 0xcc9e2d51u;
	Element = (Element << 15) | (Element >> (32u - 15u));
	Element *= 0x1b873593u;
	Hash ^= Element;
	Hash = (Hash << 13) | (Hash >> (32u - 13u));
	Hash = Hash * 5u + 0xe6546b64u;
	return Hash;
}

/// @brief The GPU feedback key of one request: `MurmurAdd(MurmurMix(RidCategory), PageStart_NumPages)`.
[[nodiscard]] constexpr std::uint32_t StreamingFeedbackHashKey(std::uint32_t ResourceId_Category,
	std::uint32_t PageStart_NumPages) noexcept
{
	return MurmurAdd32(MurmurMix32(ResourceId_Category), PageStart_NumPages) | 1u;
}

inline constexpr std::uint16_t KUniquePageEmptySlot = 0xFFFFu;

/// @brief Sentinel returned where a page index is not present (`0xFFFFFFFF`).
inline constexpr std::uint32_t KUniquePageInvalid = 0xFFFFFFFFu;

/// @brief A fixed-capacity, zero-heap-allocation dedupe table for page requests.
template <std::uint32_t MaxPages = 8192u, std::uint32_t HashSize = 16384u>
class TUniquePageList
{
public:
	static_assert(HashSize > 0u, "the hash table needs at least one bucket");
	static_assert((HashSize & (HashSize - 1u)) == 0u, "HashSize must be a power of two (mask, not modulo)");
	static_assert(MaxPages > 0u && MaxPages <= HashSize,
		"a load factor above 1.0 makes the open-addressing probe unable to terminate");
	static_assert(MaxPages < static_cast<std::uint32_t>(KUniquePageEmptySlot),
		"the hash table stores uint16 indices, so MaxPages must stay below the empty sentinel");

	/// @brief One deduped page.
	struct FEntry
	{
		std::uint32_t Page        = KUniquePageInvalid;
		std::uint32_t HitCount    = 0;
		std::uint32_t MaxPriority = 0;
		std::uint32_t bFromParent = 0;
	};

	/// Concurrent producers use only the two thread-safe insertions. Join
	/// producers before reading, sorting, resetting or destroying the list.
	TUniquePageList() noexcept { Reset(); }

	/// @brief Clears every bucket and entry (the per-frame reset).
	void Reset() noexcept
	{
		for (std::uint16_t& Slot : HashIndices)
		{
			Slot = KUniquePageEmptySlot;
		}
		NumPages       = 0;
		MaxCollisions  = 0;
		OverflowCount  = 0;
		DuplicateHits  = 0;
		ParentPromotions = 0;
	}

	/// @brief Adds one hit of `Page` with `Priority`; `false` (and `OverflowCount++`) when full.
	[[nodiscard]] bool Add(std::uint32_t Page, std::uint32_t Priority, std::uint32_t Count = 1u) noexcept
	{
		return AddCore(Page, Priority, Count, false);
	}

	/// @brief Adds `Page` and automatically promotes its PARENT to `Priority + 1`.
	[[nodiscard]] bool AddWithParentClosure(std::uint32_t Page, std::uint32_t Priority,
		std::uint32_t ParentPage, std::uint32_t Count = 1u) noexcept
	{
		if (Page == KUniquePageInvalid) return false;
		if (ParentPage == KUniquePageInvalid || ParentPage == Page)
			return AddCore(Page, Priority, Count, false);
		// A failed closure must leave both the child and parent untouched,
		// including all hit counts. Only probe when the budget is tight.
		if (MaxPages - NumPages < 2)
		{
			std::uint32_t Index = 0;
			const unsigned Child = !FindCore(Page, Index);
			const unsigned Needed = Child + unsigned(!FindCore(ParentPage, Index));
			if (Needed > MaxPages - NumPages)
			{
				++OverflowCount;
				return false;
			}
		}
		return AddCore(Page, Priority, Count, false)
			&& AddCore(ParentPage, PromoteStreamingPriority(Priority), 1u, true);
	}

	/// @brief `Add` under an internal mutex (the multi-producer path).
	[[nodiscard]] bool AddThreadSafe(std::uint32_t Page, std::uint32_t Priority,
		std::uint32_t Count = 1u)
	{
		const std::lock_guard<std::mutex> Lock(Mutex);
		return AddCore(Page, Priority, Count, false);
	}

	/// @brief `AddWithParentClosure` under an internal mutex.
	[[nodiscard]] bool AddWithParentClosureThreadSafe(std::uint32_t Page, std::uint32_t Priority,
		std::uint32_t ParentPage, std::uint32_t Count = 1u)
	{
		const std::lock_guard<std::mutex> Lock(Mutex);
		return AddWithParentClosure(Page, Priority, ParentPage, Count);
	}

	[[nodiscard]] std::uint32_t GetNumPages() const noexcept { return NumPages; }
	[[nodiscard]] std::uint32_t GetMaxCollisions() const noexcept { return MaxCollisions; }
	[[nodiscard]] std::uint32_t GetOverflowCount() const noexcept { return OverflowCount; }
	[[nodiscard]] std::uint32_t GetDuplicateHits() const noexcept { return DuplicateHits; }
	[[nodiscard]] std::uint32_t GetParentPromotions() const noexcept { return ParentPromotions; }
	[[nodiscard]] constexpr std::uint32_t GetMaxPages() const noexcept { return MaxPages; }
	[[nodiscard]] constexpr std::uint32_t GetHashSize() const noexcept { return HashSize; }

	[[nodiscard]] const FEntry* GetEntries() const noexcept { return Entries.data(); }

	/// @brief Looks a page up (`nullptr` when it is not in the list).
	[[nodiscard]] const FEntry* Find(std::uint32_t Page) const noexcept
	{
		std::uint32_t Index = 0;
		return FindCore(Page, Index) ? &Entries[Index] : nullptr;
	}

	/// @brief Total hits across every entry (the "did we lose a request?" oracle).
	[[nodiscard]] std::uint64_t GetTotalHits() const noexcept
	{
		std::uint64_t Total = 0;
		for (std::uint32_t Index = 0; Index < NumPages; ++Index)
		{
			Total += Entries[Index].HitCount;
		}
		return Total;
	}

	/// A short destination receives the strongest requests across the
	/// entire list. The output span itself holds the selection heap.
	[[nodiscard]] std::size_t BuildSortedOrder(std::span<std::uint32_t> OutOrder) const
	{
		if (OutOrder.empty()) return 0;
		const auto Before = [this](std::uint32_t Lhs, std::uint32_t Rhs) noexcept
		{
			const auto& A = Entries[Lhs];
			const auto& B = Entries[Rhs];
			if (A.MaxPriority != B.MaxPriority) return A.MaxPriority > B.MaxPriority;
			return A.Page < B.Page;
		};
		std::ranges::partial_sort_copy(std::views::iota(0u, NumPages), OutOrder, Before);
		return (std::min)(std::size_t{NumPages}, OutOrder.size());
	}

private:
	[[nodiscard]] bool AddCore(std::uint32_t Page, std::uint32_t Priority, std::uint32_t Count,
		bool bFromParent) noexcept
	{
		if (Page == KUniquePageInvalid) return false;
		std::uint32_t HashIndex = MurmurMix32(Page) & (HashSize - 1u);
		std::uint32_t Collisions = 0;
		while (true)
		{
			const std::uint32_t Slot = HashIndices[HashIndex];
			if (Slot == KUniquePageEmptySlot)
			{
				if (NumPages >= MaxPages)
				{
					++OverflowCount;
					return false;
				}
				HashIndices[HashIndex] = static_cast<std::uint16_t>(NumPages);
				FEntry& Entry       = Entries[NumPages];
				Entry.Page          = Page;
				Entry.HitCount      = Count;
				Entry.MaxPriority   = Priority;
				Entry.bFromParent   = bFromParent ? 1u : 0u;
				++NumPages;
				if (bFromParent)
				{
					++ParentPromotions;
				}
				MaxCollisions = (std::max)(MaxCollisions, Collisions);
				return true;
			}

			FEntry& Entry = Entries[Slot];
			if (Entry.Page == Page)
			{
				const std::uint64_t Sum = static_cast<std::uint64_t>(Entry.HitCount) + Count;
				Entry.HitCount = (Sum > 0xFFFFFFFFu) ? 0xFFFFFFFFu : static_cast<std::uint32_t>(Sum);
				Entry.MaxPriority = (std::max)(Entry.MaxPriority, Priority);
				if (bFromParent)
				{
					++ParentPromotions;
				}
				++DuplicateHits;
				MaxCollisions = (std::max)(MaxCollisions, Collisions);
				return true;
			}

			HashIndex = (HashIndex + 1u) & (HashSize - 1u);
			++Collisions;
			if (Collisions >= HashSize)
			{
				++OverflowCount;
				return false;
			}
		}
	}

	[[nodiscard]] bool FindCore(std::uint32_t Page, std::uint32_t& OutIndex) const noexcept
	{
		std::uint32_t HashIndex = MurmurMix32(Page) & (HashSize - 1u);
		for (std::uint32_t Step = 0; Step < HashSize; ++Step)
		{
			const std::uint32_t Slot = HashIndices[HashIndex];
			if (Slot == KUniquePageEmptySlot)
			{
				return false;
			}
			if (Entries[Slot].Page == Page)
			{
				OutIndex = Slot;
				return true;
			}
			HashIndex = (HashIndex + 1u) & (HashSize - 1u);
		}
		return false;
	}

	std::array<std::uint16_t, HashSize> HashIndices{};
	std::array<FEntry, MaxPages>        Entries{};
	std::uint32_t                       NumPages         = 0;
	std::uint32_t                       MaxCollisions    = 0;
	std::uint32_t                       OverflowCount    = 0;
	std::uint32_t                       DuplicateHits    = 0;
	std::uint32_t                       ParentPromotions = 0;
	mutable std::mutex                  Mutex;
};
} // namespace Maho::Streaming
