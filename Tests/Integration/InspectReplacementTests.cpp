// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Build-time replacement test verifying `OVERRIDES Inspect=AlternativeInspectProvider` (R1-4).
#include <Core/Diagnostics/Assertion.h>
#include <EntryPoint.h>
#include <Inspect/IInspect.h>
#include <Runtime/Async/ThreadedServer.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

namespace
{

class FInspectReplacementTestApp final : public Maho::FEngineBase
{
protected:
	int OnRun() override
	{
		auto Inspect = Maho::GetInspectService();
		MAHO_VERIFY(Inspect);
		Inspect->MarkFrameEnd(7);
		const auto Driver = std::this_thread::get_id();
		unsigned DriverCalls = 0;
		MAHO_VERIFY(Inspect->RegisterTopic({"/custom/driver", "Driver", Maho::EInspectThreadAffinity::MainThread},
			[&](const Maho::FInspectQuery&)
			{
				MAHO_VERIFY(std::this_thread::get_id() == Driver);
				++DriverCalls;
				Maho::FInspectResponse Reply{};
				Reply.bOk = true;
				return Reply;
			}));
		Maho::FThreadedServer Worker("InspectReplacement");
		MAHO_VERIFY(Worker.Initialize());
		Maho::FInspectResponse Posted{};
		std::atomic<bool> Finished{false};
		MAHO_VERIFY(Worker.TryPost([&]
		{
			Posted = Inspect->QueryPath("/custom/driver");
			Finished.store(true, std::memory_order_release);
		}));
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		std::size_t Pumped = 0;
		while (!Finished.load(std::memory_order_acquire))
		{
			MAHO_VERIFY(std::chrono::steady_clock::now() < Deadline);
			Pumped += Inspect->PumpMainThread(1);
			std::this_thread::yield();
		}
		MAHO_VERIFY(Pumped == 1 && Posted.bOk && DriverCalls == 1);

		// Synchronous Invoke deliberately leaves the driver unable to pump.
		auto Config = Inspect->GetConfig();
		Config.MainThreadQueryTimeoutMs = 25;
		MAHO_VERIFY(Inspect->Configure(Config));
		MAHO_VERIFY(Worker.Invoke([&]
		{
			Inspect->MarkFrameEnd(42);
			std::string Error;
			const auto Reply = Inspect->QueryPath("/custom/driver");
			return !Reply.bOk && Reply.StatusCode == 504
				&& !Inspect->WriteFlightRecorderSnapshot("off_thread.json", &Error) && !Error.empty();
		}));
		Worker.Shutdown();
		MAHO_VERIFY(Inspect->GetCurrentFrameNumber() == 8 && Inspect->PumpMainThread() == 0 && DriverCalls == 1);
		MAHO_VERIFY(Inspect->QueryPath("/custom/driver").bOk && DriverCalls == 2);
		MAHO_VERIFY(Inspect->UnregisterTopic("/custom/driver"));

		const auto Res = Inspect->QueryPath("/runtime/overview");
		MAHO_VERIFY(Res.bOk);
		MAHO_VERIFY(Res.PayloadJson.find("AlternativeInspectProvider") != std::string::npos);

		bool bCustomCalled = false;
		MAHO_VERIFY(Inspect->RegisterTopic(
			Maho::FInspectTopicDesc{ "/custom/ping", "Ping", Maho::EInspectThreadAffinity::AnyThread },
			[&bCustomCalled](const Maho::FInspectQuery&)
			{
				bCustomCalled = true;
				Maho::FInspectResponse R{};
				R.bOk = true;
				R.PayloadJson = "{\"pong\":true}";
				return R;
			}));
		const auto CustomRes = Inspect->QueryPath("/custom/ping");
		MAHO_VERIFY(bCustomCalled && CustomRes.bOk && CustomRes.PayloadJson.find("pong") != std::string::npos);
		MAHO_VERIFY(Inspect->UnregisterTopic("/custom/ping"));

		std::printf("[InspectReplacementTests] PASS\n");
		return 0;
	}
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FInspectReplacementTestApp)
