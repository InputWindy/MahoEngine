// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Alternative `Inspect` module implementation verifying R1-4 build-time plugin replacement
///        (`OVERRIDES Inspect=AlternativeInspectProvider`) without modifying consumers.
#include <Core/Module/Module.h>
#include <Inspect/IInspect.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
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
		Cfg = InConfig;
		return true;
	}

	Maho::FInspectConfig GetConfig() const override
	{
		std::lock_guard Lock(Mutex);
		return Cfg;
	}

	std::size_t PumpMainThread(std::size_t) override { return 0; }

	bool RegisterTopic(const Maho::FInspectTopicDesc& Desc, Maho::FInspectTopicHandler Handler) override
	{
		std::lock_guard Lock(Mutex);
		Handlers[Desc.PathPrefix] = std::move(Handler);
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
		std::lock_guard Lock(Mutex);
		const auto It = Handlers.find(Request.Path);
		if (It != Handlers.end() && It->second)
		{
			return It->second(Request);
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
	void MarkFrameEnd(std::uint64_t Frame) override { CurFrame.store(Frame + 1u); }
	std::uint64_t GetCurrentFrameNumber() const noexcept override { return CurFrame.load(); }
	void CopyRecentFrameSummaries(std::size_t, std::vector<Maho::FInspectFrameSummary>& Out) const override { Out.clear(); }
	void CopySpikeSummaries(std::vector<Maho::FInspectFrameSummary>& Out) const override { Out.clear(); }
	void ClearProfileHistory() override {}

	bool WriteFlightRecorderSnapshot(const std::filesystem::path&, std::string*) override { return true; }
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
	mutable std::mutex Mutex;
	Maho::FInspectConfig Cfg{};
	std::unordered_map<std::string, Maho::FInspectTopicHandler> Handlers;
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
