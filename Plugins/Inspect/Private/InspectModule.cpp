// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Default `MahoInspect` plugin implementation (`Inspect` logical module):
///        - Addressable topic query engine (`/topics`, `/runtime/*`, `/profile/*`, `/render/*`,
///          `/world/*`, `/asset/*`, `/app/*`)
///        - Bounded ring profiling capturing `FTaskGraph` nodes/edges, `FThreadedServer` tasks,
///          main-thread `MAHO_INSPECT_SCOPE`, counters, and RDG GPU timings
///        - Per-frame Critical Path solver + P50/P95/P99 + Spike detection
///        - Offline FlightRecorder JSON + PNG snapshot writer
///        - Live file-mailbox IPC transport running on `FThreadedServer("InspectIPC")` with
///          safe `TMailbox` main-thread marshalling (`PumpMainThread`)
#include "InspectJson.h"
#include "InspectPng.h"
#include "InspectReflectBridge.h"

#include <Asset/IAsset.h>
#include <Core/Diagnostics/Fatal.h>
#include <Core/HAL/System.h>
#include <Core/Module/Module.h>
#include <ECS/IECS.h>
#include <Input/IInput.h>
#include <Inspect/IInspect.h>
#include <Log/ILog.h>
#include <Material/IMaterial.h>
#include <RDG/IRDG.h>
#include <RHI/IRHI.h>
#include <Reflect/IReflect.h>
#include <Runtime/Async/EventChannel.h>
#include <Runtime/Async/TaskTrace.h>
#include <Runtime/Async/ThreadedServer.h>
#include <SpatialAccel/ISpatialAccel.h>
#include <UI/UITypes.h>
#include <WorldPartition/IWorldPartition.h>
#include <SceneFeature/WorldOriginTracker.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

using namespace Maho;
using namespace Maho::InspectDetail;

[[nodiscard]] const char* LaneName(EInspectSpanLane Lane) noexcept
{
	switch (Lane)
	{
	case EInspectSpanLane::MainThread:     return "MainThread";
	case EInspectSpanLane::TaskWorker:     return "TaskWorker";
	case EInspectSpanLane::ThreadedServer: return "ThreadedServer";
	case EInspectSpanLane::GpuPass:        return "GpuPass";
	}
	return "Unknown";
}

[[nodiscard]] const char* LogLevelName(ELogLevel Level) noexcept
{
	switch (Level)
	{
	case ELogLevel::Trace:    return "Trace";
	case ELogLevel::Debug:    return "Debug";
	case ELogLevel::Info:     return "Info";
	case ELogLevel::Warn:     return "Warn";
	case ELogLevel::Error:    return "Error";
	case ELogLevel::Critical: return "Critical";
	}
	return "Info";
}

[[nodiscard]] const char* CellStateName(ECellStateType State) noexcept
{
	switch (State)
	{
	case ECellStateType::Unloaded:  return "Unloaded";
	case ECellStateType::Loading:   return "Loading";
	case ECellStateType::Loaded:    return "Loaded";
	case ECellStateType::Activated: return "Activated";
	case ECellStateType::Unloading: return "Unloading";
	}
	return "Unknown";
}

[[nodiscard]] const char* DataLayerStateName(EDataLayerStateType State) noexcept
{
	switch (State)
	{
	case EDataLayerStateType::Unloaded:  return "Unloaded";
	case EDataLayerStateType::Loaded:    return "Loaded";
	case EDataLayerStateType::Activated: return "Activated";
	}
	return "Unknown";
}

[[nodiscard]] const char* AssetTypeName(EAssetType Type) noexcept
{
	return ToString(Type);
}

[[nodiscard]] const char* AssetLoadStateName(EAssetLoadState State) noexcept
{
	switch (State)
	{
	case EAssetLoadState::Unloaded:  return "Unloaded";
	case EAssetLoadState::Queued:    return "Queued";
	case EAssetLoadState::Loading:   return "Loading";
	case EAssetLoadState::Ready:     return "Ready";
	case EAssetLoadState::Failed:    return "Failed";
	case EAssetLoadState::Cancelled: return "Cancelled";
	}
	return "Unknown";
}

[[nodiscard]] const char* MaterialJobStateName(std::uint8_t Code) noexcept
{
	switch (Code)
	{
	case 0: return "Pending";
	case 1: return "Compiling";
	case 2: return "Ready";
	case 3: return "Failed";
	default: return "Unknown";
	}
}

[[nodiscard]] const char* QueueTypeName(ERHIQueueType Queue) noexcept
{
	switch (Queue)
	{
	case ERHIQueueType::Graphics:     return "Graphics";
	case ERHIQueueType::AsyncCompute: return "AsyncCompute";
	}
	return "Graphics";
}

[[nodiscard]] double Percentile(std::vector<double> Values, double P) noexcept
{
	if (Values.empty()) { return 0.0; }
	std::sort(Values.begin(), Values.end());
	const double Idx = std::clamp(P, 0.0, 1.0) * static_cast<double>(Values.size() - 1u);
	const std::size_t Lo = static_cast<std::size_t>(std::floor(Idx));
	const std::size_t Hi = static_cast<std::size_t>(std::ceil(Idx));
	const double Frac = Idx - static_cast<double>(Lo);
	return Values[Lo] * (1.0 - Frac) + Values[Hi] * Frac;
}

[[nodiscard]] FInspectResponse MakeJsonResponse(std::string Payload, int StatusCode = 200)
{
	FInspectResponse R{};
	R.bOk         = (StatusCode >= 200 && StatusCode < 300);
	R.StatusCode  = StatusCode;
	R.PayloadJson = std::move(Payload);
	return R;
}

[[nodiscard]] FInspectResponse MakeErrorResponse(int StatusCode, std::string_view Message)
{
	FInspectResponse R{};
	R.bOk        = false;
	R.StatusCode = StatusCode;
	R.Error      = std::string(Message);
	R.PayloadJson = std::string("{\"ok\":false,\"status\":") + std::to_string(StatusCode)
		+ ",\"error\":" + QuoteJson(Message) + "}";
	return R;
}

struct FPendingMainThreadQuery
{
	FInspectQuery           Query;
	std::mutex              Mutex;
	std::condition_variable Cv;
	bool                    bDone = false;
	FInspectResponse        Response{};
};

struct FTaskEdgeRecord
{
	std::uint64_t GraphId = 0;
	std::uint64_t FromId  = 0;
	std::uint64_t ToId    = 0;
	std::uint64_t Frame   = 0;
};

[[nodiscard]] std::uint64_t PackTaskHandle(FTaskHandle Handle) noexcept
{
	return (static_cast<std::uint64_t>(Handle.Generation) << 32) | static_cast<std::uint64_t>(Handle.Index);
}

class FInspectModule final : public IModule, public IInspectService
{
public:
	FInspectModule() = default;
	~FInspectModule() override
	{
		ShutdownInternal();
	}

	// ── IModule lifecycle ──────────────────────────────────────────────────────────────────

	bool Startup(FModuleContext& InContext) override
	{
		Services      = &InContext.Services;
		Modules       = &InContext.Modules;
		MainThreadId  = std::this_thread::get_id();
		bStopping.store(false, std::memory_order_release);
		bIpcStopped.store(true, std::memory_order_release);
		FrameStartUs.store(FTaskTrace::NowMicros(), std::memory_order_release);
		MainThreadMailbox = std::make_unique<TMailbox<std::shared_ptr<FPendingMainThreadQuery>>>(MAHO_LOGICAL_MODULE_NAME);
		IpcServer         = std::make_unique<FThreadedServer>("InspectIPC", MAHO_LOGICAL_MODULE_NAME);

		// Attach lightweight observers to Runtime's FTaskTrace (TaskGraph + ThreadedServer).
		GetTaskTrace().SetTaskObservers(&FInspectModule::OnTaskSubmitStatic,
			&FInspectModule::OnTaskExecStatic, this);
		GetTaskTrace().SetServerTaskObserver(&FInspectModule::OnServerTaskExecStatic, this);

		RegisterBuiltInTopics();

		if (!Services->Register<IInspectService>(this))
		{
			DetachTraceObservers();
			return false;
		}
		bRegistered = true;
		return true;
	}

	void RequestStop(FModuleContext&) noexcept override
	{
		bStopping.store(true, std::memory_order_release);
		bIpcLoopActive.store(false, std::memory_order_release);
		IpcStopCv.notify_all();

		// Wake any blocked off-thread main-thread queries so callers never deadlock during shutdown.
		FailAllPendingMainThreadQueries("Inspect module is stopping");

		// Detach trace observers immediately (waits for any in-flight observer call to return).
		DetachTraceObservers();
	}

	EModuleStopStatus PollStop(FModuleContext&) noexcept override
	{
		if (bIpcServerRunning.load(std::memory_order_acquire) && IpcServer && !IpcServer->IsIdle())
		{
			return EModuleStopStatus::Pending;
		}
		return EModuleStopStatus::Ready;
	}

	void Shutdown(FModuleContext&) noexcept override
	{
		if (Config.bDumpOnShutdown && !Config.OutputDirectory.empty())
		{
			try
			{
				const auto SnapPath = Config.OutputDirectory /
					("shutdown_frame_" + std::to_string(CurrentFrameNumber.load(std::memory_order_acquire)) + ".json");
				(void)WriteFlightRecorderSnapshot(SnapPath, nullptr);
			}
			catch (...) {}
		}
		ShutdownInternal();
	}

	// ── 1. Configuration & Main-Thread Pump ──────────────────────────────────────────────────

	bool Configure(const FInspectConfig& InConfig) override
	{
		if (bStopping.load(std::memory_order_acquire))
		{
			return false;
		}

		// Trace callbacks read limits with ProfileMutex, other readers use StateMutex.
		// Normalize before publication so neither can observe a transient zero limit.
		auto Next = InConfig;
		if (!Next.MaxRetainedFrames) Next.MaxRetainedFrames = 1u;
		if (!Next.MaxRetainedSpans) Next.MaxRetainedSpans = 64u;
		if (!Next.MaxRetainedCounters) Next.MaxRetainedCounters = 64u;
		if (!Next.MaxSpikeSnapshots) Next.MaxSpikeSnapshots = 1u;
		if (!Next.MainThreadQueryTimeoutMs) Next.MainThreadQueryTimeoutMs = 2000u;

		const bool bNeedStartIpc = Next.bEnableLiveIpc;
		std::filesystem::path TargetIpcDir;
		if (bNeedStartIpc)
		{
			TargetIpcDir = !Next.IpcDirectory.empty()
				? Next.IpcDirectory
				: (!Next.OutputDirectory.empty() ? (Next.OutputDirectory / "ipc")
					: std::filesystem::temp_directory_path() / "maho_inspect_ipc");
		}
		{
			std::scoped_lock Lock(StateMutex, ProfileMutex);
			if (bStopping.load(std::memory_order_acquire)) return false;
			Config = std::move(Next);
			while (FrameRing.size() > Config.MaxRetainedFrames) FrameRing.pop_front();
			while (SpanRing.size() > Config.MaxRetainedSpans) SpanRing.pop_front();
			while (EdgeRing.size() > Config.MaxRetainedSpans) EdgeRing.pop_front();
			while (CounterRing.size() > Config.MaxRetainedCounters) CounterRing.pop_front();
			while (SpikeRing.size() > Config.MaxSpikeSnapshots) SpikeRing.pop_front();
		}

		if (!bNeedStartIpc && bIpcServerRunning.load(std::memory_order_acquire))
		{
			StopLiveIpc();
		}
		if (bNeedStartIpc)
		{
			return StartLiveIpc(TargetIpcDir);
		}
		return true;
	}

	FInspectConfig GetConfig() const override
	{
		std::lock_guard Lock(StateMutex);
		return Config;
	}

	std::size_t PumpMainThread(std::size_t MaxQueries) override
	{
		// Never rebind the driver. IPC callers read this ID concurrently.
		if (std::this_thread::get_id() != MainThreadId) { return 0u; }
		if (!MainThreadMailbox) { return 0u; }
		std::vector<std::shared_ptr<FPendingMainThreadQuery>> Batch;
		MainThreadMailbox->Drain(Batch);
		if (Batch.empty())
		{
			return 0u;
		}

		std::size_t Executed = 0u;
		for (std::size_t I = 0; I < Batch.size(); ++I)
		{
			auto& Pending = Batch[I];
			if (!Pending) { continue; }
			if (MaxQueries > 0u && Executed >= MaxQueries)
			{
				// Re-queue remaining items for the next frame pump.
				MainThreadMailbox->Push(std::move(Pending));
				continue;
			}
			FInspectResponse Res = DispatchQuery(std::move(Pending->Query));
			{
				std::lock_guard Lock(Pending->Mutex);
				Pending->Response = std::move(Res);
				Pending->bDone    = true;
			}
			Pending->Cv.notify_all();
			++Executed;
		}
		return Executed;
	}

	// ── 2. Addressable Topic Registry & Query Engine ─────────────────────────────────────────

	bool RegisterTopic(const FInspectTopicDesc& Desc, FInspectTopicHandler Handler) override
	{
		if (bStopping.load(std::memory_order_acquire) || Desc.PathPrefix.empty() || !Handler)
		{
			return false;
		}
		std::string Norm;
		std::unordered_map<std::string, std::string> Unused;
		ParseUriIntoQuery(Desc.PathPrefix, Norm, Unused);

		std::lock_guard Lock(TopicMutex);
		FTopicEntry Entry{};
		Entry.Desc            = Desc;
		Entry.Desc.PathPrefix = Norm;
		Entry.Handler         = std::move(Handler);
		Topics[Norm]          = std::move(Entry);
		return true;
	}

