// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Public service interface (`IInspectService`) for the `Inspect` Agent-First observability plugin
///        (logical module `"Inspect"`).
///
/// Design invariants (R0 / R1):
///   - Zero third-party dependencies, zero platform SDK headers, zero GUI/Editor coupling.
///   - Optional by construction: upper plugins/projects query `GetInspectService()` and silently skip
///     registration when `Inspect` is not linked (e.g. Shipping builds).
///   - Thread-safe profiling via `RecordScope` and `RecordCounter` with bounded ring storage.
///     The module startup thread marks frame boundaries and captures complete snapshots.
///   - Automatically attaches to `FTaskTrace` (`FTaskGraph` + `FThreadedServer`) on startup and
///     detaches cleanly before module unload (R0-3).
///   - Safe main-thread marshalling: `MainThread`-affinity topic queries issued from the live IPC
///     server (`FThreadedServer("InspectIPC")`) are routed through `TMailbox` and executed strictly
///     inside `PumpMainThread()`.
///   - Build-time replaceable (`R1-4`): consumers depend only on `Maho::Inspect` and logical module `"Inspect"`.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Inspect/InspectTypes.h>
#include <Runtime/Async/TaskTrace.h>
#include <Runtime/Async/UniqueFunction.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

using FInspectTopicHandler = TUniqueFunction<FInspectResponse(const FInspectQuery&)>;

class IInspectService
{
public:
	virtual ~IInspectService() = default;

	// ── 1. Configuration & Main-Thread Pump ──────────────────────────────────────────────────

	/// @brief Applies configuration (ring sizes, spike threshold, FlightRecorder directory, live IPC).
	///        May be called at startup or dynamically at runtime.
	virtual bool Configure(const FInspectConfig& Config) = 0;
	[[nodiscard]] virtual FInspectConfig GetConfig() const = 0;

	/// @brief Executes pending `MainThread`-affinity queries queued by the live IPC server.
	///        Call on the module startup thread, serialized with device startup and shutdown.
	///        Off-thread pump calls do nothing. /render/rhi and /runtime/overview run on the main thread.
	/// @return Number of queued queries executed during this pump.
	virtual std::size_t PumpMainThread(std::size_t MaxQueries = 0) = 0;

	// ── 2. Addressable Topic Registry & Query Engine ─────────────────────────────────────────

	/// @brief Registers a topic prefix (e.g. `"/custom/ai"`). Caller must call `UnregisterTopic`
	///        before unloading any plugin that owns `Handler`'s code (R0-3).
	virtual bool RegisterTopic(const FInspectTopicDesc& Desc, FInspectTopicHandler Handler) = 0;
	virtual bool UnregisterTopic(std::string_view PathPrefix) = 0;
	virtual void ListTopics(std::vector<FInspectTopicDesc>& OutTopics) const = 0;

	/// @brief Synchronously executes a query against the registered topic tree.
	///        If invoked on the main thread (or for `AnyThread` topics), runs directly; if invoked
	///        off-thread for a `MainThread` topic, marshals via `TMailbox` and waits up to
	///        `MainThreadQueryTimeoutMs` for `PumpMainThread()`.
	[[nodiscard]] virtual FInspectResponse Query(const FInspectQuery& Request) = 0;

	/// @brief Convenience overload parsing a URI-style path + query string (e.g. `"/world/main/ecs?limit=50"`).
	[[nodiscard]] virtual FInspectResponse QueryPath(std::string_view UriPath,
		std::string_view BodyJson = {}) = 0;

	// ── 3. World Directory Registration (for Multi-Instance ECS/SpatialAccel/WorldPartition) ─

	/// @brief Registers a named gameplay world bundle for `/world/{Name}/*` introspection.
	///        Caller MUST call `UnregisterWorld(Name)` before destroying the underlying registries/graphs.
	virtual bool RegisterWorld(const FInspectWorldBinding& World) = 0;
	virtual bool UnregisterWorld(std::string_view Name) = 0;

	// ── 4. Bounded Ring Profiling (Scopes, Counters, Frame Marks, Critical Path) ─────────────

	virtual void SetProfilingEnabled(bool bEnabled) noexcept = 0;
	[[nodiscard]] virtual bool IsProfilingEnabled() const noexcept = 0;

	/// @brief Records one execution span on the calling thread (thread-safe, bounded ring).
	virtual void RecordScope(std::string_view Category, std::string_view Name,
		std::int64_t StartUs, std::int64_t DurationUs,
		EInspectSpanLane Lane = EInspectSpanLane::MainThread,
		std::uint32_t ThreadSlot = 0) noexcept = 0;

	/// @brief Records one named numeric counter sample (thread-safe, bounded ring).
	virtual void RecordCounter(std::string_view Category, std::string_view Name,
		double Value) noexcept = 0;

