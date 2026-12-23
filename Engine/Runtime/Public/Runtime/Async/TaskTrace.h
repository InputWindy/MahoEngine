// Adapted from InputWindy/Maho2 (73e19235), Engine/Core/Public/Core/Task/TaskTrace.h.
// Copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Lightweight task execution profiler & DAG visualizer (`FTaskTrace`).
///
/// Captures node execution spans (start/end timestamps + thread id) and dependency edges when
/// enabled, exporting directly to:
///   - Chrome Trace JSON (`chrome://tracing` / Perfetto UI)
///   - Graphviz DOT (`dot -Tsvg trace.dot -o trace.svg`)
///
/// Task graph recording is compiled out in Shipping builds (`MAHO_WITH_TRACE == 0`).
#pragma once

#include <RuntimeExport.h>
#include <Runtime/Async/TaskHandle.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace Maho
{

class FTaskTrace
{
public:
	RUNTIME_API FTaskTrace();
	RUNTIME_API ~FTaskTrace();

	FTaskTrace(const FTaskTrace&) = delete;
	FTaskTrace& operator=(const FTaskTrace&) = delete;

	RUNTIME_API void SetEnabled(bool bInEnabled) noexcept;
	[[nodiscard]] RUNTIME_API bool IsEnabled() const noexcept;

	RUNTIME_API void Clear();

	/// @brief Records a submitted node and its predecessor handles (called on submission thread).
	RUNTIME_API void RecordSubmit(FTaskHandle Handle, std::uint64_t Frame, std::string_view Name,
		const FTaskHandle* Predecessors, std::size_t PredCount);

	/// @brief Records one node's execution span in microseconds relative to trace epoch.
	RUNTIME_API void RecordExecution(FTaskHandle Handle, std::string_view Name, std::uint32_t ThreadSlot,
		std::int64_t StartUs, std::int64_t DurationUs);

	/// @brief Exports recorded spans in Chrome Trace Event JSON format (loadable in Perfetto / chrome://tracing).
	[[nodiscard]] RUNTIME_API std::string ExportChromeTraceJson() const;

	/// @brief Exports recorded DAG nodes and edges in Graphviz DOT format.
	[[nodiscard]] RUNTIME_API std::string ExportGraphvizDot() const;

	/// @brief Writes Chrome Trace JSON directly to `FilePath`. Returns true on success.
	RUNTIME_API bool WriteChromeTraceFile(std::string_view FilePath) const;

	/// @brief Writes Graphviz DOT directly to `FilePath`. Returns true on success.
	RUNTIME_API bool WriteGraphvizDotFile(std::string_view FilePath) const;

	[[nodiscard]] RUNTIME_API std::size_t RecordedEventCount() const noexcept;
	[[nodiscard]] RUNTIME_API std::size_t RecordedEdgeCount() const noexcept;

	/// @brief Monotonic timestamp in microseconds relative to process trace epoch.
	[[nodiscard]] static RUNTIME_API std::int64_t NowMicros() noexcept;

private:
	friend class FTaskGraph;
	void RecordGraphSubmit(std::uint64_t Graph, FTaskHandle Handle, std::uint64_t Frame,
		std::string_view Name, const FTaskHandle* Predecessors, std::size_t PredCount);

	struct FImpl;
	std::unique_ptr<FImpl> Impl;
};

/// @brief Process-wide task trace collector hosted by Runtime (disabled by default).
[[nodiscard]] RUNTIME_API FTaskTrace& GetTaskTrace() noexcept;

} // namespace Maho
