// Adapted from InputWindy/Maho2 (73e19235), Engine/Core/Public/Core/Task/AccessLedger.h.
// Copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Pimpl-encapsulated memory access frontier ledger (`FMemoryAccessLedger`) with exact
///        byte-interval overlap conflict detection.
///
/// Handles all four combinations cleanly with zero aliasing blind spots:
///   - Point vs Point (`TRead<T>` / `TWrite<T>`): O(1) hash lookup by exact address.
///   - Span  vs Span  (`TReadSpan<T>` / `TWriteSpan<T>`): byte-interval overlap test `[Begin, End)`.
///   - Point vs Span  (and Span vs Point): exact overlap detection between `ExactSlots` and `RangeSlots`
///     within the same `Region`. Disjoint slices / elements never create false edges!
#pragma once

#include <RuntimeExport.h>
#include <Runtime/Async/Access.h>
#include <Runtime/Async/TaskHandle.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace Maho
{

class FMemoryAccessLedger
{
public:
	explicit RUNTIME_API FMemoryAccessLedger(std::size_t InFramesInFlight = 2);
	RUNTIME_API ~FMemoryAccessLedger();

	FMemoryAccessLedger(const FMemoryAccessLedger&) = delete;
	FMemoryAccessLedger& operator=(const FMemoryAccessLedger&) = delete;

	RUNTIME_API void DerivePredecessors(std::uint64_t Frame, std::span<const FAccessClaim> Claims,
		std::vector<FTaskHandle>& OutPredecessors);

	RUNTIME_API void Commit(FTaskHandle Handle, std::uint64_t Frame, std::span<const FAccessClaim> Claims);

	[[nodiscard]] RUNTIME_API std::vector<FTaskHandle> Record(FTaskHandle Handle, std::uint64_t Frame,
		std::span<const FAccessClaim> Claims);

	/// @brief Reclaims all point and range slots whose `LastTouchedFrame` is >= `K` frames old.
	RUNTIME_API std::size_t CollectExpiredSlots(std::uint64_t CurrentFrame);

	[[nodiscard]] RUNTIME_API std::size_t ActiveEntryCount() const noexcept;
	[[nodiscard]] RUNTIME_API std::size_t TrackedSlotCount() const noexcept;
	[[nodiscard]] RUNTIME_API std::size_t FramesInFlight() const noexcept;

	RUNTIME_API void Clear() noexcept;

private:
	struct FImpl;
	std::unique_ptr<FImpl> Impl;
};

} // namespace Maho