	bool UnregisterTopic(std::string_view PathPrefix) override
	{
		std::string Norm;
		std::unordered_map<std::string, std::string> Unused;
		ParseUriIntoQuery(PathPrefix, Norm, Unused);
		std::lock_guard Lock(TopicMutex);
		return Topics.erase(Norm) > 0u;
	}

	void ListTopics(std::vector<FInspectTopicDesc>& OutTopics) const override
	{
		std::lock_guard Lock(TopicMutex);
		OutTopics.clear();
		OutTopics.reserve(Topics.size());
		for (const auto& [Key, Entry] : Topics)
		{
			OutTopics.push_back(Entry.Desc);
		}
		std::sort(OutTopics.begin(), OutTopics.end(),
			[](const FInspectTopicDesc& A, const FInspectTopicDesc& B)
			{
				return A.PathPrefix < B.PathPrefix;
			});
	}

	FInspectResponse Query(const FInspectQuery& Request) override
	{
		if (bStopping.load(std::memory_order_acquire))
		{
			return MakeErrorResponse(503, "Inspect service is stopping");
		}

		FInspectQuery Normalized = Request;
		std::unordered_map<std::string, std::string> InlineParams;
		ParseUriIntoQuery(Request.Path, Normalized.Path, InlineParams);
		for (auto& [K, V] : InlineParams)
		{
			Normalized.Params.emplace(std::move(K), std::move(V));
		}

		return DispatchQuery(std::move(Normalized));
	}

	FInspectResponse QueryPath(std::string_view UriPath, std::string_view BodyJson) override
	{
		FInspectQuery Q{};
		Q.Path.assign(UriPath.data(), UriPath.size());
		Q.BodyJson.assign(BodyJson.data(), BodyJson.size());
		return Query(Q);
	}

	// ── 3. World Directory Registration ──────────────────────────────────────────────────────

	bool RegisterWorld(const FInspectWorldBinding& World) override
	{
		if (bStopping.load(std::memory_order_acquire) || World.Name.empty())
		{
			return false;
		}
		std::lock_guard Lock(WorldMutex);
		Worlds[World.Name] = World;
		return true;
	}

	bool UnregisterWorld(std::string_view Name) override
	{
		std::lock_guard Lock(WorldMutex);
		return Worlds.erase(std::string(Name)) > 0u;
	}

	// ── 4. Bounded Ring Profiling ────────────────────────────────────────────────────────────

	void SetProfilingEnabled(bool bEnabled) noexcept override
	{
		bProfilingEnabled.store(bEnabled, std::memory_order_release);
	}

	bool IsProfilingEnabled() const noexcept override
	{
		return bProfilingEnabled.load(std::memory_order_acquire);
	}

	void RecordScope(std::string_view Category, std::string_view Name,
		std::int64_t StartUs, std::int64_t DurationUs,
		EInspectSpanLane Lane, std::uint32_t ThreadSlot) noexcept override
	{
		if (!bProfilingEnabled.load(std::memory_order_acquire) || bStopping.load(std::memory_order_acquire))
		{
			return;
		}
		try
		{
			FInspectSpanRecord Rec{};
			Rec.FrameNumber = CurrentFrameNumber.load(std::memory_order_acquire);
			Rec.ThreadSlot  = ThreadSlot;
			Rec.Lane        = Lane;
			Rec.StartUs     = StartUs;
			Rec.DurationUs  = (DurationUs >= 0) ? DurationUs : 0;
			Rec.Category.assign(Category.data(), Category.size());
			Rec.Name.assign(Name.data(), Name.size());
			AppendSpanLocked(std::move(Rec));
		}
		catch (...) {}
	}

	void RecordCounter(std::string_view Category, std::string_view Name, double Value) noexcept override
	{
		if (!bProfilingEnabled.load(std::memory_order_acquire) || bStopping.load(std::memory_order_acquire))
		{
			return;
		}
		try
		{
			FInspectCounterRecord Rec{};
			Rec.FrameNumber = CurrentFrameNumber.load(std::memory_order_acquire);
			Rec.TimestampUs = FTaskTrace::NowMicros();
			Rec.Category.assign(Category.data(), Category.size());
			Rec.Name.assign(Name.data(), Name.size());
			Rec.Value = Value;

			std::lock_guard Lock(ProfileMutex);
			if (CounterRing.size() >= Config.MaxRetainedCounters)
			{
				CounterRing.pop_front();
			}
			CounterRing.push_back(std::move(Rec));
		}
		catch (...) {}
	}

	void MarkFrameEnd(std::uint64_t FrameNumber) override
	{
		if (std::this_thread::get_id() != MainThreadId) { return; }
		const std::int64_t NowUs   = FTaskTrace::NowMicros();
		const std::int64_t StartUs = FrameStartUs.exchange(NowUs, std::memory_order_acq_rel);
		CurrentFrameNumber.store(FrameNumber + 1u, std::memory_order_release);

		// Pull latest RDG GPU pass timings (if RDG service is installed).
		std::vector<FRDGPassGpuTiming> GpuTimings;
		if (Services != nullptr)
		{
			if (auto Rdg = Services->Acquire<IRDGService>())
			{
				(void)Rdg->GetLastGraphGpuTimings(GpuTimings);
			}
		}

		// Timestamps are published on slot reuse. Charge each sampled graph once
		// and preserve its source ID separately from the observation window.
		if (!GpuTimings.empty() && LastGpuGraph.exchange(GpuTimings.front().GraphId) == GpuTimings.front().GraphId)
		{
			GpuTimings.clear();
		}
		if (!GpuTimings.empty() && bProfilingEnabled.load(std::memory_order_acquire))
		{
			std::int64_t GpuCursorUs = StartUs;
			for (const FRDGPassGpuTiming& T : GpuTimings)
			{
				const std::int64_t DurUs = static_cast<std::int64_t>(std::llround(std::max(0.0, T.DurationMs) * 1000.0));
				FInspectSpanRecord GpuSpan{};
				GpuSpan.FrameNumber = FrameNumber;
				GpuSpan.GraphId     = T.GraphId;
				GpuSpan.Lane        = EInspectSpanLane::GpuPass;
				GpuSpan.ThreadSlot  = 0u;
				GpuSpan.StartUs     = GpuCursorUs;
				GpuSpan.DurationUs  = DurUs;
				GpuSpan.Category    = "GPU";
				GpuSpan.Name        = T.PassName;
				AppendSpanLocked(std::move(GpuSpan));
				GpuCursorUs += DurUs;
			}
		}

		FInspectFrameSummary Summary{};
		Summary.FrameNumber     = FrameNumber;
		Summary.StartUs         = StartUs;
		Summary.EndUs           = NowUs;
		Summary.FrameDurationMs = static_cast<double>(std::max<std::int64_t>(0, NowUs - StartUs)) / 1000.0;
		Summary.GpuPassCount    = static_cast<std::uint32_t>(GpuTimings.size());
		for (const FRDGPassGpuTiming& T : GpuTimings)
		{
			Summary.GpuTotalMs += std::max(0.0, T.DurationMs);
		}

		bool bShouldDumpSpike = false;
		std::filesystem::path DumpDir;

		{
			std::lock_guard Lock(ProfileMutex);
			std::vector<const FInspectSpanRecord*> FrameSpans;
			for (const FInspectSpanRecord& S : SpanRing)
			{
				const bool bInFrame = (S.FrameNumber == FrameNumber)
					|| (S.StartUs >= StartUs && S.StartUs <= NowUs);
				if (!bInFrame) { continue; }
				FrameSpans.push_back(&S);
				const double Ms = static_cast<double>(S.DurationUs) / 1000.0;
				switch (S.Lane)
				{
				case EInspectSpanLane::MainThread:     Summary.MainScopeTotalMs += Ms; break;
				case EInspectSpanLane::TaskWorker:     Summary.CpuTaskTotalMs   += Ms; break;
				case EInspectSpanLane::ThreadedServer: Summary.ServerTotalMs    += Ms; break;
				case EInspectSpanLane::GpuPass:        break;
				}
			}
			Summary.SpanCount = static_cast<std::uint32_t>(FrameSpans.size());
			ComputeCriticalPathLocked(FrameNumber, FrameSpans, Summary);

			const double SpikeThreshold = Config.SpikeThresholdMs;
			if (Config.bDumpOnSpike && !Config.OutputDirectory.empty())
			{
				DumpDir = Config.OutputDirectory;
			}
			if (SpikeThreshold > 0.0 && Summary.FrameDurationMs >= SpikeThreshold)
			{
				Summary.bIsSpike = true;
				if (SpikeRing.size() >= Config.MaxSpikeSnapshots)
				{
					SpikeRing.pop_front();
				}
				SpikeRing.push_back(Summary);
				bShouldDumpSpike = !DumpDir.empty();
			}

			if (FrameRing.size() >= Config.MaxRetainedFrames)
			{
				FrameRing.pop_front();
			}
			FrameRing.push_back(Summary);
		}

		if (bShouldDumpSpike)
		{
			const auto Path = DumpDir / ("spike_frame_" + std::to_string(FrameNumber) + ".json");
			(void)WriteFlightRecorderSnapshot(Path, nullptr);
		}
	}

	std::uint64_t GetCurrentFrameNumber() const noexcept override
	{
		return CurrentFrameNumber.load(std::memory_order_acquire);
	}

	void CopyRecentFrameSummaries(std::size_t MaxCount,
		std::vector<FInspectFrameSummary>& OutSummaries) const override
	{
		std::lock_guard Lock(ProfileMutex);
		OutSummaries.clear();
		const std::size_t Total = FrameRing.size();
		const std::size_t Take  = (MaxCount == 0u || MaxCount > Total) ? Total : MaxCount;
		OutSummaries.reserve(Take);
		for (std::size_t I = Total - Take; I < Total; ++I)
		{
			OutSummaries.push_back(FrameRing[I]);
		}
	}

	void CopySpikeSummaries(std::vector<FInspectFrameSummary>& OutSpikes) const override
	{
		std::lock_guard Lock(ProfileMutex);
		OutSpikes.assign(SpikeRing.begin(), SpikeRing.end());
	}

	void ClearProfileHistory() override
	{
		std::lock_guard Lock(ProfileMutex);
		SpanRing.clear();
		EdgeRing.clear();
		CounterRing.clear();
		FrameRing.clear();
		SpikeRing.clear();
		TaskNodeFrameMap.clear();
	}

	// ── 5. FlightRecorder & Trace Export ─────────────────────────────────────────────────────

	bool WriteFlightRecorderSnapshot(const std::filesystem::path& FilePath,
		std::string* OutError) override
	{
		if (std::this_thread::get_id() != MainThreadId)
		{
			if (OutError) { *OutError = "FlightRecorder snapshot requires the main thread"; }
			return false;
		}
		if (FilePath.empty())
		{
			if (OutError) { *OutError = "Empty FlightRecorder snapshot path"; }
			return false;
		}
		std::ostringstream Out;
		Out << "{\n";
		Out << "  \"schemaVersion\": 1,\n";
		Out << "  \"capturedAtUs\": " << FTaskTrace::NowMicros() << ",\n";
		Out << "  \"currentFrame\": " << CurrentFrameNumber.load(std::memory_order_acquire) << ",\n";
		Out << "  \"runtime\": " << BuildRuntimeOverviewJson() << ",\n";
		Out << "  \"profile\": " << BuildProfileSummaryJson(60u) << ",\n";
		Out << "  \"render\": {\n";
		Out << "    \"rhi\": " << BuildRhiJson() << ",\n";
		Out << "    \"rdg\": " << BuildRdgJson() << ",\n";
		Out << "    \"material\": " << BuildMaterialJson() << "\n";
		Out << "  },\n";
		Out << "  \"asset\": " << BuildAssetJson(true) << ",\n";
		Out << "  \"worlds\": " << BuildWorldsIndexJson(true) << ",\n";
		Out << "  \"logs\": " << BuildLogsJson(0u, 100u) << "\n";
		Out << "}\n";

		std::error_code Ec;
		if (FilePath.has_parent_path())
		{
			std::filesystem::create_directories(FilePath.parent_path(), Ec);
		}
		std::ofstream File(FilePath, std::ios::binary | std::ios::trunc);
		if (!File)
		{
			if (OutError) { *OutError = "Failed to open FlightRecorder path: " + FilePath.generic_string(); }
			return false;
		}
		const std::string Payload = Out.str();
		File.write(Payload.data(), static_cast<std::streamsize>(Payload.size()));
		if (!File.good())
		{
			if (OutError) { *OutError = "Write error for FlightRecorder path: " + FilePath.generic_string(); }
			return false;
		}
		return true;
	}

	std::string ExportUnifiedChromeTraceJson(std::uint64_t MinFrame) const override
	{
		std::lock_guard Lock(ProfileMutex);
		std::ostringstream Out;
		Out << "{\"traceEvents\":[\n";
		Out << "  {\"name\":\"process_name\",\"ph\":\"M\",\"pid\":1,\"args\":{\"name\":\"MahoEngine\"}},\n";
		Out << "  {\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":1,\"tid\":1000,\"args\":{\"name\":\"MainThread\"}},\n";
		Out << "  {\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":1,\"tid\":4000,\"args\":{\"name\":\"GPU\"}}\n";

		for (const FInspectSpanRecord& S : SpanRing)
		{
			if (MinFrame > 0u && S.FrameNumber < MinFrame) { continue; }
			std::uint32_t Tid = 1000u;
			switch (S.Lane)
			{
			case EInspectSpanLane::MainThread:     Tid = 1000u; break;
			case EInspectSpanLane::TaskWorker:     Tid = 2000u + S.ThreadSlot; break;
			case EInspectSpanLane::ThreadedServer: Tid = 3000u + S.ThreadSlot; break;
			case EInspectSpanLane::GpuPass:        Tid = 4000u; break;
			}
			Out << ",\n  {\"name\":" << QuoteJson(S.Name)
				<< ",\"cat\":" << QuoteJson(S.Category.empty() ? LaneName(S.Lane) : S.Category)
				<< ",\"ph\":\"X\",\"pid\":1,\"tid\":" << Tid
				<< ",\"ts\":" << S.StartUs
				<< ",\"dur\":" << S.DurationUs
				<< ",\"args\":{\"frame\":" << S.FrameNumber
				<< ",\"graphId\":" << S.GraphId
				<< ",\"lane\":" << QuoteJson(LaneName(S.Lane)) << "}}";
		}
		Out << "\n]}\n";
		return Out.str();
	}

