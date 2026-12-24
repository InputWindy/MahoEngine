// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Build-time replacement test verifying `OVERRIDES Inspect=AlternativeInspectProvider` (R1-4).
#include <Core/Diagnostics/Assertion.h>
#include <EntryPoint.h>
#include <Inspect/IInspect.h>

#include <cstdio>

namespace
{

class FInspectReplacementTestApp final : public Maho::FEngineBase
{
protected:
	int OnRun() override
	{
		auto Inspect = Maho::GetInspectService();
		MAHO_VERIFY(Inspect);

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
