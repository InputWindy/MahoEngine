// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Alternative `Inspect` module implementation verifying R1-4 build-time plugin replacement
///        (`OVERRIDES Inspect=AlternativeInspectProvider`) without modifying consumers.
#include <Core/Module/Module.h>
#include <Inspect/IInspect.h>
#include <Runtime/Async/EventChannel.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace
{

class FAlternativeInspectService final : public Maho::IInspectService
{
public:
	bool Configure(const Maho::FInspectConfig& InConfig) override
	{
		std::lock_guard Lock(Mutex);
		if (Stopping.load()) return false;
		Cfg = InConfig;
		if (!Cfg.MainThreadQueryTimeoutMs) Cfg.MainThreadQueryTimeoutMs = 2000;
		return true;
	}

	Maho::FInspectConfig GetConfig() const override
	{
		std::lock_guard Lock(Mutex);
		return Cfg;
	}

	void Stop() noexcept
	{
		Stopping.store(true);
		// Dropping the promises wakes waiting callers even if the async owner
		// has already closed the mailbox.
		Inbox.Clear();
	}

	std::size_t PumpMainThread(std::size_t MaxQueries) override
	{
		if (Stopping.load() || std::this_thread::get_id() != MainThreadId) return 0;
		std::vector<FPending> Batch;
		Inbox.Drain(Batch);
		std::size_t Executed = 0;
		for (auto& Item : Batch)
		{
			auto Request = Item.Request.lock();
			if (!Request) continue; // The caller timed out before dispatch.
			if (MaxQueries && Executed >= MaxQueries)
			{
				Inbox.Push(std::move(Item));
				continue;
			}
			Item.Reply.set_value(Query(*Request));
			++Executed;
		}
		return Executed;
	}

	bool RegisterTopic(const Maho::FInspectTopicDesc& Desc, Maho::FInspectTopicHandler Handler) override
	{
		std::lock_guard Lock(Mutex);
		if (Stopping.load() || !Handler || Desc.PathPrefix.empty()) return false;
		Handlers.insert_or_assign(Desc.PathPrefix, FEntry{Desc.Affinity, std::move(Handler)});
		return true;
	}

	bool UnregisterTopic(std::string_view PathPrefix) override
	{
		std::lock_guard Lock(Mutex);
		return Handlers.erase(std::string(PathPrefix)) > 0u;
	}

	void ListTopics(std::vector<Maho::FInspectTopicDesc>& OutTopics) const override
	{
		OutTopics.clear();
		OutTopics.push_back(Maho::FInspectTopicDesc{ "/alt", "Alternative provider marker",
			Maho::EInspectThreadAffinity::AnyThread });
	}

	Maho::FInspectResponse Query(const Maho::FInspectQuery& Request) override
	{
		std::unique_lock Lock(Mutex);
		if (Stopping.load()) return Failure(503, "Inspect is stopping");
		const auto It = Handlers.find(Request.Path);
		const bool NeedsDriver = It != Handlers.end()
			? It->second.Affinity == Maho::EInspectThreadAffinity::MainThread
			: Request.Path == "/runtime/overview" || Request.Path == "/render/rhi";
		if (NeedsDriver && std::this_thread::get_id() != MainThreadId)
		{
			const auto Timeout = std::chrono::milliseconds(Cfg.MainThreadQueryTimeoutMs);
			Lock.unlock();
			auto Waiting = std::make_shared<const Maho::FInspectQuery>(Request);
			FPending Item{Waiting, {}};
			auto Reply = Item.Reply.get_future();
			Inbox.Push(std::move(Item));
			if (Stopping.load())
			{
				Inbox.Clear(); // Stop may have drained before our push.
				return Failure(503, "Inspect is stopping");
			}
			if (Reply.wait_for(Timeout) != std::future_status::ready)
				return Failure(504, "Inspect main-thread query timed out");
			try { return Reply.get(); }
			catch (const std::future_error&) { return Failure(503, "Inspect mailbox closed"); }
		}
		if (It != Handlers.end())
		{
			try { return It->second.Handler(Request); }
			catch (...) { return Failure(500, "Inspect handler failed"); }
		}
		Maho::FInspectResponse R{};
		R.bOk         = true;
		R.StatusCode  = 200;
		R.PayloadJson = "{\"provider\":\"AlternativeInspectProvider\",\"path\":\"" + Request.Path + "\"}";
		return R;
	}

	Maho::FInspectResponse QueryPath(std::string_view UriPath, std::string_view BodyJson) override
	{
		Maho::FInspectQuery Q{};
		Q.Path.assign(UriPath.data(), UriPath.size());
		Q.BodyJson.assign(BodyJson.data(), BodyJson.size());
		return Query(Q);
	}

	bool RegisterWorld(const Maho::FInspectWorldBinding&) override { return true; }
	bool UnregisterWorld(std::string_view) override { return true; }

	void SetProfilingEnabled(bool bIn) noexcept override { bProf.store(bIn); }
	bool IsProfilingEnabled() const noexcept override { return bProf.load(); }
	void RecordScope(std::string_view, std::string_view, std::int64_t, std::int64_t,
		Maho::EInspectSpanLane, std::uint32_t) noexcept override {}
	void RecordCounter(std::string_view, std::string_view, double) noexcept override {}
	void MarkFrameEnd(std::uint64_t Frame) override
	{
		if (std::this_thread::get_id() == MainThreadId) CurFrame.store(Frame + 1u);
	}
	std::uint64_t GetCurrentFrameNumber() const noexcept override { return CurFrame.load(); }
	void CopyRecentFrameSummaries(std::size_t, std::vector<Maho::FInspectFrameSummary>& Out) const override { Out.clear(); }
	void CopySpikeSummaries(std::vector<Maho::FInspectFrameSummary>& Out) const override { Out.clear(); }
	void ClearProfileHistory() override {}

	bool WriteFlightRecorderSnapshot(const std::filesystem::path&, std::string* OutError) override
	{
		if (std::this_thread::get_id() == MainThreadId) return true;
		if (OutError) *OutError = "FlightRecorder snapshot requires the main thread";
		return false;
	}
	std::string ExportUnifiedChromeTraceJson(std::uint64_t) const override { return "{\"traceEvents\":[]}"; }
	bool WriteUnifiedChromeTraceFile(const std::filesystem::path&) const override { return true; }
	bool AnalyzeAndWriteRgba8Png(std::uint32_t, std::uint32_t, const std::byte*, std::size_t,
		const std::filesystem::path&, Maho::FInspectPixelHealth& OutHealth) const override
	{
		OutHealth = {};
		return true;
	}

	bool IsLiveIpcActive() const noexcept override { return false; }
	std::filesystem::path GetLiveIpcDirectory() const override { return {}; }

private:
	static Maho::FInspectResponse Failure(int Status, const char* Message)
	{
		Maho::FInspectResponse Reply{};
		Reply.StatusCode = Status;
		Reply.Error = Message;
		return Reply;
	}
	struct FPending
	{
		std::weak_ptr<const Maho::FInspectQuery> Request;
		std::promise<Maho::FInspectResponse> Reply;
	};
	Maho::TMailbox<FPending> Inbox{MAHO_LOGICAL_MODULE_NAME};
	std::atomic<bool> Stopping{false};
	const std::thread::id MainThreadId = std::this_thread::get_id();
	mutable std::mutex Mutex;
	Maho::FInspectConfig Cfg{};
	struct FEntry
	{
		Maho::EInspectThreadAffinity Affinity;
		Maho::FInspectTopicHandler Handler;
	};
	std::unordered_map<std::string, FEntry> Handlers;
	std::atomic<bool> bProf{ true };
	std::atomic<std::uint64_t> CurFrame{ 1u };
};

class FAlternativeInspectModule final : public Maho::IModule
{
public:
	bool Startup(Maho::FModuleContext& Context) override
	{
		Services = &Context.Services;
		Service  = std::make_unique<FAlternativeInspectService>();
		return Services->Register<Maho::IInspectService>(Service.get());
	}

	void RequestStop(Maho::FModuleContext&) noexcept override
	{
		if (Service) Service->Stop();
	}

	void Shutdown(Maho::FModuleContext&) noexcept override
	{
		if (Services && Service)
		{
			(void)Services->Unregister<Maho::IInspectService>(Service.get());
		}
		Service.reset();
		Services = nullptr;
	}

private:
	Maho::FServiceRegistry*                     Services = nullptr;
	std::unique_ptr<FAlternativeInspectService> Service;
};

constexpr const char* KAltInspectDeps[] = { nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FAlternativeInspectModule, MAHO_LOGICAL_MODULE_NAME, KAltInspectDeps)