	bool WriteUnifiedChromeTraceFile(const std::filesystem::path& FilePath) const override
	{
		if (FilePath.empty()) { return false; }
		std::error_code Ec;
		if (FilePath.has_parent_path())
		{
			std::filesystem::create_directories(FilePath.parent_path(), Ec);
		}
		std::ofstream Out(FilePath, std::ios::binary | std::ios::trunc);
		if (!Out) { return false; }
		const std::string Json = ExportUnifiedChromeTraceJson(0u);
		Out.write(Json.data(), static_cast<std::streamsize>(Json.size()));
		return Out.good();
	}

	bool AnalyzeAndWriteRgba8Png(std::uint32_t Width, std::uint32_t Height,
		const std::byte* Rgba8Pixels, std::size_t ByteCount,
		const std::filesystem::path& OutputPngPath,
		FInspectPixelHealth& OutHealth) const override
	{
		return WriteRgba8PngAndAnalyze(Width, Height, Rgba8Pixels, ByteCount, OutputPngPath, OutHealth);
	}

	// ── 6. Live IPC Status ───────────────────────────────────────────────────────────────────

	bool IsLiveIpcActive() const noexcept override
	{
		return bIpcServerRunning.load(std::memory_order_acquire)
			&& bIpcLoopActive.load(std::memory_order_acquire);
	}

	std::filesystem::path GetLiveIpcDirectory() const override
	{
		std::lock_guard Lock(StateMutex);
		return ActiveIpcDirectory;
	}

private:
	struct FTopicEntry
	{
		FInspectTopicDesc    Desc;
		FInspectTopicHandler Handler;
	};

	// ── Static callbacks attached to FTaskTrace ──────────────────────────────────────────────

	static void OnTaskSubmitStatic(void* UserData, std::uint64_t GraphId, FTaskHandle Handle,
		std::uint64_t Frame, std::string_view Name,
		const FTaskHandle* Predecessors, std::size_t PredCount) noexcept
	{
		auto* Self = static_cast<FInspectModule*>(UserData);
		if (Self == nullptr || !Self->bProfilingEnabled.load(std::memory_order_acquire))
		{
			return;
		}
		(void)Name;
		try
		{
			const std::uint64_t Packed = PackTaskHandle(Handle);
			const std::uint64_t EffectiveFrame = (Frame > 0u) ? Frame : Self->CurrentFrameNumber.load(std::memory_order_acquire);
			std::lock_guard Lock(Self->ProfileMutex);
			if (Self->TaskNodeFrameMap.size() > 65536u)
			{
				Self->TaskNodeFrameMap.clear();
			}
			Self->TaskNodeFrameMap[(GraphId << 1u) ^ Packed] = EffectiveFrame;
			if (Predecessors != nullptr)
			{
				for (std::size_t I = 0; I < PredCount; ++I)
				{
					if (!Predecessors[I].IsValid()) { continue; }
					if (Self->EdgeRing.size() >= Self->Config.MaxRetainedSpans)
					{
						Self->EdgeRing.pop_front();
					}
					Self->EdgeRing.push_back(FTaskEdgeRecord{
						GraphId, PackTaskHandle(Predecessors[I]), Packed, EffectiveFrame });
				}
			}
		}
		catch (...) {}
	}

	static void OnTaskExecStatic(void* UserData, std::uint64_t GraphId, FTaskHandle Handle,
		std::string_view Name, std::uint32_t ThreadSlot,
		std::int64_t StartUs, std::int64_t DurationUs) noexcept
	{
		auto* Self = static_cast<FInspectModule*>(UserData);
		if (Self == nullptr || !Self->bProfilingEnabled.load(std::memory_order_acquire))
		{
			return;
		}
		try
		{
			const std::uint64_t Packed = PackTaskHandle(Handle);
			std::uint64_t Frame = Self->CurrentFrameNumber.load(std::memory_order_acquire);
			{
				std::lock_guard Lock(Self->ProfileMutex);
				const auto It = Self->TaskNodeFrameMap.find((GraphId << 1u) ^ Packed);
				if (It != Self->TaskNodeFrameMap.end())
				{
					Frame = It->second;
				}
			}
			FInspectSpanRecord Rec{};
			Rec.FrameNumber  = Frame;
			Rec.GraphId      = GraphId;
			Rec.NodePackedId = Packed;
			Rec.ThreadSlot   = ThreadSlot;
			Rec.Lane         = EInspectSpanLane::TaskWorker;
			Rec.StartUs      = StartUs;
			Rec.DurationUs   = (DurationUs >= 0) ? DurationUs : 0;
			Rec.Category     = "TaskGraph";
			Rec.Name         = Name.empty() ? std::string("(unnamed)") : std::string(Name);
			Self->AppendSpanLocked(std::move(Rec));
		}
		catch (...) {}
	}

	static void OnServerTaskExecStatic(void* UserData, std::string_view ServerName,
		std::int64_t StartUs, std::int64_t DurationUs) noexcept
	{
		auto* Self = static_cast<FInspectModule*>(UserData);
		if (Self == nullptr || !Self->bProfilingEnabled.load(std::memory_order_acquire))
		{
			return;
		}
		// Never recursively profile the InspectIPC polling loop itself.
		if (ServerName == "InspectIPC")
		{
			return;
		}
		try
		{
			std::uint32_t Slot = 0u;
			for (const char Ch : ServerName)
			{
				Slot = Slot * 31u + static_cast<std::uint8_t>(Ch);
			}
			FInspectSpanRecord Rec{};
			Rec.FrameNumber = Self->CurrentFrameNumber.load(std::memory_order_acquire);
			Rec.ThreadSlot  = Slot % 900u;
			Rec.Lane        = EInspectSpanLane::ThreadedServer;
			Rec.StartUs     = StartUs;
			Rec.DurationUs  = (DurationUs >= 0) ? DurationUs : 0;
			Rec.Category    = "ThreadedServer";
			Rec.Name.assign(ServerName.data(), ServerName.size());
			Self->AppendSpanLocked(std::move(Rec));
		}
		catch (...) {}
	}

	void AppendSpanLocked(FInspectSpanRecord&& Rec)
	{
		std::lock_guard Lock(ProfileMutex);
		if (SpanRing.size() >= Config.MaxRetainedSpans)
		{
			SpanRing.pop_front();
		}
		SpanRing.push_back(std::move(Rec));
	}

	void ComputeCriticalPathLocked(std::uint64_t FrameNumber,
		const std::vector<const FInspectSpanRecord*>& FrameSpans,
		FInspectFrameSummary& Summary) const
	{
		Summary.CriticalPath.clear();
		if (FrameSpans.empty()) { return; }

		// Build TaskGraph DAG critical chain via longest-path DP over recorded edges for this frame.
		std::unordered_map<std::uint64_t, const FInspectSpanRecord*> NodeByKey;
		std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> Predecessors;
		std::vector<std::uint64_t> TaskKeys;

		for (const FInspectSpanRecord* S : FrameSpans)
		{
			if (S->Lane == EInspectSpanLane::TaskWorker && S->NodePackedId != 0u)
			{
				const std::uint64_t Key = (S->GraphId << 1u) ^ S->NodePackedId;
				NodeByKey[Key] = S;
				TaskKeys.push_back(Key);
			}
		}

		for (const FTaskEdgeRecord& E : EdgeRing)
		{
			if (E.Frame != FrameNumber) { continue; }
			const std::uint64_t FromKey = (E.GraphId << 1u) ^ E.FromId;
			const std::uint64_t ToKey   = (E.GraphId << 1u) ^ E.ToId;
			if (NodeByKey.count(FromKey) && NodeByKey.count(ToKey))
			{
				Predecessors[ToKey].push_back(FromKey);
			}
		}

		// Sort task keys by StartUs so topological DP runs in O(V+E).
		std::sort(TaskKeys.begin(), TaskKeys.end(),
			[&NodeByKey](std::uint64_t A, std::uint64_t B)
			{
				return NodeByKey[A]->StartUs < NodeByKey[B]->StartUs;
			});

		std::unordered_map<std::uint64_t, std::int64_t> BestDur;
		std::unordered_map<std::uint64_t, std::uint64_t> BestPrev;
		std::uint64_t BestEndKey = 0u;
		std::int64_t  BestTotal  = -1;

		for (const std::uint64_t Key : TaskKeys)
		{
			const std::int64_t SelfDur = NodeByKey[Key]->DurationUs;
			std::int64_t BestPredDur = 0;
			std::uint64_t PrevKey = 0u;
			const auto It = Predecessors.find(Key);
			if (It != Predecessors.end())
			{
				for (const std::uint64_t P : It->second)
				{
					const auto Pit = BestDur.find(P);
					if (Pit != BestDur.end() && Pit->second > BestPredDur)
					{
						BestPredDur = Pit->second;
						PrevKey     = P;
					}
				}
			}
			const std::int64_t Total = BestPredDur + SelfDur;
			BestDur[Key] = Total;
			if (PrevKey != 0u) { BestPrev[Key] = PrevKey; }
			if (Total > BestTotal)
			{
				BestTotal  = Total;
				BestEndKey = Key;
			}
		}

		std::vector<const FInspectSpanRecord*> Chain;
		if (BestEndKey != 0u)
		{
			std::uint64_t Cur = BestEndKey;
			std::size_t Guard = 0u;
			while (Cur != 0u && Guard++ < 64u)
			{
				Chain.push_back(NodeByKey[Cur]);
				const auto It = BestPrev.find(Cur);
				Cur = (It != BestPrev.end()) ? It->second : 0u;
			}
			std::reverse(Chain.begin(), Chain.end());
		}

		// Also include the top slowest MainThread, ThreadedServer, and GPU pass spans so the Agent sees
		// bottlenecks across all lanes even when a frame has no TaskGraph nodes.
		auto AddTopLaneSpan = [&](EInspectSpanLane Lane)
		{
			const FInspectSpanRecord* Slowest = nullptr;
			for (const FInspectSpanRecord* S : FrameSpans)
			{
				if (S->Lane != Lane) { continue; }
				if (Slowest == nullptr || S->DurationUs > Slowest->DurationUs)
				{
					Slowest = S;
				}
			}
			if (Slowest != nullptr && Slowest->DurationUs > 0)
			{
				Chain.push_back(Slowest);
			}
		};
		AddTopLaneSpan(EInspectSpanLane::MainThread);
		AddTopLaneSpan(EInspectSpanLane::ThreadedServer);
		AddTopLaneSpan(EInspectSpanLane::GpuPass);

		const double FrameUs = std::max(1.0, Summary.FrameDurationMs * 1000.0);
		Summary.CriticalPath.reserve(Chain.size());
		for (const FInspectSpanRecord* S : Chain)
		{
			FInspectCriticalPathNode Node{};
			Node.Lane       = S->Lane;
			Node.Category   = S->Category;
			Node.Name       = S->Name;
			Node.StartUs    = S->StartUs;
			Node.DurationUs = S->DurationUs;
			Node.SharePct   = std::min(100.0, (static_cast<double>(S->DurationUs) / FrameUs) * 100.0);
			Summary.CriticalPath.push_back(std::move(Node));
		}
	}

	// ── Live File-Mailbox IPC (Runs on FThreadedServer("InspectIPC")) ────────────────────────

	bool StartLiveIpc(const std::filesystem::path& Dir)
	{
		StopLiveIpc();

		std::error_code Ec;
		const auto ReqDir = Dir / "requests";
		const auto ResDir = Dir / "responses";
		std::filesystem::create_directories(ReqDir, Ec);
		if (Ec)
		{
			ReportError(("Inspect StartLiveIpc create ReqDir failed: " + Ec.message()).c_str());
			return false;
		}
		std::filesystem::create_directories(ResDir, Ec);
		if (Ec)
		{
			ReportError(("Inspect StartLiveIpc create ResDir failed: " + Ec.message()).c_str());
			return false;
		}

		// Write endpoint discovery descriptor so external MCP tools can auto-attach.
		{
			const auto EndpointPath = Dir / "endpoint.json";
			std::ofstream Ep(EndpointPath, std::ios::binary | std::ios::trunc);
			if (Ep)
			{
				Ep << "{\"protocol\":\"maho-inspect-file-ipc-v1\","
				   << "\"requestsDir\":" << QuoteJson(ReqDir.generic_string()) << ","
				   << "\"responsesDir\":" << QuoteJson(ResDir.generic_string()) << ","
				   << "\"startedAtUs\":" << FTaskTrace::NowMicros() << "}\n";
			}
		}

		{
			std::lock_guard Lock(StateMutex);
			ActiveIpcDirectory = Dir;
		}

		if (!IpcServer || !IpcServer->Initialize())
		{
			ReportError("Inspect StartLiveIpc: IpcServer->Initialize() failed");
			return false;
		}
		bIpcServerRunning.store(true, std::memory_order_release);
		bIpcLoopActive.store(true, std::memory_order_release);
		bIpcStopped.store(false, std::memory_order_release);

		ScheduleNextIpcPoll();
		return true;
	}

