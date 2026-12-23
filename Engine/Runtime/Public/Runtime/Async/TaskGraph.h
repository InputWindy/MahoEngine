// Adapted from InputWindy/Maho2 (73e19235), Engine/Core/Public/Core/Task/TaskGraph.h.
// Copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Decentralized atomic DAG executor (`FTaskGraph`).
///
/// Key properties:
///   - Zero central scheduler thread; worker threads decrement successors and run the first ready
///     successor inline (tail-call continuation) while fanning out others to `FWorkerPool`.
///   - 8-byte `FTaskHandle { Index, Generation }` (O(1) chunked array, ABA-safe, zero hash table).
///   - Move-only 64-byte SBO `FTaskCallable` (zero heap allocation for typical tasks, supports `unique_ptr`).
///   - Captures are explicitly destroyed BEFORE `Generation` advances and `Outstanding` drops, so
///     `Wait()` guarantees zero in-flight destructors before DLL unload.
///   - Work-helping `Wait()` with a 3-second stall watchdog that dumps outstanding live tasks.
///   - Zero-cost-when-disabled `FTaskTrace` hooks for Chrome Trace JSON and Graphviz DOT export.
#pragma once

#include <RuntimeExport.h>
#include <Runtime/Async/UniqueFunction.h>
#include <Runtime/Async/TaskHandle.h>
#include <Runtime/Async/WorkerPool.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace Maho
{

class FTaskGraph
{
public:
	explicit RUNTIME_API FTaskGraph(FWorkerPool& InPool);
	RUNTIME_API ~FTaskGraph();

	FTaskGraph(const FTaskGraph&) = delete;
	FTaskGraph& operator=(const FTaskGraph&) = delete;

	/// @brief Submits one move-only executable node depending on `Predecessors` and returns its handle.
	/// @param Body Move-only task body (`FTaskCallable`, 64B inline SBO).
	/// @param Predecessors Handles from this graph only (completed or invalid handles are skipped).
	/// @param DebugName Optional label copied into fixed inline buffer (zero heap allocation).
	/// @param TraceFrame Optional frame number recorded when `GetTaskTrace().IsEnabled()`.
	[[nodiscard]] RUNTIME_API FTaskHandle Submit(FTaskCallable Body,
		std::span<const FTaskHandle> Predecessors = {},
		std::string_view DebugName = {},
		std::uint64_t TraceFrame = 0);

	/// @brief Fast O(1) lock-free check whether `Handle` has finished executing and destroyed its body.
	[[nodiscard]] RUNTIME_API bool IsCompleted(FTaskHandle Handle) const noexcept;

	/// @brief Waits until a single handle completes, helping execute pool tasks while waiting.
	RUNTIME_API void Wait(FTaskHandle Handle);

	/// @brief Waits until all given handles complete (or, if empty, until EVERY submitted node finishes).
	RUNTIME_API void Wait(std::span<const FTaskHandle> Handles = {});

	[[nodiscard]] RUNTIME_API std::uint64_t GetOutstandingCount() const noexcept;

	// Owner shutdown is permanent and nonblocking. Submit returns an invalid
	// handle after Close. IsDrained includes accepted submissions and captures.
	RUNTIME_API void Close() noexcept;
	[[nodiscard]] RUNTIME_API bool IsDrained() const noexcept;

private:
	struct FImpl;
	std::unique_ptr<FImpl> Impl;
};

} // namespace Maho