	/// @brief Marks the end of `FrameNumber`, aggregates CPU Tasks + ThreadedServers + Main Scopes
	///        + RDG GPU Timings into a unified `FInspectFrameSummary`, computes the Critical Path,
	///        and triggers spike capture (and optional FlightRecorder dump) if duration exceeds threshold.
	///        Main thread only, serialized with device startup and shutdown. Off-thread calls do nothing.
	virtual void MarkFrameEnd(std::uint64_t FrameNumber) = 0;

	[[nodiscard]] virtual std::uint64_t GetCurrentFrameNumber() const noexcept = 0;
	virtual void CopyRecentFrameSummaries(std::size_t MaxCount,
		std::vector<FInspectFrameSummary>& OutSummaries) const = 0;
	virtual void CopySpikeSummaries(std::vector<FInspectFrameSummary>& OutSpikes) const = 0;
	virtual void ClearProfileHistory() = 0;

	// ── 5. FlightRecorder & Trace Export ─────────────────────────────────────────────────────

	/// @brief Captures a comprehensive offline FlightRecorder JSON snapshot (runtime, profile summary,
	///        recent frames, critical paths, spikes, RHI/RDG/Material/Asset/Worlds/Logs) to `FilePath`.
	///        Main thread only, serialized with device startup and shutdown. Off-thread calls fail.
	virtual bool WriteFlightRecorderSnapshot(const std::filesystem::path& FilePath,
		std::string* OutError = nullptr) = 0;

	/// @brief Exports bounded profiling spans + GPU pass lanes as Chrome Trace JSON (Perfetto compatible).
	[[nodiscard]] virtual std::string ExportUnifiedChromeTraceJson(std::uint64_t MinFrame = 0) const = 0;
	virtual bool WriteUnifiedChromeTraceFile(const std::filesystem::path& FilePath) const = 0;

	/// @brief Writes an RGBA8 pixel buffer as a standards-compliant PNG file and computes pixel health metrics.
	virtual bool AnalyzeAndWriteRgba8Png(std::uint32_t Width, std::uint32_t Height,
		const std::byte* Rgba8Pixels, std::size_t ByteCount,
		const std::filesystem::path& OutputPngPath,
		FInspectPixelHealth& OutHealth) const = 0;

	// ── 6. Live IPC Status ───────────────────────────────────────────────────────────────────

	[[nodiscard]] virtual bool IsLiveIpcActive() const noexcept = 0;
	[[nodiscard]] virtual std::filesystem::path GetLiveIpcDirectory() const = 0;
};

[[nodiscard]] inline TServiceLease<IInspectService> GetInspectService(
	const FServiceRegistry& Services = GetServiceRegistry())
{
	return Services.Acquire<IInspectService>();
}

/// @brief Zero-overhead RAII profiling scope that records directly into `IInspectService` when installed.
class FScopedInspectSpan
{
public:
	FScopedInspectSpan(std::string_view InCategory, std::string_view InName,
		EInspectSpanLane InLane = EInspectSpanLane::MainThread,
		const FServiceRegistry& Services = GetServiceRegistry()) noexcept
		: Category(InCategory)
		, Name(InName)
		, Lane(InLane)
	{
#if MAHO_WITH_TRACE
		try
		{
			Lease = Services.Acquire<IInspectService>();
			if (Lease && Lease->IsProfilingEnabled())
			{
				StartUs = FTaskTrace::NowMicros();
				bActive = true;
			}
			else
			{
				Lease.Reset();
			}
		}
		catch (...)
		{
			Lease.Reset();
			bActive = false;
		}
#else
		(void)Services;
#endif
	}

	~FScopedInspectSpan() noexcept
	{
#if MAHO_WITH_TRACE
		if (bActive && Lease)
		{
			const std::int64_t EndUs = FTaskTrace::NowMicros();
			Lease->RecordScope(Category, Name, StartUs, EndUs - StartUs, Lane, 0);
		}
#endif
	}

	FScopedInspectSpan(const FScopedInspectSpan&) = delete;
	FScopedInspectSpan& operator=(const FScopedInspectSpan&) = delete;

private:
	TServiceLease<IInspectService> Lease;
	std::string_view               Category;
	std::string_view               Name;
	EInspectSpanLane               Lane    = EInspectSpanLane::MainThread;
	std::int64_t                   StartUs = 0;
	bool                           bActive = false;
};

} // namespace Maho

#define MAHO_INSPECT_CONCAT_IMPL(A, B) A##B
#define MAHO_INSPECT_CONCAT(A, B) MAHO_INSPECT_CONCAT_IMPL(A, B)

#if MAHO_WITH_TRACE
#define MAHO_INSPECT_SCOPE(Category, Name) \
	::Maho::FScopedInspectSpan MAHO_INSPECT_CONCAT(_MahoInspectScope_, __LINE__)(Category, Name)
#else
#define MAHO_INSPECT_SCOPE(Category, Name) ((void)0)
#endif