	void ScheduleNextIpcPoll()
	{
		if (!IpcServer || !bIpcLoopActive.load(std::memory_order_acquire) || bStopping.load(std::memory_order_acquire))
		{
			bIpcStopped.store(true, std::memory_order_release);
			return;
		}
		(void)IpcServer->TryPost([this]()
		{
			PollIpcMailboxOnce();
			if (bIpcLoopActive.load(std::memory_order_acquire) && !bStopping.load(std::memory_order_acquire))
			{
				std::unique_lock Lock(IpcStopMutex);
				(void)IpcStopCv.wait_for(Lock, std::chrono::milliseconds(10), [this]()
				{
					return !bIpcLoopActive.load(std::memory_order_acquire)
						|| bStopping.load(std::memory_order_acquire);
				});
			}
			if (bIpcLoopActive.load(std::memory_order_acquire) && !bStopping.load(std::memory_order_acquire))
			{
				ScheduleNextIpcPoll();
			}
			else
			{
				bIpcStopped.store(true, std::memory_order_release);
			}
		});
	}

	void PollIpcMailboxOnce()
	{
		std::filesystem::path Dir;
		{
			std::lock_guard Lock(StateMutex);
			Dir = ActiveIpcDirectory;
		}
		if (Dir.empty()) { return; }

		const auto ReqDir = Dir / "requests";
		const auto ResDir = Dir / "responses";
		std::error_code Ec;
		if (!std::filesystem::exists(ReqDir, Ec)) { return; }

		std::vector<std::filesystem::path> ReqFiles;
		for (const auto& Entry : std::filesystem::directory_iterator(ReqDir, Ec))
		{
			if (Ec) { break; }
			if (!Entry.is_regular_file(Ec)) { continue; }
			const std::string Name = Entry.path().filename().string();
			if (Name.size() > 9u && Name.compare(Name.size() - 9u, 9u, ".req.json") == 0)
			{
				ReqFiles.push_back(Entry.path());
			}
		}
		std::sort(ReqFiles.begin(), ReqFiles.end());

		for (const auto& ReqPath : ReqFiles)
		{
			if (!bIpcLoopActive.load(std::memory_order_acquire) || bStopping.load(std::memory_order_acquire))
			{
				break;
			}
			std::ifstream In(ReqPath, std::ios::binary);
			if (!In) { continue; }
			std::ostringstream Buf;
			Buf << In.rdbuf();
			In.close();
			const std::string Raw = Buf.str();
			// Remove consumed request before processing so it is never processed twice.
			std::filesystem::remove(ReqPath, Ec);

			std::string ReqId;
			std::string Path;
			std::string Body;
			if (!ExtractJsonStringField(Raw, "id", ReqId) || ReqId.empty())
			{
				const std::string Stem = ReqPath.filename().string();
				ReqId = Stem.substr(0, Stem.size() - 9u);
			}
			(void)ExtractJsonStringField(Raw, "path", Path);
			(void)ExtractJsonStringField(Raw, "body", Body);

			FInspectResponse Res = Path.empty()
				? MakeErrorResponse(400, "Missing 'path' field in IPC request")
				: QueryPath(Path, Body);

			std::ostringstream Env;
			Env << "{\"id\":" << QuoteJson(ReqId)
				<< ",\"ok\":" << (Res.bOk ? "true" : "false")
				<< ",\"status\":" << Res.StatusCode
				<< ",\"data\":" << (Res.PayloadJson.empty() ? "null" : Res.PayloadJson);
			if (!Res.Error.empty())
			{
				Env << ",\"error\":" << QuoteJson(Res.Error);
			}
			Env << "}\n";

			const auto TmpPath   = ResDir / (ReqId + ".res.tmp");
			const auto FinalPath = ResDir / (ReqId + ".res.json");
			{
				std::ofstream Out(TmpPath, std::ios::binary | std::ios::trunc);
				if (Out)
				{
					const std::string S = Env.str();
					Out.write(S.data(), static_cast<std::streamsize>(S.size()));
				}
			}
			std::filesystem::rename(TmpPath, FinalPath, Ec);
			if (Ec)
			{
				std::filesystem::remove(FinalPath, Ec);
				std::filesystem::rename(TmpPath, FinalPath, Ec);
			}
		}
	}

	void StopLiveIpc() noexcept
	{
		bIpcLoopActive.store(false, std::memory_order_release);
		IpcStopCv.notify_all();
		if (bIpcServerRunning.load(std::memory_order_acquire))
		{
			try { if (IpcServer) { IpcServer->Shutdown(); } }
			catch (...) {}
			bIpcServerRunning.store(false, std::memory_order_release);
		}
		bIpcStopped.store(true, std::memory_order_release);
		std::lock_guard Lock(StateMutex);
		if (!ActiveIpcDirectory.empty())
		{
			std::error_code Ec;
			std::filesystem::remove(ActiveIpcDirectory / "endpoint.json", Ec);
			ActiveIpcDirectory.clear();
		}
	}

	void DetachTraceObservers() noexcept
	{
		GetTaskTrace().SetTaskObservers(nullptr, nullptr, nullptr);
		GetTaskTrace().SetServerTaskObserver(nullptr, nullptr);
	}

	void FailAllPendingMainThreadQueries(std::string_view Reason) noexcept
	{
		try
		{
			if (!MainThreadMailbox) { return; }
			std::vector<std::shared_ptr<FPendingMainThreadQuery>> Batch;
			MainThreadMailbox->Drain(Batch);
			for (auto& P : Batch)
			{
				if (!P) { continue; }
				{
					std::lock_guard Lock(P->Mutex);
					P->Response = MakeErrorResponse(503, Reason);
					P->bDone    = true;
				}
				P->Cv.notify_all();
			}
		}
		catch (...) {}
	}

	void ShutdownInternal() noexcept
	{
		bStopping.store(true, std::memory_order_release);
		DetachTraceObservers();
		FailAllPendingMainThreadQueries("Inspect service shut down");
		StopLiveIpc();
		IpcServer.reset();
		MainThreadMailbox.reset();
		if (bRegistered && Services != nullptr)
		{
			(void)Services->Unregister<IInspectService>(this);
			bRegistered = false;
		}
		{
			std::lock_guard Lock(TopicMutex);
			Topics.clear();
		}
		{
			std::lock_guard Lock(WorldMutex);
			Worlds.clear();
		}
		Services = nullptr;
		Modules  = nullptr;
	}

	// ── Topic resolution & dispatch ──────────────────────────────────────────────────────────

	FTopicEntry* FindBestTopicLocked(std::string_view Path) noexcept
	{
		FTopicEntry* Best = nullptr;
		std::size_t BestLen = 0u;
		for (auto& [Prefix, Entry] : Topics)
		{
			if (Path == Prefix
				|| (Path.size() > Prefix.size()
					&& Path.compare(0, Prefix.size(), Prefix) == 0
					&& (Prefix == "/" || Path[Prefix.size()] == '/')))
			{
				if (Prefix.size() >= BestLen)
				{
					BestLen = Prefix.size();
					Best    = &Entry;
				}
			}
		}
		return Best;
	}

	FInspectResponse QueryOnMainThread(FInspectQuery&& Normalized)
	{
		// Marshal to main thread via TMailbox and wait with timeout.
		if (!MainThreadMailbox)
		{
			return MakeErrorResponse(503, "Inspect mailbox unavailable");
		}
		auto Pending = std::make_shared<FPendingMainThreadQuery>();
		Pending->Query = std::move(Normalized);
		MainThreadMailbox->Push(Pending);
		// Stop closes admission before draining this mailbox. If the drain won
		// the race, no main-thread pump will ever wake this request.
		if (bStopping.load(std::memory_order_acquire))
		{
			return MakeErrorResponse(503, "Inspect service is stopping");
		}

		std::uint32_t TimeoutMs = 2000u;
		{
			std::lock_guard Lock(StateMutex);
			TimeoutMs = Config.MainThreadQueryTimeoutMs;
		}

		std::unique_lock Lock(Pending->Mutex);
		const bool bFinished = Pending->Cv.wait_for(Lock, std::chrono::milliseconds(TimeoutMs),
			[&Pending]() { return Pending->bDone; });
		if (!bFinished)
		{
			return MakeErrorResponse(504,
				"Main-thread query timed out waiting for IInspectService::PumpMainThread()");
		}
		return std::move(Pending->Response);
	}

	FInspectResponse DispatchQuery(FInspectQuery&& Query)
	{
		// Select the final handler and check its affinity under the same lock.
		// Unregistering a longer prefix may reveal a main-thread-only parent.
		std::unique_lock Lock(TopicMutex);
		FTopicEntry* Entry = FindBestTopicLocked(Query.Path);
		if (Entry == nullptr || !Entry->Handler)
		{
			return MakeErrorResponse(404, "Unknown inspect topic: " + Query.Path);
		}
		if (Entry->Desc.Affinity != EInspectThreadAffinity::AnyThread && std::this_thread::get_id() != MainThreadId)
		{
			Lock.unlock();
			return QueryOnMainThread(std::move(Query));
		}
		try
		{
			return Entry->Handler(Query);
		}
		catch (const std::exception& Ex)
		{
			return MakeErrorResponse(500, std::string("Inspect handler threw: ") + Ex.what());
		}
		catch (...)
		{
			return MakeErrorResponse(500, "Inspect handler threw unknown exception");
		}
	}

	// ── Built-in JSON Builders (covering Hotspots, Render, World, Asset, Runtime, App) ───────

	std::string BuildRuntimeOverviewJson() const
	{
		const HAL::FSystemInfo Sys = HAL::QuerySystemInfo();
		const HAL::FMemoryInfo Mem = HAL::QueryMemoryInfo();

		std::ostringstream Out;
		Out << '{';
		Out << "\"os\":" << QuoteJson(Sys.OSName);
		if (Sys.CPUModel)      { Out << ",\"cpu\":" << QuoteJson(*Sys.CPUModel); }
		if (Sys.PhysicalCores) { Out << ",\"physicalCores\":" << *Sys.PhysicalCores; }
		if (Mem.ProcessResidentBytes)   { Out << ",\"processRssBytes\":" << *Mem.ProcessResidentBytes; }
		if (Mem.AvailablePhysicalBytes) { Out << ",\"availablePhysBytes\":" << *Mem.AvailablePhysicalBytes; }
		if (Mem.TotalPhysicalBytes)     { Out << ",\"totalPhysBytes\":" << *Mem.TotalPhysicalBytes; }
		Out << ",\"profilingEnabled\":" << (IsProfilingEnabled() ? "true" : "false");
		Out << ",\"liveIpcActive\":" << (IsLiveIpcActive() ? "true" : "false");
		Out << ",\"currentFrame\":" << CurrentFrameNumber.load(std::memory_order_acquire);

		if (Modules != nullptr)
		{
			Out << ",\"installedModules\":[";
			static constexpr const char* KKnownModules[] = {
				"Log", "Paths", "Config", "VFS", "Name", "Reflect", "Archive", "Transaction",
				"Window", "Input", "UI", "Asset", "ShaderCompiler", "RHI", "RDG", "Material",
				"ECS", "SpatialAccel", "WorldPartition", "SpatialLease", "Inspect"
			};
			bool bFirst = true;
			for (const char* M : KKnownModules)
			{
				if (Modules->IsInstalled(M))
				{
					if (!bFirst) { Out << ','; }
					bFirst = false;
					Out << QuoteJson(M);
				}
			}
			Out << ']';
		}
		Out << '}';
		return Out.str();
	}

	std::string BuildLogsJson(std::uint64_t AfterSeq, std::size_t Limit) const
	{
		std::ostringstream Out;
		Out << "{\"entries\":[";
		if (Services != nullptr)
		{
			if (auto Log = Services->Acquire<ILog>())
			{
				std::vector<FLogEntry> Entries;
				Log->CopyRecentEntries(AfterSeq, Entries);
				const std::size_t Start = (Limit > 0u && Entries.size() > Limit) ? (Entries.size() - Limit) : 0u;
				for (std::size_t I = Start; I < Entries.size(); ++I)
				{
					if (I > Start) { Out << ','; }
					const FLogEntry& E = Entries[I];
					Out << "{\"seq\":" << E.Sequence
						<< ",\"level\":" << QuoteJson(LogLevelName(E.Level))
						<< ",\"ts\":" << QuoteJson(E.Timestamp)
						<< ",\"cat\":" << QuoteJson(E.Category)
						<< ",\"msg\":" << QuoteJson(E.Message) << '}';
				}
			}
		}
		Out << "]}";
		return Out.str();
	}

	void EmitFrameSummaryJson(const FInspectFrameSummary& F, std::ostringstream& Out) const
	{
		Out << "{\"frame\":" << F.FrameNumber
			<< ",\"durationMs\":" << FormatJsonDouble(F.FrameDurationMs)
			<< ",\"cpuTaskMs\":" << FormatJsonDouble(F.CpuTaskTotalMs)
			<< ",\"serverMs\":" << FormatJsonDouble(F.ServerTotalMs)
			<< ",\"mainScopeMs\":" << FormatJsonDouble(F.MainScopeTotalMs)
			<< ",\"gpuTotalMs\":" << FormatJsonDouble(F.GpuTotalMs)
			<< ",\"spanCount\":" << F.SpanCount
			<< ",\"gpuPassCount\":" << F.GpuPassCount
			<< ",\"isSpike\":" << (F.bIsSpike ? "true" : "false")
			<< ",\"criticalPath\":[";
		for (std::size_t I = 0; I < F.CriticalPath.size(); ++I)
		{
			if (I > 0u) { Out << ','; }
			const auto& N = F.CriticalPath[I];
			Out << "{\"lane\":" << QuoteJson(LaneName(N.Lane))
				<< ",\"cat\":" << QuoteJson(N.Category)
				<< ",\"name\":" << QuoteJson(N.Name)
				<< ",\"durUs\":" << N.DurationUs
				<< ",\"sharePct\":" << FormatJsonDouble(N.SharePct) << '}';
		}
		Out << "]}";
	}

