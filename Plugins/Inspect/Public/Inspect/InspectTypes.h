// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Pure-value data types for the `Inspect` Agent-First observability plugin:
///        queries, responses, profiling spans, frame summaries, critical paths, spike alerts,
///        pixel-health telemetry, and FlightRecorder / live-IPC configuration.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Maho
{

/// @brief Execution affinity for an inspect topic handler.
enum class EInspectThreadAffinity : std::uint8_t
{
	/// @brief Safe to execute immediately on any thread (including the live IPC thread).
	AnyThread = 0,
	/// @brief Marshalled to the driving main thread via `TMailbox` and executed inside
	///        `IInspectService::PumpMainThread()` so ECS / SpatialAccel / RDG / WorldPartition
	///        are never read concurrently with frame mutation.
	MainThread = 1,
};

/// @brief Parsed key-value query passed to an inspect topic handler (e.g. `/world/main/ecs?entity=42`).
struct FInspectQuery
{
	std::string                                  Path;       ///< Canonical normalized path (leading `/`)
	std::unordered_map<std::string, std::string> Params;     ///< Optional query parameters
	std::string                                  BodyJson;   ///< Optional UTF-8 JSON request body

	[[nodiscard]] std::string_view GetParam(std::string_view Key, std::string_view Default = {}) const noexcept
	{
		const auto It = Params.find(std::string(Key));
		return (It != Params.end()) ? std::string_view(It->second) : Default;
	}

	[[nodiscard]] std::uint64_t GetParamU64(std::string_view Key, std::uint64_t Default = 0) const noexcept
	{
		const auto It = Params.find(std::string(Key));
		if (It == Params.end() || It->second.empty()) { return Default; }
		try { return static_cast<std::uint64_t>(std::stoull(It->second)); }
		catch (...) { return Default; }
	}

	[[nodiscard]] bool GetParamBool(std::string_view Key, bool Default = false) const noexcept
	{
		const auto It = Params.find(std::string(Key));
		if (It == Params.end()) { return Default; }
		return It->second == "1" || It->second == "true" || It->second == "True" || It->second == "yes";
	}
};

/// @brief Response returned by an inspect topic query (always UTF-8 JSON payload).
struct FInspectResponse
{
	bool        bOk        = false;
	int         StatusCode = 200; ///< HTTP-like status code (200, 400, 404, 503, 504)
	std::string ContentType = "application/json; charset=utf-8";
	std::string PayloadJson;
	std::string Error;
};

/// @brief Descriptor of one registered topic namespace on `IInspectService`.
struct FInspectTopicDesc
{
	std::string            PathPrefix;     ///< e.g. "/render/rdg", "/world", "/profile/summary"
	std::string            Description;    ///< Machine-readable description for Agent discovery
	EInspectThreadAffinity Affinity = EInspectThreadAffinity::MainThread;
};

/// @brief One recorded profiling span (main thread, worker task, dedicated ThreadedServer, or GPU pass).
enum class EInspectSpanLane : std::uint8_t
{
	MainThread     = 0,
	TaskWorker     = 1,
	ThreadedServer = 2,
	GpuPass        = 3,
};

struct FInspectSpanRecord
{
	std::uint64_t    FrameNumber = 0;
	std::uint64_t    GraphId     = 0;
	std::uint64_t    NodePackedId = 0;
	std::uint32_t    ThreadSlot  = 0;
	EInspectSpanLane Lane        = EInspectSpanLane::MainThread;
	std::int64_t     StartUs     = 0;
	std::int64_t     DurationUs  = 0;
	std::string      Category;
	std::string      Name;
};

/// @brief One named numeric counter sample recorded inside a frame.
struct FInspectCounterRecord
{
	std::uint64_t FrameNumber = 0;
	std::int64_t  TimestampUs = 0;
	std::string   Category;
	std::string   Name;
	double        Value       = 0.0;
};

/// @brief One node along the computed per-frame Critical Path (CPU DAG + Dedicated Servers + GPU).
struct FInspectCriticalPathNode
{
	EInspectSpanLane Lane        = EInspectSpanLane::MainThread;
	std::string      Category;
	std::string      Name;
	std::int64_t     StartUs     = 0;
	std::int64_t     DurationUs  = 0;
	double           SharePct    = 0.0;
};

/// @brief Aggregated hotspot summary for one completed frame (stored inside the bounded ring buffer).
struct FInspectFrameSummary
{
	std::uint64_t                         FrameNumber          = 0;
	std::int64_t                          StartUs              = 0;
	std::int64_t                          EndUs                = 0;
	double                                FrameDurationMs      = 0.0;
	double                                CpuTaskTotalMs       = 0.0;
	double                                ServerTotalMs        = 0.0;
	double                                MainScopeTotalMs     = 0.0;
	double                                GpuTotalMs           = 0.0;
	std::uint32_t                         SpanCount            = 0;
	std::uint32_t                         GpuPassCount         = 0;
	bool                                  bIsSpike             = false;
	std::vector<FInspectCriticalPathNode> CriticalPath;
};

/// @brief Pixel health check produced from an RGBA8 render-target readback (for automated visual triage).
struct FInspectPixelHealth
{
	std::uint32_t Width         = 0;
	std::uint32_t Height        = 0;
	double        MeanR         = 0.0;
	double        MeanG         = 0.0;
	double        MeanB         = 0.0;
	double        MeanA         = 0.0;
	std::uint8_t  MinLuma       = 0;
	std::uint8_t  MaxLuma       = 0;
	std::uint64_t ZeroPixelCount = 0;
	bool          bIsAllBlack   = false;
	bool          bIsUniform    = false;
	std::string   SavedPngPath;
};

/// @brief Configuration for `IInspectService::Configure()` (offline FlightRecorder + live local IPC).
struct FInspectConfig
{
	/// @brief Maximum completed frames kept in the rolling in-memory ring buffer.
	std::size_t   MaxRetainedFrames    = 240;
	/// @brief Maximum spans kept in the global merged ring buffer (bounded memory, never OOM).
	std::size_t   MaxRetainedSpans     = 32768;
	/// @brief Maximum counters kept in the rolling counter ring buffer.
	std::size_t   MaxRetainedCounters  = 8192;
	/// @brief Frame duration threshold (ms) above which a frame is flagged as a spike (`0` = disabled).
	double        SpikeThresholdMs     = 33.33;
	/// @brief Maximum spike frame snapshots frozen in the spike ring.
	std::size_t   MaxSpikeSnapshots    = 16;
	/// @brief Directory for FlightRecorder snapshots (`snapshot_*.json`, `*.png`) and IPC mailbox.
	std::filesystem::path OutputDirectory;
	/// @brief Automatically write a FlightRecorder snapshot when a spike frame occurs.
	bool          bDumpOnSpike         = false;
	/// @brief Automatically write a FlightRecorder snapshot during graceful `Shutdown`.
	bool          bDumpOnShutdown      = false;
	/// @brief Enable live file-mailbox IPC transport on `FThreadedServer("InspectIPC")` (zero platform socket deps).
	///        When enabled, writes `endpoint.json` into `IpcDirectory` (or `OutputDirectory/ipc`) and polls
	///        `requests/*.req.json`, writing atomic `responses/<id>.res.json`.
	bool          bEnableLiveIpc       = false;
	/// @brief Optional override for the live IPC directory (defaults to `OutputDirectory / "ipc"`).
	std::filesystem::path IpcDirectory;
	/// @brief Main-thread query wait timeout (ms) for `MainThread`-affinity IPC queries.
	std::uint32_t MainThreadQueryTimeoutMs = 2000;
};

/// @brief Non-owning bundle of optional gameplay world pointers a project can register with `IInspectService`
///        so Agent queries under `/world/{Name}/*` can inspect ECS, SpatialAccel, and WorldPartition.
///        Project-side scene graphs can register custom topics via `IInspectService::RegisterTopic`.
class IECSRegistry;
class ISpatialIndex;
class IWorldPartitionSession;
class FWorldOriginTracker;
class IUIViewReader;

struct FInspectWorldBinding
{
	std::string                Name;
	IECSRegistry*              Registry      = nullptr;
	ISpatialIndex*             SpatialIndex  = nullptr;
	IWorldPartitionSession*    Partition     = nullptr;
	const FWorldOriginTracker* OriginTracker = nullptr;
	const IUIViewReader*       UI            = nullptr; ///< Unregister before the view owner is torn down.
};

} // namespace Maho
