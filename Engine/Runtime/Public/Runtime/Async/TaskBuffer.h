// Adapted from InputWindy/Maho2 (73e19235), Engine/Core/Public/Core/Task/TaskBuffer.h.
// Copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Mode 1 (Static Signature Tasks): zero-macro compile-time signature extraction,
///        reusable frame-free `FTaskBuffer`, and linear byte-arena `FTaskSupplies` (steady-state
///        ZERO heap allocations per frame).
///
/// Write an ordinary free/static function whose parameters carry `TRead<T, Tag>` / `TWrite<T, Tag>`:
///
///   void SimulateBody(TWrite<FBody> Body, float Dt);
///
/// Record structure ONCE into `FTaskBuffer` (`Buffer.Record<&SimulateBody>(N)`), and submit every
/// frame with `Supplies.Add<&SimulateBody>(std::span{ World.Bodies }, Dt)`.
#pragma once

#include <Core/Diagnostics/Assertion.h>
#include <Runtime/Async/TypeToken.h>
#include <Runtime/Async/Access.h>
#include <Runtime/Async/AccessLedger.h>
#include <Runtime/Async/TaskGraph.h>
#include <Runtime/Async/TaskHandle.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho
{

namespace Detail
{

template <typename TFuncPtr>
struct TFreeFuncTraits;

template <typename... TParams>
struct TFreeFuncTraits<void (*)(TParams...)>
{
	using FArgsTuple = std::tuple<std::remove_cvref_t<TParams>...>;
	static constexpr std::size_t Arity = sizeof...(TParams);
};

template <auto Func>
struct TFunctionIdentityTag {};

template <typename T>
struct TIsSpan : std::false_type {};

template <typename U, std::size_t Extent>
struct TIsSpan<std::span<U, Extent>> : std::true_type
{
	using FElement = U;
};

template <typename T>
inline constexpr bool TIsSpan_v = TIsSpan<std::remove_cvref_t<T>>::value;

template <typename TTargetParam, typename TSupplied>
[[nodiscard]] decltype(auto) BindSupplyArg(const TSupplied& Supplied, std::size_t Index) noexcept
{
	if constexpr (TIsSpan_v<TSupplied>)
	{
		auto& Element = Supplied[Index];
		if constexpr (TIsAccessHandle_v<TTargetParam>)
		{
			if constexpr (TTargetParam::Mode == EAccessMode::Write)
			{
				static_assert(!std::is_const_v<std::remove_reference_t<decltype(Element)>>,
					"Cannot supply a const std::span to a TWrite task parameter");
			}
			return TTargetParam(Element);
		}
		else
		{
			return Element;
		}
	}
	else
	{
		if constexpr (TIsAccessHandle_v<TTargetParam>)
		{
			// The arena can be cleared or relocated as soon as submission
			// returns. Never bind an access handle to the arena's own copy.
			if constexpr (TIsAccessHandle_v<TSupplied>)
			{
				static_assert(std::is_same_v<typename TSupplied::FValue, typename TTargetParam::FValue>,
					"Supply an access handle to the declared value type");
				return TTargetParam(Supplied);
			}
			else
			{
				static_assert(std::is_pointer_v<TSupplied> &&
					std::is_convertible_v<TSupplied, const typename TTargetParam::FValue*>,
					"Use Read(value), Write(value), a pointer or a span for an access parameter");
				return TTargetParam(Supplied);
			}
		}
		else
		{
			return Supplied;
		}
	}
}

template <typename... TSupplied>
[[nodiscard]] std::size_t ResolveBatchCapacity(const TSupplied&... Args)
{
	std::size_t Capacity = 1;
	bool bHasSpan = false;
	[[maybe_unused]] const auto Check = [&](const auto& Arg)
	{
		using FArg = std::remove_cvref_t<decltype(Arg)>;
		if constexpr (TIsSpan_v<FArg>)
		{
			if (!bHasSpan)
			{
				Capacity = Arg.size();
				bHasSpan = true;
			}
			else if (Arg.size() != Capacity)
			{
				throw std::invalid_argument("FTaskSupplies::Add: mismatched span lengths");
			}
		}
	};
	(Check(Args), ...);
	return Capacity;
}

} // namespace Detail

/// @brief Compile-time identity wrapper for a free/static task function `Func`. Zero macros.
template <auto Func>
struct TStaticTask
{
	using FTraits    = Detail::TFreeFuncTraits<decltype(Func)>;
	using FArgsTuple = typename FTraits::FArgsTuple;

	[[nodiscard]] static const void* TypeId() noexcept
	{
		return TypeToken<Detail::TFunctionIdentityTag<Func>>();
	}

	[[nodiscard]] static std::string_view DebugLabel() noexcept
	{
		return TypeSpelling<Detail::TFunctionIdentityTag<Func>>();
	}
};

/// @brief Erased supply descriptor stored in `FTaskSupplies` and backed by its linear byte arena.
struct FErasedSupply
{
	using FSubmitFn = FTaskHandle (*)(const void* PayloadPtr, std::size_t Index, std::uint64_t Frame,
		FMemoryAccessLedger& Ledger, FTaskGraph& Graph, std::vector<FTaskHandle>& ScratchPreds);
	using FDestroyFn = void (*)(void* PayloadPtr) noexcept;
	using FMoveFn = void (*)(void* To, void* From) noexcept;

	const void* TypeId        = nullptr;
	std::size_t Capacity      = 0;
	std::size_t Used          = 0;
	std::size_t ArenaOffset   = 0;
	FSubmitFn   SubmitOne     = nullptr;
	FDestroyFn  DestroyPayload = nullptr;
	FMoveFn     MovePayload    = nullptr;
};

/// @brief Caller-owned supply list with an inline linear byte arena.
///        After warmup, `Clear()` + `Add()` + `Submit()` performs ZERO heap allocations per frame.
class FTaskSupplies
{
public:
	FTaskSupplies() = default;

	~FTaskSupplies()
	{
		Clear();
	}

	FTaskSupplies(const FTaskSupplies&) = delete;
	FTaskSupplies& operator=(const FTaskSupplies&) = delete;

	/// @brief Binds one node (or N parallel-for nodes when any argument is a `std::span<T>`) for `Func`.
	template <auto Func, typename... TSupplied>
	void Add(TSupplied... Args)
	{
		using FTask      = TStaticTask<Func>;
		using FArgsTuple = typename FTask::FArgsTuple;
		static_assert(sizeof...(TSupplied) == std::tuple_size_v<FArgsTuple>,
			"FTaskSupplies::Add: argument count does not match task function signature");
		static_assert((std::is_trivially_copyable_v<TSupplied> && ...),
			"FTaskSupplies::Add: supplied arguments must be trivially copyable (TRead, TWrite, std::span, pointers, PODs)");

		struct FPayload
		{
			std::tuple<TSupplied...> Args;
		};

		const std::size_t Capacity = Detail::ResolveBatchCapacity(Args...);
		const std::size_t Offset   = AllocateInArena<FPayload>(std::tuple<TSupplied...>(std::move(Args)...));

		FErasedSupply Entry;
		Entry.TypeId         = FTask::TypeId();
		Entry.Capacity       = Capacity;
		Entry.Used           = 0;
		Entry.ArenaOffset    = Offset;
		Entry.SubmitOne      = [](const void* Raw, std::size_t Index, std::uint64_t Frame,
			FMemoryAccessLedger& Ledger, FTaskGraph& Graph, std::vector<FTaskHandle>& ScratchPreds) -> FTaskHandle
		{
			const auto& Payload = *static_cast<const FPayload*>(Raw);
			return SubmitImpl<Func>(Payload.Args, Index, Frame, Ledger, Graph, ScratchPreds,
				std::make_index_sequence<std::tuple_size_v<FArgsTuple>>{});
		};
		Entry.DestroyPayload = [](void* Raw) noexcept
		{
			std::destroy_at(static_cast<FPayload*>(Raw));
		};
		Entry.MovePayload = [](void* To, void* From) noexcept
		{
			static_assert(std::is_nothrow_move_constructible_v<FPayload>);
			auto* Old = static_cast<FPayload*>(From);
			::new (To) FPayload(std::move(*Old));
			std::destroy_at(Old);
		};

		try { Entries.push_back(Entry); }
		catch (...)
		{
			Entry.DestroyPayload(ArenaData + Offset);
			ArenaUsed = Offset;
			throw;
		}
	}

	/// @brief Destroys constructed payloads and resets the arena cursor while keeping capacity.
	void Clear() noexcept
	{
		for (const FErasedSupply& Entry : Entries)
		{
			if (Entry.DestroyPayload != nullptr)
			{
				Entry.DestroyPayload(ArenaData + Entry.ArenaOffset);
			}
		}
		Entries.clear();
		ArenaUsed = 0;
	}

	[[nodiscard]] const void* PayloadAt(std::size_t Offset) const noexcept
	{
		return ArenaData + Offset;
	}

	[[nodiscard]] std::span<FErasedSupply>       Items() noexcept { return Entries; }
	[[nodiscard]] std::span<const FErasedSupply> Items() const noexcept { return Entries; }

private:
	// A tuple of trivially copyable values need not itself be trivially
	// copyable. Move live payloads before releasing the old byte allocation.
	void GrowArena(std::size_t Needed, std::size_t Align)
	{
		const std::size_t Capacity = std::max(Needed, Arena.empty() ? std::size_t{4096} : Arena.size() * 2u);
		const std::size_t Alignment = std::max(Align, ArenaAlignment);
		std::vector<std::byte> Next(Capacity + Alignment - 1u);
		void* Base = Next.data();
		std::size_t Space = Next.size();
		if (!std::align(Alignment, Capacity, Base, Space))
		{
			throw std::bad_alloc();
		}
		auto* Data = static_cast<std::byte*>(Base);
		for (const FErasedSupply& Entry : Entries)
		{
			Entry.MovePayload(Data + Entry.ArenaOffset, ArenaData + Entry.ArenaOffset);
		}
		Arena.swap(Next);
		ArenaData = Data;
		ArenaCapacity = Space;
		ArenaAlignment = Alignment;
	}

	template <typename TPayload, typename TTuple>
	std::size_t AllocateInArena(TTuple&& TupleArgs)
	{
		constexpr std::size_t Align = alignof(TPayload);
		const std::size_t Aligned   = (ArenaUsed + Align - 1u) & ~(Align - 1u);
		const std::size_t Needed    = Aligned + sizeof(TPayload);

		if (Needed > ArenaCapacity || Align > ArenaAlignment)
		{
			GrowArena(Needed, Align);
		}

		void* Place = ArenaData + Aligned;
		::new (Place) TPayload{ std::forward<TTuple>(TupleArgs) };
		ArenaUsed = Needed;
		return Aligned;
	}

	template <auto Func, typename TSuppliedTuple, std::size_t... Indices>
	static FTaskHandle SubmitImpl(const TSuppliedTuple& Supplied, std::size_t Index, std::uint64_t Frame,
		FMemoryAccessLedger& Ledger, FTaskGraph& Graph, std::vector<FTaskHandle>& ScratchPreds,
		std::index_sequence<Indices...>)
	{
		using FArgsTuple = typename TStaticTask<Func>::FArgsTuple;

		auto BoundArgs = std::make_tuple(
			Detail::BindSupplyArg<std::tuple_element_t<Indices, FArgsTuple>>(std::get<Indices>(Supplied), Index)...);

		FAccessClaim StackClaims[sizeof...(Indices) > 0 ? sizeof...(Indices) : 1];
		std::size_t  ClaimCount = 0;
		CollectClaimsFromArgs([&](const FAccessClaim& Claim)
		{
			StackClaims[ClaimCount++] = Claim;
		}, std::get<Indices>(BoundArgs)...);

		const std::span<const FAccessClaim> ClaimSpan(StackClaims, ClaimCount);

		ScratchPreds.clear();
		Ledger.DerivePredecessors(Frame, ClaimSpan, ScratchPreds);

		const FTaskHandle Handle = Graph.Submit(
			[Bound = std::move(BoundArgs)]() mutable
			{
				std::apply([](auto&&... CallArgs) { Func(std::forward<decltype(CallArgs)>(CallArgs)...); },
					std::move(Bound));
			},
			ScratchPreds,
			TStaticTask<Func>::DebugLabel(),
			Frame);

		// The caller cannot track a node until SubmitOne returns its handle.
		try { Ledger.Commit(Handle, Frame, ClaimSpan); }
		catch (...)
		{
			Graph.Wait(Handle);
			throw;
		}
		return Handle;
	}

	std::vector<FErasedSupply> Entries;
	std::vector<std::byte>     Arena;
	std::byte*                 ArenaData = nullptr;
	std::size_t                ArenaCapacity = 0;
	std::size_t                ArenaAlignment = 1;
	std::size_t                ArenaUsed = 0;
};

inline constexpr std::uint64_t KAnySlot = ~static_cast<std::uint64_t>(0);

/// @brief Pure, frame-free structural recording of static tasks (analogous to VkCommandBuffer).
///        Supports record-once / submit-every-frame caching and parallel secondary buffer merging.
class FTaskBuffer
{
public:
	struct FRecord
	{
		const void*      TypeId = nullptr;
		std::string_view DebugName{};
	};

	void Begin(std::uint64_t InSlotTag = KAnySlot)
	{
		MAHO_CHECKF(!bRecording, "FTaskBuffer::Begin called while already recording");
		Records.clear();
		SlotTag    = InSlotTag;
		bRecording = true;
		bEnded     = false;
	}

	template <auto Func>
	void Record(std::size_t Count = 1)
	{
		MAHO_CHECKF(bRecording, "FTaskBuffer::Record called outside Begin()/End()");
		const void* Id = TStaticTask<Func>::TypeId();
		const std::string_view Label = TStaticTask<Func>::DebugLabel();
		Records.reserve(Records.size() + Count);
		for (std::size_t I = 0; I < Count; ++I)
		{
			Records.push_back(FRecord{ Id, Label });
		}
	}

	void Append(const FTaskBuffer& Secondary)
	{
		MAHO_CHECKF(bRecording, "FTaskBuffer::Append called outside Begin()/End()");
		MAHO_CHECKF(Secondary.bEnded, "FTaskBuffer::Append requires a finalized secondary buffer");
		Records.insert(Records.end(), Secondary.Records.begin(), Secondary.Records.end());
	}

	std::size_t End()
	{
		MAHO_CHECKF(bRecording, "FTaskBuffer::End called without matching Begin()");
		bRecording = false;
		bEnded     = true;
		return Records.size();
	}

	[[nodiscard]] bool                     IsReady() const noexcept { return bEnded && !bRecording; }
	[[nodiscard]] std::uint64_t            RecordedSlot() const noexcept { return SlotTag; }
	[[nodiscard]] std::size_t              NodeCount() const noexcept { return Records.size(); }
	[[nodiscard]] std::span<const FRecord> Entries() const noexcept { return Records; }
	[[nodiscard]] std::size_t              SubmitCount() const noexcept { return Submits; }
	void                                   NoteSubmitted() const noexcept { ++Submits; }

private:
	std::vector<FRecord> Records;
	std::uint64_t        SlotTag    = KAnySlot;
	bool                 bRecording = false;
	bool                 bEnded     = false;
	mutable std::size_t  Submits    = 0;
};

} // namespace Maho