	std::string BuildProfileSummaryJson(std::size_t WindowFrames) const
	{
		std::lock_guard Lock(ProfileMutex);
		const std::size_t Total = FrameRing.size();
		const std::size_t Take  = (WindowFrames == 0u || WindowFrames > Total) ? Total : WindowFrames;

		std::vector<double> FrameDurs;
		std::vector<double> GpuDurs;
		FrameDurs.reserve(Take);
		GpuDurs.reserve(Take);

		struct FHotspotAgg
		{
			EInspectSpanLane Lane = EInspectSpanLane::MainThread;
			std::string      Category;
			std::uint64_t    Calls = 0u;
			double           TotalMs = 0.0;
			double           MaxMs   = 0.0;
		};
		std::unordered_map<std::string, FHotspotAgg> Hotspots;

		std::uint64_t MinFrame = UINT64_MAX;
		for (std::size_t I = Total - Take; I < Total; ++I)
		{
			FrameDurs.push_back(FrameRing[I].FrameDurationMs);
			GpuDurs.push_back(FrameRing[I].GpuTotalMs);
			MinFrame = std::min(MinFrame, FrameRing[I].FrameNumber);
		}
		if (Take == 0u) { MinFrame = 0u; }

		for (const FInspectSpanRecord& S : SpanRing)
		{
			if (Take > 0u && S.FrameNumber < MinFrame) { continue; }
			const std::string Key = std::string(LaneName(S.Lane)) + ":" + S.Name;
			auto& Agg = Hotspots[Key];
			Agg.Lane     = S.Lane;
			Agg.Category = S.Category;
			++Agg.Calls;
			const double Ms = static_cast<double>(S.DurationUs) / 1000.0;
			Agg.TotalMs += Ms;
			if (Ms > Agg.MaxMs) { Agg.MaxMs = Ms; }
		}

		std::vector<std::pair<std::string, FHotspotAgg>> Ranked(Hotspots.begin(), Hotspots.end());
		std::sort(Ranked.begin(), Ranked.end(),
			[](const auto& A, const auto& B) { return A.second.TotalMs > B.second.TotalMs; });

		std::ostringstream Out;
		Out << '{';
		Out << "\"retainedFrames\":" << Total
			<< ",\"windowFrames\":" << Take
			<< ",\"retainedSpans\":" << SpanRing.size()
			<< ",\"retainedCounters\":" << CounterRing.size()
			<< ",\"spikeCount\":" << SpikeRing.size()
			<< ",\"frameMsP50\":" << FormatJsonDouble(Percentile(FrameDurs, 0.50))
			<< ",\"frameMsP95\":" << FormatJsonDouble(Percentile(FrameDurs, 0.95))
			<< ",\"frameMsP99\":" << FormatJsonDouble(Percentile(FrameDurs, 0.99))
			<< ",\"gpuMsP50\":" << FormatJsonDouble(Percentile(GpuDurs, 0.50))
			<< ",\"gpuMsP95\":" << FormatJsonDouble(Percentile(GpuDurs, 0.95));

		Out << ",\"topHotspots\":[";
		const std::size_t TopN = std::min<std::size_t>(Ranked.size(), 15u);
		for (std::size_t I = 0; I < TopN; ++I)
		{
			if (I > 0u) { Out << ','; }
			const auto& [Key, Agg] = Ranked[I];
			Out << "{\"key\":" << QuoteJson(Key)
				<< ",\"lane\":" << QuoteJson(LaneName(Agg.Lane))
				<< ",\"cat\":" << QuoteJson(Agg.Category)
				<< ",\"calls\":" << Agg.Calls
				<< ",\"totalMs\":" << FormatJsonDouble(Agg.TotalMs)
				<< ",\"avgMs\":" << FormatJsonDouble(Agg.Calls > 0u ? Agg.TotalMs / static_cast<double>(Agg.Calls) : 0.0)
				<< ",\"maxMs\":" << FormatJsonDouble(Agg.MaxMs) << '}';
		}
		Out << ']';

		Out << ",\"recentFrames\":[";
		const std::size_t TailStart = (Total > 10u) ? (Total - 10u) : 0u;
		for (std::size_t I = TailStart; I < Total; ++I)
		{
			if (I > TailStart) { Out << ','; }
			EmitFrameSummaryJson(FrameRing[I], Out);
		}
		Out << ']';

		Out << ",\"spikes\":[";
		for (std::size_t I = 0; I < SpikeRing.size(); ++I)
		{
			if (I > 0u) { Out << ','; }
			EmitFrameSummaryJson(SpikeRing[I], Out);
		}
		Out << ']';

		Out << ",\"latestCounters\":{";
		std::unordered_map<std::string, double> LatestCounters;
		for (const FInspectCounterRecord& C : CounterRing)
		{
			LatestCounters[C.Category + "." + C.Name] = C.Value;
		}
		bool bFirstC = true;
		for (const auto& [K, V] : LatestCounters)
		{
			if (!bFirstC) { Out << ','; }
			bFirstC = false;
			Out << QuoteJson(K) << ':' << FormatJsonDouble(V);
		}
		Out << "}}";
		return Out.str();
	}

	std::string BuildProfileFrameJson(std::uint64_t TargetFrame) const
	{
		std::lock_guard Lock(ProfileMutex);
		const FInspectFrameSummary* Found = nullptr;
		for (const FInspectFrameSummary& F : FrameRing)
		{
			if (F.FrameNumber == TargetFrame) { Found = &F; break; }
		}
		if (Found == nullptr && !FrameRing.empty() && TargetFrame == 0u)
		{
			Found = &FrameRing.back();
			TargetFrame = Found->FrameNumber;
		}
		std::ostringstream Out;
		Out << "{\"frame\":" << TargetFrame << ",\"summary\":";
		if (Found != nullptr) { EmitFrameSummaryJson(*Found, Out); }
		else { Out << "null"; }
		Out << ",\"spans\":[";
		bool bFirst = true;
		for (const FInspectSpanRecord& S : SpanRing)
		{
			if (S.FrameNumber != TargetFrame) { continue; }
			if (!bFirst) { Out << ','; }
			bFirst = false;
			Out << "{\"lane\":" << QuoteJson(LaneName(S.Lane))
				<< ",\"cat\":" << QuoteJson(S.Category)
				<< ",\"name\":" << QuoteJson(S.Name)
				<< ",\"graphId\":" << S.GraphId
				<< ",\"tid\":" << S.ThreadSlot
				<< ",\"startUs\":" << S.StartUs
				<< ",\"durUs\":" << S.DurationUs << '}';
		}
		Out << "]}";
		return Out.str();
	}

	std::string BuildRhiJson() const
	{
		if (Services == nullptr) { return "{\"available\":false}"; }
		auto Rhi = Services->Acquire<IRHI>();
		if (!Rhi) { return "{\"available\":false}"; }

		// A service lease keeps the plugin alive, not a device. Sample only on
		// the main driver between initialization and shutdown, just like /snapshot/dump.
		if (!Rhi->IsInitialized()) { return "{\"available\":true,\"initialized\":false}"; }
		const auto Caps = Rhi->GetCapabilities();
		const auto Surface = Rhi->GetSwapchainInfo();
		const auto Ext = Surface.Extent;
		const auto Counters = Rhi->GetCounters();
		FRHIResourceInspectStats ResStats{};
		Rhi->GetResourceInspectStats(ResStats);
		FRHIPipelineCacheStats PsoCache{};
		Rhi->GetPipelineCacheStats(PsoCache);
		std::vector<FRHIValidationMessage> ValMsgs;
		Rhi->CopyRecentValidationMessages(ValMsgs);

		std::ostringstream Out;
		Out << "{\"available\":true"
			<< ",\"initialized\":true"
			<< ",\"headless\":" << (Surface.Surface != ERHISurfaceStatus::Attached ? "true" : "false")
			<< ",\"apiVersion\":" << Caps.ApiVersion
			<< ",\"swapchain\":{\"width\":" << Ext.Width << ",\"height\":" << Ext.Height << "}"
			<< ",\"framesInFlight\":" << Rhi->GetFramesInFlight()
			<< ",\"currentEpoch\":" << Rhi->GetCurrentFrameEpoch()
			<< ",\"completedEpoch\":" << Rhi->GetCompletedFrameEpoch()
			<< ",\"validationErrors\":" << Counters.ValidationErrors
			<< ",\"validationWarnings\":" << Counters.ValidationWarnings
			<< ",\"blockingUploads\":" << Counters.BlockingUploads
			<< ",\"blockingReadbacks\":" << Counters.Readbacks
			<< ",\"capabilities\":{\"dynamicRendering\":" << (Caps.bNativeRenderingScopes ? "true" : "false")
			<< ",\"sync2\":" << (Caps.bFineGrainedBarriers ? "true" : "false")
			<< ",\"bindless\":" << (Caps.bBindless ? "true" : "false")
			<< ",\"bda\":" << (Caps.bBufferDeviceAddress ? "true" : "false")
			<< ",\"asyncCompute\":" << (Caps.bSupportsAsyncComputeBatches ? "true" : "false")
			<< ",\"lazyAllocation\":" << (Caps.bSupportsLazilyAllocatedMemory ? "true" : "false") << "}"
			<< ",\"resources\":{\"liveBuffers\":" << ResStats.LiveBufferCount
			<< ",\"liveBufferBytes\":" << ResStats.LiveBufferBytes
			<< ",\"liveTextures\":" << ResStats.LiveTextureCount
			<< ",\"liveTextureEstBytes\":" << ResStats.LiveTextureEstBytes
			<< ",\"liveGraphicsPsos\":" << ResStats.LiveGraphicsPsoCount
			<< ",\"liveComputePsos\":" << ResStats.LiveComputePsoCount
			<< ",\"liveAliasingHeaps\":" << ResStats.LiveAliasingHeapCount
			<< ",\"liveAliasingHeapBytes\":" << ResStats.LiveAliasingHeapBytes
			<< ",\"deferredDestroyPending\":" << ResStats.DeferredDestroyPending
			<< ",\"deferredDestroyQuarantine\":" << ResStats.DeferredDestroyQuarantine
			<< ",\"bindlessOccupied\":" << ResStats.BindlessOccupiedCount
			<< ",\"bufferCreates\":" << ResStats.BufferCreates
			<< ",\"bufferDestroys\":" << ResStats.BufferDestroys
			<< ",\"textureCreates\":" << ResStats.TextureCreates
			<< ",\"textureDestroys\":" << ResStats.TextureDestroys
			<< ",\"heapCreates\":" << ResStats.HeapCreates
			<< ",\"heapDestroys\":" << ResStats.HeapDestroys
			<< ",\"placementProbes\":" << ResStats.PlacementProbes << "}"
			<< ",\"pipelineCache\":{\"valid\":" << (PsoCache.bCacheValid ? "true" : "false")
			<< ",\"lastSavedBytes\":" << PsoCache.LastSavedBytes
			<< ",\"lastLoadedBytes\":" << PsoCache.LastLoadedBytes
			<< ",\"rejectedLoads\":" << PsoCache.RejectedLoadCount
			<< ",\"createdPipelines\":" << PsoCache.CreatedPipelineCount << "}"
			<< ",\"recentValidationMessages\":[";
		for (std::size_t I = 0; I < ValMsgs.size(); ++I)
		{
			if (I > 0u) { Out << ','; }
			Out << "{\"isError\":" << (ValMsgs[I].bIsError ? "true" : "false")
				<< ",\"id\":" << QuoteJson(ValMsgs[I].IdName)
				<< ",\"msg\":" << QuoteJson(ValMsgs[I].Message) << '}';
		}
		Out << "]}";
		return Out.str();
	}

	std::string BuildRdgJson() const
	{
		if (Services == nullptr) { return "{\"available\":false}"; }
		auto Rdg = Services->Acquire<IRDGService>();
		if (!Rdg) { return "{\"available\":false}"; }

		FRDGGraphInspectSnapshot Graph{};
		const bool bHasGraph = Rdg->GetLastCompiledGraphSnapshot(Graph);
		// Keep the per-graph counters paired with the copied DAG and its ID.
		const auto Stats = bHasGraph ? Graph.Stats : Rdg->GetLastCompileStats();
		const auto Totals = Rdg->GetTransientStats();
		std::vector<FRDGPassGpuTiming> Timings;
		(void)Rdg->GetLastGraphGpuTimings(Timings);
		std::vector<FRDGNamedTargetInspectInfo> Targets;
		Rdg->EnumerateRenderTargets(Targets);

		std::ostringstream Out;
		Out << "{\"available\":true"
			<< ",\"initialized\":" << (Rdg->IsInitialized() ? "true" : "false")
			<< ",\"cachedGraphicsPsos\":" << Rdg->GetCachedPipelineCount()
			<< ",\"cachedComputePsos\":" << Rdg->GetCachedComputePipelineCount()
			<< ",\"compileStats\":{\"declaredPasses\":" << Stats.DeclaredPassCount
			<< ",\"executedPasses\":" << Stats.ExecutedPassCount
			<< ",\"culledPasses\":" << Stats.CulledPassCount
			<< ",\"asyncComputePasses\":" << Stats.AsyncComputePassCount
			<< ",\"submitBatches\":" << Stats.SubmitBatchCount
			<< ",\"transientTextures\":" << Stats.TransientTextureCount
			<< ",\"transientBuffers\":" << Stats.TransientBufferCount
			<< ",\"unaliasedTransientBytes\":" << Stats.UnaliasedTransientBytes
			<< ",\"aliasedHeapBytes\":" << Stats.AliasedHeapBytes
			<< ",\"placementQueryCount\":" << Stats.PlacementQueryCount
			<< ",\"reusedPlacementPlan\":" << (Stats.bReusedPlacementPlan ? "true" : "false");
		const auto WriteTransient = [&Out](const auto& Counts)
		{
			Out << "{\"textureCreates\":" << Counts.TextureCreates
				<< ",\"textureReuses\":" << Counts.TextureReuses
				<< ",\"textureDestroys\":" << Counts.TextureDestroys
				<< ",\"bufferCreates\":" << Counts.BufferCreates
				<< ",\"bufferReuses\":" << Counts.BufferReuses
				<< ",\"bufferDestroys\":" << Counts.BufferDestroys
				<< ",\"heapCreates\":" << Counts.HeapCreates
				<< ",\"heapReuses\":" << Counts.HeapReuses
				<< ",\"heapDestroys\":" << Counts.HeapDestroys << '}';
		};
		Out << ",\"transient\":";
		WriteTransient(Stats.Transient);
		Out << "},\"transientTotals\":";
		WriteTransient(Totals);

		Out << ",\"namedTargets\":[";
		for (std::size_t I = 0; I < Targets.size(); ++I)
		{
			if (I > 0u) { Out << ','; }
			Out << "{\"name\":" << QuoteJson(Targets[I].Name)
				<< ",\"width\":" << Targets[I].Width
				<< ",\"height\":" << Targets[I].Height
				<< ",\"format\":" << static_cast<std::uint32_t>(Targets[I].Format) << '}';
		}
		Out << ']';

		Out << ",\"gpuTimings\":[";
		for (std::size_t I = 0; I < Timings.size(); ++I)
		{
			if (I > 0u) { Out << ','; }
			Out << "{\"pass\":" << QuoteJson(Timings[I].PassName)
				<< ",\"graphId\":" << Timings[I].GraphId
				<< ",\"ms\":" << FormatJsonDouble(Timings[I].DurationMs) << '}';
		}
		Out << ']';

		if (bHasGraph)
		{
			Out << ",\"graph\":{\"graphId\":" << Graph.GraphId
				<< ",\"slot\":" << Graph.Slot
				<< ",\"extent\":{\"width\":" << Graph.Extent.Width << ",\"height\":" << Graph.Extent.Height << "}"
				<< ",\"passes\":[";
			for (std::size_t I = 0; I < Graph.Passes.size(); ++I)
			{
				if (I > 0u) { Out << ','; }
				const FRDGPassInspectInfo& P = Graph.Passes[I];
				Out << "{\"index\":" << P.DeclaredIndex
					<< ",\"name\":" << QuoteJson(P.Name)
					<< ",\"alive\":" << (P.bAlive ? "true" : "false")
					<< ",\"queue\":" << QuoteJson(QueueTypeName(P.Queue))
					<< ",\"execOrder\":" << (P.ExecOrder == UINT32_MAX ? -1 : static_cast<std::int64_t>(P.ExecOrder))
					<< ",\"batch\":" << (P.BatchIndex == UINT32_MAX ? -1 : static_cast<std::int64_t>(P.BatchIndex))
					<< ",\"aliasingBarrier\":" << (P.bNeedsAliasingBarrier ? "true" : "false")
					<< ",\"imageBarriers\":" << P.ImageBarrierCount
					<< ",\"bufferBarriers\":" << P.BufferBarrierCount
					<< ",\"deps\":[";
				for (std::size_t D = 0; D < P.Dependencies.size(); ++D)
				{
					if (D > 0u) { Out << ','; }
					Out << P.Dependencies[D];
				}
				Out << "],\"reads\":[";
				for (std::size_t R = 0; R < P.ReadResources.size(); ++R)
				{
					if (R > 0u) { Out << ','; }
					Out << QuoteJson(P.ReadResources[R]);
				}
				Out << "],\"writes\":[";
				for (std::size_t W = 0; W < P.WriteResources.size(); ++W)
				{
					if (W > 0u) { Out << ','; }
					Out << QuoteJson(P.WriteResources[W]);
				}
				Out << "]}";
			}
			Out << "],\"resources\":[";
			for (std::size_t I = 0; I < Graph.Resources.size(); ++I)
			{
				if (I > 0u) { Out << ','; }
				const FRDGResourceInspectInfo& R = Graph.Resources[I];
				Out << "{\"name\":" << QuoteJson(R.Name)
					<< ",\"kind\":" << QuoteJson(R.bIsTexture ? "Texture" : "Buffer")
					<< ",\"external\":" << (R.bExternal ? "true" : "false")
					<< ",\"aliased\":" << (R.bAliased ? "true" : "false")
					<< ",\"sizeBytes\":" << R.SizeBytes
					<< ",\"firstPass\":" << (R.FirstPass == UINT32_MAX ? -1 : static_cast<std::int64_t>(R.FirstPass))
					<< ",\"lastPass\":" << R.LastPass;
				if (R.bIsTexture)
				{
					Out << ",\"width\":" << R.Width << ",\"height\":" << R.Height;
				}
				if (R.bAliased)
				{
					Out << ",\"heapIndex\":" << R.HeapIndex << ",\"heapOffset\":" << R.HeapOffset;
				}
				Out << '}';
			}
			Out << "]}";
		}
		Out << '}';
		return Out.str();
	}

	FInspectResponse HandleRdgRenderTargetCapture(const FInspectQuery& Query) const
	{
		if (Services == nullptr) { return MakeErrorResponse(503, "Services unavailable"); }
		auto Rdg = Services->Acquire<IRDGService>();
		if (!Rdg || !Rdg->IsInitialized())
		{
			return MakeErrorResponse(503, "RDG service is not initialized");
		}
		const std::string_view Prefix = "/render/rdg/rt/";
		std::string TargetName;
		if (Query.Path.size() > Prefix.size() && Query.Path.compare(0, Prefix.size(), Prefix) == 0)
		{
			TargetName = Query.Path.substr(Prefix.size());
		}
		else
		{
			TargetName = std::string(Query.GetParam("name"));
		}
		if (TargetName.empty() || !Rdg->HasRenderTarget(TargetName))
		{
			return MakeErrorResponse(404, "Named render target not found: " + TargetName);
		}
		const auto Slot = Query.GetParamU64("slot", 0u);
		if (Slot >= Rdg->GetSlotCount())
		{
			return MakeErrorResponse(404, "Render target slot is out of range");
		}

		std::uint32_t W = 0u, H = 0u;
		std::vector<std::byte> Pixels;
		if (!Rdg->ReadbackRenderTarget(TargetName, static_cast<std::size_t>(Slot), W, H, Pixels))
		{
			return MakeErrorResponse(503, "RDG render target is unavailable for capture: " + TargetName);
		}

		std::filesystem::path PngPath;
		const std::string_view OutParam = Query.GetParam("out");
		if (!OutParam.empty())
		{
			PngPath = std::filesystem::path(std::string(OutParam));
		}
		else if (Query.GetParamBool("savePng", true))
		{
			std::lock_guard Lock(StateMutex);
			if (!Config.OutputDirectory.empty())
			{
				PngPath = Config.OutputDirectory / ("rt_" + TargetName + "_f"
					+ std::to_string(CurrentFrameNumber.load(std::memory_order_acquire)) + ".png");
			}
		}

		FInspectPixelHealth Health{};
		if (!WriteRgba8PngAndAnalyze(W, H, Pixels.data(), Pixels.size(), PngPath, Health))
		{
			return MakeErrorResponse(500, "Failed to analyze/write PNG for target: " + TargetName);
		}

		std::ostringstream Out;
		Out << "{\"target\":" << QuoteJson(TargetName)
			<< ",\"width\":" << Health.Width
			<< ",\"height\":" << Health.Height
			<< ",\"meanRgba\":[" << FormatJsonDouble(Health.MeanR) << ','
			<< FormatJsonDouble(Health.MeanG) << ','
			<< FormatJsonDouble(Health.MeanB) << ','
			<< FormatJsonDouble(Health.MeanA) << ']'
			<< ",\"minLuma\":" << static_cast<unsigned>(Health.MinLuma)
			<< ",\"maxLuma\":" << static_cast<unsigned>(Health.MaxLuma)
			<< ",\"zeroPixelCount\":" << Health.ZeroPixelCount
			<< ",\"isAllBlack\":" << (Health.bIsAllBlack ? "true" : "false")
			<< ",\"isUniform\":" << (Health.bIsUniform ? "true" : "false")
			<< ",\"pngPath\":" << QuoteJson(Health.SavedPngPath) << '}';
		return MakeJsonResponse(Out.str());
	}

	std::string BuildMaterialJson() const
	{
		if (Services == nullptr) { return "{\"available\":false}"; }
		auto Mat = Services->Acquire<IMaterialService>();
		if (!Mat) { return "{\"available\":false}"; }

		FMaterialServiceInspectSnapshot Snap{};
		Mat->GetInspectSnapshot(Snap);
		const FMaterialPsoPrewarmProgress Prewarm = Mat->GetPrewarmProgress();

		std::ostringstream Out;
		Out << "{\"available\":true"
			<< ",\"initialized\":" << (Mat->IsInitialized() ? "true" : "false")
			<< ",\"gpuReady\":" << (Mat->IsGpuReady() ? "true" : "false")
			<< ",\"liveMasters\":" << Snap.LiveMasterCount
			<< ",\"liveInstances\":" << Snap.LiveInstanceCount
			<< ",\"vertexFactories\":" << Snap.VertexFactoryCount
			<< ",\"shadingModels\":" << Snap.ShadingModelCount
			<< ",\"passTemplates\":" << Snap.PassTemplateCount
			<< ",\"graphicsPsos\":" << Snap.GraphicsPsoCount
			<< ",\"computePsos\":" << Snap.ComputePsoCount
			<< ",\"readyJobs\":" << Snap.ReadyJobCount
			<< ",\"pendingJobs\":" << Snap.PendingJobCount
			<< ",\"failedJobs\":" << Snap.FailedJobCount
			<< ",\"ddcHits\":" << Snap.DdcHitCount
			<< ",\"ddcMisses\":" << Snap.DdcMissCount
			<< ",\"prewarm\":{\"total\":" << Prewarm.Total
			<< ",\"completed\":" << Prewarm.Completed
			<< ",\"failed\":" << Prewarm.Failed << "}"
			<< ",\"jobs\":[";
		for (std::size_t I = 0; I < Snap.Jobs.size(); ++I)
		{
			if (I > 0u) { Out << ','; }
			const auto& J = Snap.Jobs[I];
			Out << "{\"name\":" << QuoteJson(J.DebugName)
				<< ",\"vf\":" << QuoteJson(J.VertexFactoryName)
				<< ",\"pass\":" << QuoteJson(J.PassName)
				<< ",\"state\":" << QuoteJson(MaterialJobStateName(J.StateCode));
			if (!J.Diagnostic.Message.empty())
			{
				Out << ",\"diag\":{\"section\":" << QuoteJson(J.Diagnostic.Section)
					<< ",\"line\":" << J.Diagnostic.Line
					<< ",\"msg\":" << QuoteJson(J.Diagnostic.Message) << '}';
			}
			Out << '}';
		}
		Out << "]}";
		return Out.str();
	}

	std::string BuildAssetJson(bool bIncludeSlots) const
	{
		if (Services == nullptr) { return "{\"available\":false}"; }
		auto Asset = Services->Acquire<IAssetService>();
		if (!Asset) { return "{\"available\":false}"; }

		const FAssetStreamingStats S = Asset->GetStats();
		std::ostringstream Out;
		Out << "{\"available\":true"
			<< ",\"asyncIOActive\":" << (Asset->IsAsyncIOActive() ? "true" : "false")
			<< ",\"registeredAssets\":" << S.RegisteredAssets
			<< ",\"residentAssets\":" << S.ResidentAssets
			<< ",\"inFlightAssetLoads\":" << S.InFlightAssetLoads
			<< ",\"inFlightChunkLoads\":" << S.InFlightChunkLoads
			<< ",\"pendingCompletions\":" << S.PendingCompletions
			<< ",\"residentMemoryBytes\":" << S.ResidentMemoryBytes
			<< ",\"memoryBudgetBytes\":" << S.MemoryBudgetBytes
			<< ",\"totalLoaded\":" << S.TotalAssetsLoaded
			<< ",\"totalFailed\":" << S.TotalAssetsFailed
			<< ",\"totalEvicted\":" << S.TotalAssetsEvicted
			<< ",\"totalChunksStreamed\":" << S.TotalChunksStreamed
			<< ",\"totalBytesReadFromVFS\":" << S.TotalBytesReadFromVFS
			<< ",\"totalBytesDecompressed\":" << S.TotalBytesDecompressed;
		if (bIncludeSlots)
		{
			std::vector<FAssetSlotInspectInfo> Slots;
			Asset->EnumerateLoadedSlots(Slots);
			Out << ",\"slots\":[";
			for (std::size_t I = 0; I < Slots.size(); ++I)
			{
				if (I > 0u) { Out << ','; }
				const auto& Sl = Slots[I];
				Out << "{\"path\":" << QuoteJson(Sl.VirtualPath)
					<< ",\"type\":" << QuoteJson(AssetTypeName(Sl.AssetType))
					<< ",\"state\":" << QuoteJson(AssetLoadStateName(Sl.State))
					<< ",\"refCount\":" << Sl.RefCount
					<< ",\"memoryBytes\":" << Sl.MemoryFootprintBytes
					<< ",\"residentChunks\":" << Sl.ResidentChunkCount;
				if (!Sl.LastError.empty())
				{
					Out << ",\"error\":" << QuoteJson(Sl.LastError);
				}
				Out << '}';
			}
			Out << ']';
		}
		Out << '}';
		return Out.str();
	}

	std::string BuildWorldsIndexJson(bool bIncludeSummaries) const
	{
		std::lock_guard Lock(WorldMutex);
		std::ostringstream Out;
		Out << "{\"worlds\":[";
		bool bFirst = true;
		for (const auto& [Name, W] : Worlds)
		{
			if (!bFirst) { Out << ','; }
			bFirst = false;
			Out << "{\"name\":" << QuoteJson(Name)
				<< ",\"hasEcs\":" << (W.Registry != nullptr ? "true" : "false")
				<< ",\"hasSpatialAccel\":" << (W.SpatialIndex != nullptr ? "true" : "false")
				<< ",\"hasPartition\":" << (W.Partition != nullptr ? "true" : "false");
			if (bIncludeSummaries)
			{
				if (W.Registry != nullptr)
				{
					Out << ",\"entityCount\":" << W.Registry->GetEntityCount()
						<< ",\"archetypeCount\":" << W.Registry->GetArchetypeCount()
						<< ",\"chunkCount\":" << W.Registry->GetChunkCount();
				}
				if (W.Partition != nullptr)
				{
					const FWorldPartitionStats P = W.Partition->GetStats();
					Out << ",\"partition\":{\"cells\":" << P.CellCount
						<< ",\"loading\":" << P.LoadingCount
						<< ",\"loaded\":" << P.LoadedCount
						<< ",\"activated\":" << P.ActivatedCount << '}';
				}
			}
			Out << '}';
		}
		Out << "]}";
		return Out.str();
	}

	FInspectResponse HandleWorldSubquery(const FInspectQuery& Query) const
	{
		if (Query.Path == "/world")
		{
			return MakeJsonResponse(BuildWorldsIndexJson(true));
		}
		// Parse `/world/<worldName>` or `/world/<worldName>/<subsystem>`
		std::string_view Rest = std::string_view(Query.Path).substr(7u); // after "/world/"
		const std::size_t Slash = Rest.find('/');
		const std::string WorldName(Slash == std::string_view::npos ? Rest : Rest.substr(0, Slash));
		const std::string_view Sub = (Slash == std::string_view::npos) ? std::string_view{} : Rest.substr(Slash + 1u);

		FInspectWorldBinding W{};
		{
			std::lock_guard Lock(WorldMutex);
			const auto It = Worlds.find(WorldName);
			if (It == Worlds.end())
			{
				return MakeErrorResponse(404, "World not registered: " + WorldName);
			}
			W = It->second;
		}

		if (Sub.empty())
		{
			std::ostringstream Out;
			Out << "{\"name\":" << QuoteJson(W.Name)
				<< ",\"ecs\":" << (W.Registry ? BuildWorldEcsJson(*W.Registry, Query) : std::string("null"))
				<< ",\"spatial\":" << (W.SpatialIndex ? BuildWorldSpatialJson(*W.SpatialIndex) : std::string("null"))
				<< ",\"partition\":" << (W.Partition ? BuildWorldPartitionJson(*W.Partition, Query) : std::string("null"))
				<< '}';
			return MakeJsonResponse(Out.str());
		}
		if (Sub == "ecs")
		{
			if (!W.Registry) { return MakeErrorResponse(404, "World has no ECS registry"); }
			return MakeJsonResponse(BuildWorldEcsJson(*W.Registry, Query));
		}
		if (Sub == "spatial")
		{
			if (!W.SpatialIndex) { return MakeErrorResponse(404, "World has no SpatialAccel index"); }
			return MakeJsonResponse(BuildWorldSpatialJson(*W.SpatialIndex));
		}
		if (Sub == "partition")
		{
			if (!W.Partition) { return MakeErrorResponse(404, "World has no WorldPartition session"); }
			return MakeJsonResponse(BuildWorldPartitionJson(*W.Partition, Query));
		}
		return MakeErrorResponse(404, "Unknown world sub-topic: " + std::string(Sub));
	}

	std::string BuildWorldEcsJson(const IECSRegistry& Reg, const FInspectQuery& Query) const
	{
		TServiceLease<IReflectRegistry> ReflectLease;
		if (Services != nullptr) { ReflectLease = Services->Acquire<IReflectRegistry>(); }
		const IReflectRegistry* Reflect = ReflectLease ? &*ReflectLease : nullptr;

		// Drill-down: inspect one specific entity (`?entity=<packedOrIndex>&gen=<optional>`)
		if (!Query.GetParam("entity").empty())
		{
			const std::uint64_t RawVal = Query.GetParamU64("entity", 0u);
			const std::uint64_t GenArg = Query.GetParamU64("gen", 0u);
			FEntity Ent = (GenArg > 0u)
				? FEntity{ static_cast<std::uint32_t>(RawVal), static_cast<std::uint32_t>(GenArg) }
				: FEntity::Unpack(RawVal);
			if (!Reg.IsAlive(Ent) && GenArg == 0u && (RawVal >> 32) == 0u)
			{
				// Allow lookup by bare index if generation 1 is alive.
				Ent = FEntity{ static_cast<std::uint32_t>(RawVal), 1u };
			}
			std::ostringstream Out;
			if (!Reg.IsAlive(Ent))
			{
				Out << "{\"alive\":false,\"entityIndex\":" << Ent.Index << ",\"generation\":" << Ent.Generation << '}';
				return Out.str();
			}
			std::vector<const void*> CompTypes;
			(void)Reg.GetEntityComponentTypes(Ent, CompTypes);
			Out << "{\"alive\":true,\"index\":" << Ent.Index
				<< ",\"generation\":" << Ent.Generation
				<< ",\"packed\":" << Ent.Pack()
				<< ",\"partitionGroup\":" << Reg.GetEntityPartitionGroup(Ent)
				<< ",\"components\":{";
			bool bFirst = true;
			for (const void* TypeId : CompTypes)
			{
				FComponentTypeDesc Desc{};
				(void)Reg.GetComponentDescriptorRaw(TypeId, Desc);
				std::string Name = Desc.Name.empty() ? FormatHex64(reinterpret_cast<std::uintptr_t>(TypeId))
					: std::string(Desc.Name);
				FReflectTypeDesc RDesc{};
				if (Reflect != nullptr && Reflect->GetTypeDesc(TypeId, RDesc))
				{
					Name = RDesc.TypeName;
				}
				if (!bFirst) { Out << ','; }
				bFirst = false;
				Out << QuoteJson(Name) << ':';
				const void* DataPtr = (Desc.Size > 0u) ? Reg.GetComponentConstRaw(Ent, TypeId) : nullptr;
				SerializeComponentBlobJson(Reflect, TypeId, Name, DataPtr, Desc.Size, Out);
			}
			Out << "}}";
			return Out.str();
		}

		// Summary + Archetype table + Singletons + optional sample entity list
		std::vector<FComponentTypeDesc> Comps;
		Reg.EnumerateRegisteredComponents(Comps);
		std::vector<FArchetypeInspectInfo> Archs;
		Reg.EnumerateArchetypes(Archs);
		std::vector<const void*> SingletonTypes;
		Reg.EnumerateSingletonTypes(SingletonTypes);

		std::ostringstream Out;
		Out << "{\"name\":" << QuoteJson(Reg.GetName())
			<< ",\"entityCount\":" << Reg.GetEntityCount()
			<< ",\"archetypeCount\":" << Reg.GetArchetypeCount()
			<< ",\"chunkCount\":" << Reg.GetChunkCount()
			<< ",\"currentFrame\":" << Reg.GetCurrentFrame()
			<< ",\"writeVersion\":" << Reg.GetWriteVersion()
			<< ",\"registeredComponents\":[";
		for (std::size_t I = 0; I < Comps.size(); ++I)
		{
			if (I > 0u) { Out << ','; }
			FReflectTypeDesc RDesc{};
			const bool bReflected = (Reflect != nullptr && Reflect->GetTypeDesc(Comps[I].TypeId, RDesc));
			Out << "{\"name\":" << QuoteJson(bReflected ? std::string_view(RDesc.TypeName) : Comps[I].Name)
				<< ",\"size\":" << Comps[I].Size
				<< ",\"reflected\":" << (bReflected ? "true" : "false") << '}';
		}
		Out << "],\"archetypes\":[";
		for (std::size_t I = 0; I < Archs.size(); ++I)
		{
			if (I > 0u) { Out << ','; }
			Out << "{\"id\":" << Archs[I].ArchetypeId
				<< ",\"entities\":" << Archs[I].EntityCount
				<< ",\"chunks\":" << Archs[I].ChunkCount
				<< ",\"capacityPerChunk\":" << Archs[I].ChunkCapacity
				<< ",\"components\":[";
			for (std::size_t C = 0; C < Archs[I].ComponentTypes.size(); ++C)
			{
				if (C > 0u) { Out << ','; }
				const void* TId = Archs[I].ComponentTypes[C];
				FReflectTypeDesc RDesc{};
				if (Reflect != nullptr && Reflect->GetTypeDesc(TId, RDesc))
				{
					Out << QuoteJson(RDesc.TypeName);
				}
				else
				{
					Out << QuoteJson(Reg.GetComponentNameRaw(TId));
				}
			}
			Out << "]}";
		}
		Out << "],\"singletons\":{";
		bool bFirstS = true;
		for (const void* TId : SingletonTypes)
		{
			FComponentTypeDesc Desc{};
			(void)Reg.GetComponentDescriptorRaw(TId, Desc);
			std::string Name = Desc.Name.empty() ? FormatHex64(reinterpret_cast<std::uintptr_t>(TId))
				: std::string(Desc.Name);
			FReflectTypeDesc RDesc{};
			if (Reflect != nullptr && Reflect->GetTypeDesc(TId, RDesc))
			{
				Name = RDesc.TypeName;
			}
			if (!bFirstS) { Out << ','; }
			bFirstS = false;
			Out << QuoteJson(Name) << ':';
			SerializeComponentBlobJson(Reflect, TId, Name, Reg.GetSingletonConstRaw(TId), Desc.Size, Out);
		}
		Out << '}';

		// Optional sample entities (default up to 32 when `?limit=N` is passed, or 0 for pure summary)
		const std::size_t Limit = static_cast<std::size_t>(Query.GetParamU64("limit", 0u));
		if (Limit > 0u)
		{
			FEntityQueryDesc QDesc{};
			QDesc.bIncludeInactive = Query.GetParamBool("includeInactive", true);
			std::vector<FEntityChunkView> Chunks;
			Reg.QueryChunksConstRaw(QDesc, Chunks);
			Out << ",\"entities\":[";
			std::size_t Emitted = 0u;
			for (const FEntityChunkView& Ch : Chunks)
			{
				for (const FEntity E : Ch.GetEntities())
				{
					if (Emitted >= Limit) { break; }
					if (Emitted > 0u) { Out << ','; }
					Out << "{\"index\":" << E.Index << ",\"gen\":" << E.Generation
						<< ",\"packed\":" << E.Pack()
						<< ",\"archetype\":" << Ch.ArchetypeId
						<< ",\"active\":" << (Ch.bActive ? "true" : "false") << '}';
					++Emitted;
				}
				if (Emitted >= Limit) { break; }
			}
			Out << ']';
		}

		Out << '}';
		return Out.str();
	}

	std::string BuildWorldSpatialJson(const ISpatialIndex& Spatial) const
	{
		const FSpatialIndexStats S = Spatial.GetStats();
		std::ostringstream Out;
		Out << "{\"name\":" << QuoteJson(Spatial.GetName())
			<< ",\"dimension\":" << static_cast<unsigned>(Spatial.GetDimension())
			<< ",\"liveCount\":" << S.LiveCount
			<< ",\"internalNodeCount\":" << S.InternalNodeCount
			<< ",\"maxDepth\":" << S.MaxDepth
			<< ",\"updatesSkippedByLoose\":" << S.UpdatesSkippedByLoose
			<< ",\"structuralUpdates\":" << S.StructuralUpdates
			<< ",\"originShifts\":" << S.OriginShifts
			<< '}';
		return Out.str();
	}

	std::string BuildWorldPartitionJson(const IWorldPartitionSession& Part, const FInspectQuery& Query) const
	{
		const FWorldPartitionStats S = Part.GetStats();
		std::vector<FDataLayerInspectInfo> Layers;
		Part.EnumerateDataLayers(Layers);
		std::vector<FCellInspectInfo> Cells;
		const bool bNonUnloadedOnly = Query.GetParamBool("activeOnly", true);
		Part.EnumerateCells(Cells, bNonUnloadedOnly);

		std::ostringstream Out;
		Out << "{\"name\":" << QuoteJson(Part.GetName())
			<< ",\"stats\":{\"grids\":" << S.GridCount
			<< ",\"cells\":" << S.CellCount
			<< ",\"unloaded\":" << S.UnloadedCount
			<< ",\"loading\":" << S.LoadingCount
			<< ",\"loaded\":" << S.LoadedCount
			<< ",\"activated\":" << S.ActivatedCount
			<< ",\"pending\":" << S.PendingCount
			<< ",\"updates\":" << S.UpdateCount
			<< ",\"hlodProxies\":" << S.HlodProxyCellCount
			<< ",\"hlodActive\":" << S.HlodProxyActivatedCount << "}"
			<< ",\"dataLayers\":[";
		for (std::size_t I = 0; I < Layers.size(); ++I)
		{
			if (I > 0u) { Out << ','; }
			Out << "{\"name\":" << QuoteJson(Layers[I].Name)
				<< ",\"bit\":" << Layers[I].LayerBit
				<< ",\"local\":" << QuoteJson(DataLayerStateName(Layers[I].LocalState))
				<< ",\"effective\":" << QuoteJson(DataLayerStateName(Layers[I].EffectiveState)) << '}';
		}
		Out << "],\"cells\":[";
		const std::size_t Cap = std::min<std::size_t>(Cells.size(), 256u);
		for (std::size_t I = 0; I < Cap; ++I)
		{
			if (I > 0u) { Out << ','; }
			const FCellInspectInfo& C = Cells[I];
			Out << "{\"grid\":" << C.Key.GridIndex
				<< ",\"level\":" << C.Key.Level
				<< ",\"coord\":[" << C.Key.CoordX << ',' << C.Key.CoordY << ',' << C.Key.CoordZ << ']'
				<< ",\"state\":" << QuoteJson(CellStateName(C.StateType))
				<< ",\"loadGen\":" << C.LoadGeneration
				<< ",\"hlodProxy\":" << (C.bHlodProxy ? "true" : "false")
				<< ",\"dataLayerMask\":" << C.DataLayerMask << '}';
		}
		Out << "]}";
		return Out.str();
	}

	std::string BuildAppInputJson() const
	{
		if (Services == nullptr) { return "{\"available\":false}"; }
		auto Input = Services->Acquire<IInputService>();
		if (!Input) { return "{\"available\":false}"; }
		const auto Events = Input->GetFrameEvents();
		std::ostringstream Out;
		Out << "{\"available\":true,\"frameEventCount\":" << Events.size() << ",\"events\":[";
		for (std::size_t I = 0; I < Events.size(); ++I)
		{
			if (I > 0u) { Out << ','; }
			const FInputActionState& Ev = Events[I];
			Out << "{\"actionId\":" << Ev.ActionId
				<< ",\"event\":" << static_cast<unsigned>(Ev.EventType)
				<< ",\"active\":" << (Ev.bActive ? "true" : "false")
				<< ",\"elapsedSec\":" << FormatJsonDouble(Ev.ElapsedSeconds)
				<< ",\"value\":[" << FormatJsonDouble(Ev.Value.X) << ','
				<< FormatJsonDouble(Ev.Value.Y) << ','
				<< FormatJsonDouble(Ev.Value.Z) << "]}";
		}
		Out << "]}";
		return Out.str();
	}

	std::string BuildAppUiJson(std::string_view World, std::string_view Scope) const
    {
		std::vector<FUIViewInfo> Views;
		std::size_t Count = 0;
		{
			// Keep the binding alive through the copy, never retain a world pointer.
			std::lock_guard Lock(WorldMutex);
			const auto It = Worlds.find(std::string(World));
			if (It == Worlds.end() || !It->second.UI) return "{\"available\":false}";
			Count = It->second.UI->ReadViews(Scope, Views);
		}
		std::ostringstream Out;
		Out << "{\"available\":true,\"totalViewCount\":" << Count
			<< ",\"scope\":" << QuoteJson(Scope)
			<< ",\"visibleViews\":[";
		for (std::size_t I = 0; I < Views.size(); ++I)
		{
			if (I > 0u) { Out << ','; }
			Out << "{\"id\":" << QuoteJson(Views[I].Id)
				<< ",\"title\":" << QuoteJson(Views[I].Title)
				<< ",\"visible\":true"
				<< ",\"rootNodeCount\":" << Views[I].RootNodeCount
				<< ",\"focusedNode\":" << QuoteJson(Views[I].FocusedNode) << '}';
		}
		Out << "]}";
		return Out.str();
	}

	void RegisterBuiltInTopics()
	{
		(void)RegisterTopic(
			FInspectTopicDesc{ "/topics", "List all registered inspect topic prefixes and affinities",
				EInspectThreadAffinity::AnyThread },
			[this](const FInspectQuery&) -> FInspectResponse
			{
				std::vector<FInspectTopicDesc> List;
				// Note: TopicMutex is already held by DispatchQuery; iterate Topics directly.
				List.reserve(Topics.size());
				for (const auto& [K, E] : Topics) { List.push_back(E.Desc); }
				std::sort(List.begin(), List.end(),
					[](const FInspectTopicDesc& A, const FInspectTopicDesc& B)
					{
						return A.PathPrefix < B.PathPrefix;
					});
				std::ostringstream Out;
				Out << "{\"topics\":[";
				for (std::size_t I = 0; I < List.size(); ++I)
				{
					if (I > 0u) { Out << ','; }
					Out << "{\"path\":" << QuoteJson(List[I].PathPrefix)
						<< ",\"affinity\":" << QuoteJson(List[I].Affinity == EInspectThreadAffinity::AnyThread ? "AnyThread" : "MainThread")
						<< ",\"desc\":" << QuoteJson(List[I].Description) << '}';
				}
				Out << "]}";
				return MakeJsonResponse(Out.str());
			});

		(void)RegisterTopic(
			FInspectTopicDesc{ "/runtime/overview", "OS/CPU/RSS memory, installed modules, frame counter",
				EInspectThreadAffinity::MainThread },
			[this](const FInspectQuery&) -> FInspectResponse
			{
				return MakeJsonResponse(BuildRuntimeOverviewJson());
			});

		(void)RegisterTopic(
			FInspectTopicDesc{ "/runtime/logs", "Recent structured logs (?afterSeq=0&limit=100)",
				EInspectThreadAffinity::AnyThread },
			[this](const FInspectQuery& Q) -> FInspectResponse
			{
				const std::uint64_t After = Q.GetParamU64("afterSeq", 0u);
				const std::size_t   Limit = static_cast<std::size_t>(Q.GetParamU64("limit", 100u));
				return MakeJsonResponse(BuildLogsJson(After, Limit));
			});

		(void)RegisterTopic(
			FInspectTopicDesc{ "/profile/summary", "P50/P95/P99 frame & GPU ms, Top hotspots, critical paths, spikes (?window=60)",
				EInspectThreadAffinity::AnyThread },
			[this](const FInspectQuery& Q) -> FInspectResponse
			{
				return MakeJsonResponse(BuildProfileSummaryJson(static_cast<std::size_t>(Q.GetParamU64("window", 60u))));
			});

		(void)RegisterTopic(
			FInspectTopicDesc{ "/profile/frame", "Detailed spans & critical path for one frame (/profile/frame/<num> or ?frame=0)",
				EInspectThreadAffinity::AnyThread },
			[this](const FInspectQuery& Q) -> FInspectResponse
			{
				std::uint64_t Frame = Q.GetParamU64("frame", 0u);
				const std::string_view Prefix = "/profile/frame/";
				if (Frame == 0u && Q.Path.size() > Prefix.size()
					&& Q.Path.compare(0, Prefix.size(), Prefix) == 0)
				{
					try { Frame = std::stoull(Q.Path.substr(Prefix.size())); }
					catch (...) {}
				}
				return MakeJsonResponse(BuildProfileFrameJson(Frame));
			});

		(void)RegisterTopic(
			FInspectTopicDesc{ "/profile/export", "Export unified CPU+ThreadedServer+GPU Chrome Trace JSON (?out=<path>)",
				EInspectThreadAffinity::AnyThread },
			[this](const FInspectQuery& Q) -> FInspectResponse
			{
				const std::string_view OutPath = Q.GetParam("out");
				if (!OutPath.empty())
				{
					const bool bOk = WriteUnifiedChromeTraceFile(std::filesystem::path(std::string(OutPath)));
					if (!bOk) { return MakeErrorResponse(500, "Failed to write Chrome Trace file"); }
					return MakeJsonResponse("{\"ok\":true,\"path\":" + QuoteJson(OutPath) + "}");
				}
				return MakeJsonResponse(ExportUnifiedChromeTraceJson(Q.GetParamU64("minFrame", 0u)));
			});

		(void)RegisterTopic(
			FInspectTopicDesc{ "/render/rhi", "RHI capabilities, live resource ledger, deferred destroys, validation messages",
				EInspectThreadAffinity::MainThread },
			[this](const FInspectQuery&) -> FInspectResponse
			{
				return MakeJsonResponse(BuildRhiJson());
			});

		(void)RegisterTopic(
			FInspectTopicDesc{ "/render/rdg", "Last compiled RDG DAG (passes, culling, dependencies, barriers, aliasing, GPU timings)",
				EInspectThreadAffinity::MainThread },
			[this](const FInspectQuery&) -> FInspectResponse
			{
				return MakeJsonResponse(BuildRdgJson());
			});

		(void)RegisterTopic(
			FInspectTopicDesc{ "/render/rdg/rt", "Readback named render target pixel health + optional PNG (/render/rdg/rt/<name>?out=...)",
				EInspectThreadAffinity::MainThread },
			[this](const FInspectQuery& Q) -> FInspectResponse
			{
				return HandleRdgRenderTargetCapture(Q);
			});

		(void)RegisterTopic(
			FInspectTopicDesc{ "/render/material", "Materials, instances, PSO counts, shader jobs & compile diagnostics",
				EInspectThreadAffinity::AnyThread },
			[this](const FInspectQuery&) -> FInspectResponse
			{
				return MakeJsonResponse(BuildMaterialJson());
			});

		(void)RegisterTopic(
			FInspectTopicDesc{ "/asset/streaming", "Asset streaming stats, memory budget, and live/loading/failed slots",
				EInspectThreadAffinity::AnyThread },
			[this](const FInspectQuery& Q) -> FInspectResponse
			{
				return MakeJsonResponse(BuildAssetJson(Q.GetParamBool("slots", true)));
			});

		(void)RegisterTopic(
			FInspectTopicDesc{ "/world", "Gameplay worlds directory & ECS/SpatialAccel/WorldPartition drill-down (/world/<name>/ecs|spatial|partition)",
				EInspectThreadAffinity::MainThread },
			[this](const FInspectQuery& Q) -> FInspectResponse
			{
				return HandleWorldSubquery(Q);
			});

		(void)RegisterTopic(
			FInspectTopicDesc{ "/app/input", "Last-tick Input Action states & active events",
				EInspectThreadAffinity::MainThread },
			[this](const FInspectQuery&) -> FInspectResponse
			{
				return MakeJsonResponse(BuildAppInputJson());
			});

		(void)RegisterTopic(
			FInspectTopicDesc{ "/app/ui", "Visible views of a registered UI (?world=...&scope=...)",
				EInspectThreadAffinity::AnyThread },
			[this](const FInspectQuery& Q) -> FInspectResponse
			{
				return MakeJsonResponse(BuildAppUiJson(Q.GetParam("world"), Q.GetParam("scope")));
			});

		(void)RegisterTopic(
			FInspectTopicDesc{ "/snapshot/dump", "Write a full FlightRecorder JSON snapshot (?out=<path>)",
				EInspectThreadAffinity::MainThread },
			[this](const FInspectQuery& Q) -> FInspectResponse
			{
				std::filesystem::path Dest;
				if (!Q.GetParam("out").empty())
				{
					Dest = std::filesystem::path(std::string(Q.GetParam("out")));
				}
				else
				{
					std::lock_guard Lock(StateMutex);
					const auto Base = !Config.OutputDirectory.empty() ? Config.OutputDirectory : ActiveIpcDirectory;
					if (Base.empty())
					{
						return MakeErrorResponse(400, "Specify ?out=<path> or configure OutputDirectory");
					}
					Dest = Base / ("snapshot_frame_"
						+ std::to_string(CurrentFrameNumber.load(std::memory_order_acquire)) + ".json");
				}
				std::string Err;
				if (!WriteFlightRecorderSnapshot(Dest, &Err))
				{
					return MakeErrorResponse(500, Err);
				}
				return MakeJsonResponse("{\"ok\":true,\"path\":" + QuoteJson(Dest.generic_string()) + "}");
			});
	}

	// ── Members ──────────────────────────────────────────────────────────────────────────────

	FServiceRegistry*      Services    = nullptr;
	const FModuleManager*  Modules     = nullptr;
	bool                   bRegistered = false;
	std::thread::id        MainThreadId{};

	mutable std::mutex     StateMutex;
	FInspectConfig         Config{};
	std::filesystem::path  ActiveIpcDirectory;

	std::atomic<bool>          bStopping{ false };
	std::atomic<bool>          bProfilingEnabled{ true };
	std::atomic<std::uint64_t> CurrentFrameNumber{ 1u };
	std::atomic<std::uint64_t> LastGpuGraph{ 0 };
	std::atomic<std::int64_t>  FrameStartUs{ 0 };

	mutable std::mutex                                 TopicMutex;
	std::unordered_map<std::string, FTopicEntry>       Topics;

	mutable std::mutex                                 WorldMutex;
	std::unordered_map<std::string, FInspectWorldBinding> Worlds;

	mutable std::mutex                                 ProfileMutex;
	std::deque<FInspectSpanRecord>                     SpanRing;
	std::deque<FTaskEdgeRecord>                        EdgeRing;
	std::deque<FInspectCounterRecord>                  CounterRing;
	std::deque<FInspectFrameSummary>                   FrameRing;
	std::deque<FInspectFrameSummary>                   SpikeRing;
	std::unordered_map<std::uint64_t, std::uint64_t>   TaskNodeFrameMap;

	std::unique_ptr<TMailbox<std::shared_ptr<FPendingMainThreadQuery>>> MainThreadMailbox;
	std::unique_ptr<FThreadedServer>                                    IpcServer;
	std::mutex                                         IpcStopMutex;
	std::condition_variable                            IpcStopCv;
	std::atomic<bool>                                  bIpcServerRunning{ false };
	std::atomic<bool>                                  bIpcLoopActive{ false };
	std::atomic<bool>                                  bIpcStopped{ true };
};

constexpr const char* KInspectDeps[] = { nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FInspectModule, MAHO_LOGICAL_MODULE_NAME, KInspectDeps)
