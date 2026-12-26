// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Comprehensive E2E Integration Suite for the Agent-First Observability Plugin (`Plugins/Inspect`):
///   1. Option-A Runtime `FTaskTrace` observers: `FTaskGraph` DAG edges + `FThreadedServer` tasks captured
///      into bounded ring buffers without enabling unbounded `FTaskTrace` vectors.
///   2. Main-thread `MAHO_INSPECT_SCOPE`, counters, frame summaries, Critical Path calculation,
///      P50/P95/P99 aggregation, and automatic Spike capture + FlightRecorder dump.
///   3. ECS <-> Reflect field-level entity & singleton JSON introspection + unreflected fallback,
///      plus Scene graph & WorldPartition DataLayer/Cell introspection.
///   4. RHI resource ledger + RDG compiled DAG (passes, culling, barriers, aliasing, GPU timings) +
///      named RT pixel-health & standards-compliant PNG capture + Material + Asset streaming inspection.
///   5. Live file-mailbox IPC on `FThreadedServer("InspectIPC")` handling both `AnyThread` and
///      `MainThread` (`TMailbox` -> `PumpMainThread()`) queries concurrently, followed by clean shutdown.
#include <Asset/IAsset.h>
#include <Core/Diagnostics/Assertion.h>
#include <ECS/IECS.h>
#include <ECS/IECSRegistryFactory.h>
#include <EntryPoint.h>
#include <Inspect/IInspect.h>
#include <Log/ILog.h>
#include <Material/IMaterial.h>
#include <RDG/IRDG.h>
#include <RHI/IRHI.h>
#include <Reflect/IReflect.h>
#include <Runtime/Async/ThreadedServer.h>
#include <SpatialAccel/ISpatialAccel.h>
#include <WorldPartition/IWorldPartition.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{

using namespace Maho;

struct FTestHealthComponent
{
	float        CurrentHp = 100.0f;
	float        MaxHp     = 100.0f;
	std::int32_t TeamId    = 1;
	bool         bAlive    = true;
};

struct FTestUnreflectedBlob
{
	std::uint32_t Magic = 0x12345678u;
	std::uint32_t Flags = 0xCAFEBABEu;
};

struct FTestWorldClockSingleton
{
	double   ElapsedSeconds = 12.5;
	std::int32_t DayIndex   = 3;
};

[[nodiscard]] std::string ReadWholeFile(const std::filesystem::path& P)
{
	std::ifstream In(P, std::ios::binary);
	if (!In) { return {}; }
	std::ostringstream Ss;
	Ss << In.rdbuf();
	return Ss.str();
}

// These counter objects contain only unsigned integer fields. Keep checks
// scoped to their object since compile and service statistics share names.
std::string_view CounterObject(std::string_view Json, std::string_view Key)
{
	const auto Begin = Json.find(Key);
	MAHO_VERIFY(Begin != std::string_view::npos);
	Json.remove_prefix(Begin + Key.size());
	const auto End = Json.find('}');
	MAHO_VERIFY(End != std::string_view::npos);
	return Json.substr(0, End + 1);
}

void CheckCounter(std::string_view Object, std::string_view Name, std::uint64_t Value)
{
	const auto Expected = "\"" + std::string(Name) + "\":" + std::to_string(Value);
	const auto Pos = Object.find(Expected);
	MAHO_VERIFY(Pos != std::string_view::npos);
	const auto End = Pos + Expected.size();
	MAHO_VERIFY(End < Object.size() && (Object[End] == ',' || Object[End] == '}'));
}

void CheckTransientCounters(std::string_view Object, const auto& Stats)
{
	CheckCounter(Object, "textureCreates", Stats.TextureCreates);
	CheckCounter(Object, "textureReuses", Stats.TextureReuses);
	CheckCounter(Object, "textureDestroys", Stats.TextureDestroys);
	CheckCounter(Object, "bufferCreates", Stats.BufferCreates);
	CheckCounter(Object, "bufferReuses", Stats.BufferReuses);
	CheckCounter(Object, "bufferDestroys", Stats.BufferDestroys);
	CheckCounter(Object, "heapCreates", Stats.HeapCreates);
	CheckCounter(Object, "heapReuses", Stats.HeapReuses);
	CheckCounter(Object, "heapDestroys", Stats.HeapDestroys);
}

void VerifySharedCapture(FTaskSystem& Tasks, IRDGService& Rdg, IRHI& Rhi, IInspectService& Inspect, FRHITextureDesc Desc)
{
	using State = ERHITextureState;
	constexpr auto Name = "SharedCapture";
	constexpr auto Shared = ERDGTargetStorage::Shared;
	Desc.Usage = Desc.Usage | ERHITextureUsage::TransferDst;
	MAHO_VERIFY(Rdg.CreateOrResizeRenderTarget(Name, Desc, Shared));
	const auto Capture = [&] { return Inspect.QueryPath("/render/rdg/rt/SharedCapture?savePng=false"); };
	MAHO_VERIFY(!Capture().bOk); // No accepted state for this generation.

	const auto Draw = [&](State Final, bool Fail = false)
	{
		FRDGBuilder Graph(Rdg);
		const auto Target = Graph.ImportRenderTarget(Name);
		MAHO_VERIFY(Target.IsValid());
		MAHO_VERIFY(Graph.AddPass("Capture.Clear", [=](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			if (!Pass.WriteTexture(Target)) return {};
			return [=](const FRDGPassContext& Context)
			{
				if (Fail) throw std::runtime_error("intentional capture recording failure");
				FRHIRenderingColorAttachment Color{};
				Color.Texture = Context.GetRHITexture(Target);
				Color.LoadOp = ERHILoadOp::Clear;
				Color.StoreOp = ERHIStoreOp::Store;
				Color.ClearValue = FRHIClearColor{1.f, 0.f, 0.f, 1.f};
				FRHIRenderingInfo Info{};
				Info.RenderArea = FRHIExtent2D{Desc.Width, Desc.Height};
				Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&Color, 1);
				Context.CommandList.BeginRendering(Info);
				Context.CommandList.EndRendering();
			};
		}));
		if (Final != State::ColorAttachment)
		{
			const auto Flags = Final == State::ShaderRead
				? ERDGPassFlags::AsyncCompute | ERDGPassFlags::NeverCull : ERDGPassFlags::NeverCull;
			MAHO_VERIFY(Graph.AddPass("Capture.Read", [=](IRDGPassBuilder& Pass) -> FRDGExecuteFn
			{
				if (!Pass.ReadTexture(Target, Final)) return {};
				return [](const FRDGPassContext&) {};
			}, Flags));
		}
		auto Result = Graph.Execute(Tasks);
		MAHO_VERIFY(Result);
		return Result;
	};

	// Each graph can address a different slot. The shared image must be
	// readable via slot zero, with no externally supplied layout or CPU wait.
	for (const auto Final : {State::ShaderRead, State::TransferSrc, State::ColorAttachment})
	{
		const auto Graph = Draw(Final);
		const auto Result = Capture();
		MAHO_VERIFY(Result.bOk && Graph.GetStatus() == ERDGSubmitStatus::Accepted);
		MAHO_VERIFY(Result.PayloadJson.find("\"isAllBlack\":false") != std::string::npos);
	}
	const auto Failed = Draw(State::ColorAttachment, true);
	MAHO_VERIFY(!Capture().bOk && Failed.GetStatus() == ERDGSubmitStatus::Failed);
	MAHO_VERIFY(!Rdg.WaitForSubmissions()); // Capture must not consume the failure.
	// Resolving history for an unused import or a culled reader cannot
	// turn the prior accepted image into a successful capture of the failed graph.
	for (bool DeclareRead : {false, true})
	{
		FRDGBuilder Unused(Rdg);
		const auto Target = Unused.ImportRenderTarget(Name);
		MAHO_VERIFY(Target.IsValid());
		if (DeclareRead)
		{
			MAHO_VERIFY(Unused.AddPass("Unused.Read", [=](IRDGPassBuilder& P) -> FRDGExecuteFn
			{
				if (!P.ReadTexture(Target)) return {};
				return [](const FRDGPassContext&) {};
			}));
		}
		MAHO_VERIFY(Unused.Execute(Tasks) && Rdg.WaitForSubmissions());
		MAHO_VERIFY(!Capture().bOk);
	}
	const auto Recovery = Draw(State::ColorAttachment);
	std::uint32_t Width = 0, Height = 0;
	std::vector<std::byte> Pixels;
	MAHO_VERIFY(Rdg.ReadbackRenderTarget(Name, 0, Width, Height, Pixels));
	MAHO_VERIFY(Recovery.GetStatus() == ERDGSubmitStatus::Accepted && Rdg.WaitForSubmissions());
	MAHO_VERIFY(Width == Desc.Width && Height == Desc.Height && Pixels.size() == Width * Height * 4u);
	MAHO_VERIFY(Pixels[0] == std::byte{255} && Pixels[1] == std::byte{0} && Pixels[2] == std::byte{0});

	// Each copy changes the bytes on compute. Capture through a different logical
	// slot before retiring the graph. The graphics readback joins that exact point.
	const bool Async = Rhi.GetCapabilities().bSupportsAsyncComputeBatches;
	const auto Before = Rhi.GetCounters().Readbacks;
	for (unsigned I = 0; I < 6; ++I)
	{
		FRDGBuilder Graph(Rdg);
		const auto Target = Graph.ImportRenderTarget(Name);
		const std::vector<std::byte> Expected(Pixels.size(), static_cast<std::byte>(I + 1u));
		const auto Input = Graph.CreateTransientBuffer({Expected.size(), ERHIBufferUsage::TransferSrc,
			ERHIMemoryUsage::CpuToGpu, "Capture.Input"}, Expected);
		MAHO_VERIFY(Graph.AddPass("Capture.Upload", [=](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			if (!Pass.ReadBuffer(Input, ERHIBufferState::TransferSrc)
				|| !Pass.WriteTexture(Target, State::TransferDst)) return {};
			return [=](const FRDGPassContext& Context)
			{
				Context.CommandList.CopyBufferToTexture(Context.GetRHIBuffer(Input), Context.GetRHITexture(Target));
			};
		}, ERDGPassFlags::AsyncCompute));
		const auto Execution = Graph.Execute(Tasks);
		MAHO_VERIFY(Execution && Rdg.GetLastCompileStats().AsyncComputePassCount == (Async ? 1u : 0u));
		MAHO_VERIFY(Rdg.ReadbackRenderTarget(Name, (Execution.Slot + 1) % Rdg.GetSlotCount(), Width, Height, Pixels));
		MAHO_VERIFY(Execution.GetStatus() == ERDGSubmitStatus::Accepted && Pixels == Expected);
	}
	MAHO_VERIFY(Rdg.WaitForSubmissions() && Rhi.GetCounters().Readbacks == Before + 6);
	// Check the RHI contract on our own uploaded image, outside RDG ownership.
	const auto Standalone = Rhi.CreateTexture(Desc);
	MAHO_VERIFY(Standalone.IsValid() && Rhi.UploadTextureBlocking(Standalone, Pixels));
	const FRHIQueuePoint Invalid{ERHIQueueType::AsyncCompute, 1, UINT64_MAX};
	const bool Accepted = Rhi.ReadbackTexture(Standalone, Width, Height, Pixels, State::ShaderRead, Invalid);
	Rhi.DestroyTexture(Standalone);
	MAHO_VERIFY(!Accepted);
	MAHO_VERIFY(!Width && !Height && Pixels.empty() && Rhi.GetCounters().Readbacks == Before + 6);

	// A same-name replacement cannot inherit the old physical image's layout.
	++Desc.Width;
	MAHO_VERIFY(Rdg.CreateOrResizeRenderTarget(Name, Desc, Shared));
	Width = Height = 1;
	Pixels.assign(4, std::byte{1});
	MAHO_VERIFY(!Rdg.ReadbackRenderTarget(Name, 0, Width, Height, Pixels));
	MAHO_VERIFY(!Width && !Height && Pixels.empty());
	MAHO_VERIFY(Rdg.DestroyRenderTarget(Name));
}

class FInspectIntegrationApp final : public FEngineBase
{
protected:
	int OnRun() override
	{
		const auto NowTicks = std::chrono::steady_clock::now().time_since_epoch().count();
		const auto TempRoot = std::filesystem::current_path()
			/ ("_maho_inspect_e2e_" + std::to_string(NowTicks));
		std::error_code Ec;
		std::filesystem::create_directories(TempRoot, Ec);
		MAHO_VERIFY(!Ec);

		auto Inspect = GetInspectService();
		MAHO_VERIFY(Inspect);

		// ── 1. Configure FlightRecorder + Spike detection + Live IPC ─────────────────────────
		FInspectConfig Cfg{};
		Cfg.MaxRetainedFrames        = 32;
		Cfg.MaxRetainedSpans         = 4096;
		Cfg.SpikeThresholdMs         = 2.0; // Deliberately low so a 5ms sleep triggers a spike
		Cfg.OutputDirectory          = TempRoot / "snapshots";
		Cfg.bDumpOnSpike             = true;
		Cfg.bEnableLiveIpc           = true;
		Cfg.IpcDirectory             = TempRoot / "ipc";
		Cfg.MainThreadQueryTimeoutMs = 3000;
		MAHO_VERIFY(Inspect->Configure(Cfg));
		MAHO_VERIFY(Inspect->IsLiveIpcActive());
		MAHO_VERIFY(std::filesystem::exists(Cfg.IpcDirectory / "endpoint.json"));

		// Verify topic discovery works
		{
			const auto Res = Inspect->QueryPath("/topics");
			MAHO_VERIFY(Res.bOk);
			MAHO_VERIFY(Res.PayloadJson.find("/profile/summary") != std::string::npos);
			MAHO_VERIFY(Res.PayloadJson.find("/render/rdg") != std::string::npos);
			MAHO_VERIFY(Res.PayloadJson.find("\"path\":\"/render/rhi\",\"affinity\":\"MainThread\"")
				!= std::string::npos);
			MAHO_VERIFY(Res.PayloadJson.find("\"path\":\"/runtime/overview\",\"affinity\":\"MainThread\"")
				!= std::string::npos);
			MAHO_VERIFY(Res.PayloadJson.find("/world") != std::string::npos);
			MAHO_VERIFY(Res.PayloadJson.find("/asset/streaming") != std::string::npos);
		}

		// ── 2. Verify Option-A TaskGraph + ThreadedServer + MainScope + Counter + Spike ──────
		FThreadedServer TestServer("TestAudioIO");
		MAHO_VERIFY(TestServer.Initialize());
		const auto Before = Inspect->GetCurrentFrameNumber();
		MAHO_VERIFY(TestServer.Invoke([&]
		{
			Inspect->MarkFrameEnd(42);
			std::string Err;
			return Inspect->PumpMainThread(0) == 0
				&& !Inspect->WriteFlightRecorderSnapshot(TempRoot / "off_thread.json", &Err)
				&& !Err.empty();
		}));
		MAHO_VERIFY(Inspect->GetCurrentFrameNumber() == Before);
		MAHO_VERIFY(!std::filesystem::exists(TempRoot / "off_thread.json"));

		auto& Tasks = TaskSystem();
		Tasks.Advance(1);
		{
			MAHO_INSPECT_SCOPE("Gameplay", "MainFrameTick");
			auto A = Tasks.AddTask("PhysicsStep", [](FTaskBuilder&)
			{
				return []() { std::this_thread::sleep_for(std::chrono::milliseconds(1)); };
			});
			(void)Tasks.AddTask("AnimBlend", [A](FTaskBuilder& B)
			{
				B.DependsOn(A);
				return []() { std::this_thread::sleep_for(std::chrono::milliseconds(1)); };
			});
			TestServer.Post([]() { std::this_thread::sleep_for(std::chrono::milliseconds(1)); });
			Tasks.Wait();
			TestServer.Flush();
			std::this_thread::sleep_for(std::chrono::milliseconds(3));
		}
		Inspect->RecordCounter("Gameplay", "ActiveEntities", 42.0);
		Inspect->MarkFrameEnd(1);

		// Confirm frame summary, critical path, spike detection, and auto spike dump
		{
			std::vector<FInspectFrameSummary> Frames;
			Inspect->CopyRecentFrameSummaries(8, Frames);
			MAHO_VERIFY(Frames.size() == 1u);
			MAHO_VERIFY(Frames[0].FrameNumber == 1u);
			MAHO_VERIFY(Frames[0].FrameDurationMs >= 2.0);
			MAHO_VERIFY(Frames[0].bIsSpike);

			const auto SummaryRes = Inspect->QueryPath("/profile/summary?window=10");
			MAHO_VERIFY(SummaryRes.bOk);
			MAHO_VERIFY(SummaryRes.PayloadJson.find("Gameplay.ActiveEntities") != std::string::npos);
			MAHO_VERIFY(SummaryRes.PayloadJson.find("42.0000") != std::string::npos);

			const auto FrameRes = Inspect->QueryPath("/profile/frame/1");
			MAHO_VERIFY(FrameRes.bOk);
#if MAHO_WITH_TRACE
			MAHO_VERIFY(FrameRes.PayloadJson.find("PhysicsStep") != std::string::npos);
			MAHO_VERIFY(FrameRes.PayloadJson.find("AnimBlend") != std::string::npos);
			MAHO_VERIFY(FrameRes.PayloadJson.find("TestAudioIO") != std::string::npos);
			MAHO_VERIFY(FrameRes.PayloadJson.find("MainFrameTick") != std::string::npos);
#endif
			MAHO_VERIFY(std::filesystem::exists(Cfg.OutputDirectory / "spike_frame_1.json"));

			// Export unified Chrome Trace JSON
			const auto TraceFile = TempRoot / "unified_trace.json";
			MAHO_VERIFY(Inspect->WriteUnifiedChromeTraceFile(TraceFile));
			const std::string TraceJson = ReadWholeFile(TraceFile);
			MAHO_VERIFY(TraceJson.find("\"traceEvents\"") != std::string::npos);
			MAHO_VERIFY(TraceJson.find("\"MainThread\"") != std::string::npos);
		}
		// A short-lived AnyThread child can disappear during lookup. Its parent
		// must always run on the driver, including requests from the worker.
		{
			const auto Driver = std::this_thread::get_id();
			MAHO_VERIFY(Inspect->RegisterTopic({"/test/driver", "driver", EInspectThreadAffinity::MainThread},
				[Driver](const FInspectQuery&)
				{
					FInspectResponse Reply{};
					Reply.bOk = std::this_thread::get_id() == Driver;
					return Reply;
				}));
			std::atomic<bool> Finished{false};
			MAHO_VERIFY(TestServer.TryPost([&]
			{
				const auto Overview = Inspect->QueryPath("/runtime/overview");
				MAHO_VERIFY(Overview.bOk && Overview.PayloadJson.find("installedModules") != std::string::npos);
				MAHO_VERIFY(Inspect->QueryPath("/test/driver").bOk);
				for (unsigned I = 0; I < 512; ++I)
					MAHO_VERIFY(Inspect->QueryPath("/test/driver/child").bOk);
				Finished.store(true, std::memory_order_release);
			}));
			const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			while (!Finished.load(std::memory_order_acquire))
			{
				MAHO_VERIFY(std::chrono::steady_clock::now() < Deadline);
				MAHO_VERIFY(Inspect->RegisterTopic({"/test/driver/child", "child", EInspectThreadAffinity::AnyThread},
					[](const FInspectQuery&)
					{
						FInspectResponse Reply{};
						Reply.bOk = true;
						return Reply;
					}));
				std::this_thread::yield();
				MAHO_VERIFY(Inspect->UnregisterTopic("/test/driver/child"));
				(void)Inspect->PumpMainThread();
			}
			TestServer.Flush();
			MAHO_VERIFY(Inspect->UnregisterTopic("/test/driver"));
		}
		TestServer.Shutdown();

		// ── 3. Verify ECS <-> Reflect + Scene + WorldPartition Introspection ─────────────────
		auto Reflect = GetReflectRegistry();
		auto EcsSvc     = GetService<IECSRegistryFactory>();
		auto SpatialSvc = GetSpatialAccelService();
		auto PartFac    = GetWorldPartitionFactory();
		MAHO_VERIFY(Reflect && EcsSvc && SpatialSvc && PartFac);

		MAHO_VERIFY(
			TReflectTypeBuilder<FTestHealthComponent>("FTestHealthComponent")
				.Field("CurrentHp", &FTestHealthComponent::CurrentHp)
				.Field("MaxHp", &FTestHealthComponent::MaxHp)
				.Field("TeamId", &FTestHealthComponent::TeamId)
				.Field("bAlive", &FTestHealthComponent::bAlive)
				.Register(&*Reflect));
		MAHO_VERIFY(
			TReflectTypeBuilder<FTestWorldClockSingleton>("FTestWorldClockSingleton")
				.Field("ElapsedSeconds", &FTestWorldClockSingleton::ElapsedSeconds)
				.Field("DayIndex", &FTestWorldClockSingleton::DayIndex)
				.Register(&*Reflect));

		IECSRegistry* Reg = EcsSvc->CreateRegistry("MainWorld");
		MAHO_VERIFY(Reg != nullptr);
		MAHO_VERIFY(Reg->RegisterComponent<FTestHealthComponent>());
		MAHO_VERIFY(Reg->RegisterComponent<FTestUnreflectedBlob>());
		MAHO_VERIFY(Reg->SetSingleton<FTestWorldClockSingleton>(FTestWorldClockSingleton{ 45.25, 7 }));

		const FEntity Hero = Reg->CreateEntity(
			FTestHealthComponent{ 87.5f, 100.0f, 2, true },
			FTestUnreflectedBlob{ 0x11223344u, 0x55667788u });
		MAHO_VERIFY(Hero.IsValid());

		FSpatialIndexDesc SpatialDesc{};
		SpatialDesc.Name      = "MainSpatial";
		SpatialDesc.Dimension = ESpaceDimType::Space3D;
		ISpatialIndex* Spatial = SpatialSvc->CreateIndex(SpatialDesc);
		MAHO_VERIFY(Spatial != nullptr);
		const FSpatialProxyHandle HeroProxy = Spatial->Insert(
			FAabb3{ FVec3{ 9.0f, 1.0f, -6.0f }, FVec3{ 11.0f, 3.0f, -4.0f } }, Hero.Pack());
		MAHO_VERIFY(HeroProxy.IsValid());

		IWorldPartitionSession* Part = PartFac->CreateSession("MainWorld");
		MAHO_VERIFY(Part != nullptr);
		FGridDesc Grid{};
		Grid.Name         = "MainGrid";
		Grid.CellSize     = 100.0;
		Grid.LoadingRange = 200.0;
		MAHO_VERIFY(Part->RegisterGrid(Grid));
		FDataLayerDesc Layer{};
		Layer.Name             = "BossArena";
		Layer.LayerBit         = 1;
		Layer.InitialStateType = EDataLayerStateType::Activated;
		MAHO_VERIFY(Part->RegisterDataLayer(Layer));
		FCellDescriptor Cell{};
		Cell.Key           = FCellKey{ 0, 0, 0, 0 };
		Cell.Bounds        = FBox3d{ FVec3d{ 0.0, 0.0, 0.0 }, FVec3d{ 100.0, 100.0, 100.0 } };
		Cell.DataLayerMask = (1ull << 1u);
		Cell.LoadType      = ECellLoadType::AlwaysLoaded;
		MAHO_VERIFY(Part->RegisterCell(Cell));
		(void)Part->UpdateStreaming(4, 4, 4);

		FInspectWorldBinding Binding{};
		Binding.Name         = "main";
		Binding.Registry     = Reg;
		Binding.SpatialIndex = Spatial;
		Binding.Partition    = Part;
		MAHO_VERIFY(Inspect->RegisterWorld(Binding));

		{
			const auto WorldList = Inspect->QueryPath("/world");
			MAHO_VERIFY(WorldList.bOk);
			MAHO_VERIFY(WorldList.PayloadJson.find("\"name\":\"main\"") != std::string::npos);

			const auto EcsSummary = Inspect->QueryPath("/world/main/ecs?limit=16");
			MAHO_VERIFY(EcsSummary.bOk);
			MAHO_VERIFY(EcsSummary.PayloadJson.find("FTestHealthComponent") != std::string::npos);
			MAHO_VERIFY(EcsSummary.PayloadJson.find("FTestWorldClockSingleton") != std::string::npos);
			MAHO_VERIFY(EcsSummary.PayloadJson.find("45.2500") != std::string::npos);

			const auto EntityRes = Inspect->QueryPath("/world/main/ecs?entity=" + std::to_string(Hero.Pack()));
			MAHO_VERIFY(EntityRes.bOk);
			MAHO_VERIFY(EntityRes.PayloadJson.find("\"CurrentHp\":87.5000") != std::string::npos);
			MAHO_VERIFY(EntityRes.PayloadJson.find("\"TeamId\":2") != std::string::npos);
			MAHO_VERIFY(EntityRes.PayloadJson.find("\"$unreflected\":true") != std::string::npos);

			const auto SpatialRes = Inspect->QueryPath("/world/main/spatial");
			MAHO_VERIFY(SpatialRes.bOk);
			MAHO_VERIFY(SpatialRes.PayloadJson.find("\"liveCount\":1") != std::string::npos);

			const auto PartRes = Inspect->QueryPath("/world/main/partition?activeOnly=false");
			MAHO_VERIFY(PartRes.bOk);
			MAHO_VERIFY(PartRes.PayloadJson.find("BossArena") != std::string::npos);
		}

		// ── 4. Verify RHI / RDG / Material / Asset + PNG Pixel Health ────────────────────────
		auto AssetSvc = GetAssetService();
		MAHO_VERIFY(AssetSvc);
		{
			const auto AssetRes = Inspect->QueryPath("/asset/streaming");
			MAHO_VERIFY(AssetRes.bOk);
			MAHO_VERIFY(AssetRes.PayloadJson.find("\"available\":true") != std::string::npos);
		}

		auto MatSvc = GetMaterialService();
		MAHO_VERIFY(MatSvc);
		MAHO_VERIFY(MatSvc->Initialize());
		{
			const auto MatRes = Inspect->QueryPath("/render/material");
			MAHO_VERIFY(MatRes.bOk);
			MAHO_VERIFY(MatRes.PayloadJson.find("\"available\":true") != std::string::npos);
		}
		MatSvc->Shutdown();

		auto Rhi = GetRHI();
		auto Rdg = GetRDGService();
		FRHIInitDesc RhiDesc{};
		RhiDesc.FramesInFlight      = 3; // Deliberately different from the CPU task ring.
		RhiDesc.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
		if (Rhi && Rdg && Rhi->Initialize(std::move(RhiDesc)))
		{
			MAHO_VERIFY(Rdg->Initialize(WorkerPool()));
			const auto ValidationErrors = Rhi->GetCounters().ValidationErrors;
			FRHITextureDesc RtDesc{};
			RtDesc.Width  = 16;
			RtDesc.Height = 16;
			RtDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
			RtDesc.Usage  = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc | ERHITextureUsage::Sampled;
			MAHO_VERIFY(Rdg->CreateOrResizeRenderTarget("InspectColor", RtDesc));

			(void)Tasks.Advance(42);
			std::size_t RenderSlot = 0;
			std::uint64_t GraphId = 0;
			{
				FRDGBuilder Graph(*Rdg);
				MAHO_VERIFY(Graph);
				// Keep the readback on a non-default slot. Both graphs may share one CPU tick.
				if (Graph.GetSlot() == 0)
				{
					Graph.Abort();
					Graph = FRDGBuilder(*Rdg);
					MAHO_VERIFY(Graph);
				}
				RenderSlot = Graph.GetSlot();
				GraphId = Graph.GetGraphId();
				MAHO_VERIFY(RenderSlot != 0 && RenderSlot < Rdg->GetSlotCount());
				const FRDGTextureHandle ColorH = Graph.ImportRenderTarget("InspectColor", ERHITextureState::Undefined);
				MAHO_VERIFY(ColorH.IsValid());

				// Live pass clearing InspectColor to green-ish RGBA
				{
					auto ScratchDesc = RtDesc;
					ScratchDesc.DebugName = "InspectScratch";
					const auto Scratch = Graph.CreateTransientTexture(ScratchDesc);
					const auto Words = Graph.CreateTransientBuffer({ 256, ERHIBufferUsage::TransferDst,
						ERHIMemoryUsage::GpuOnly, "InspectWords" });
					MAHO_VERIFY(Scratch.IsValid() && Words.IsValid());
					const bool bAdded1 = Graph.AddPass("ClearGreen",
						[ColorH, Scratch, Words](IRDGPassBuilder& P) -> FRDGExecuteFn
						{
							MAHO_VERIFY(P.WriteTexture(ColorH, ERHITextureState::ColorAttachment));
							MAHO_VERIFY(P.WriteTexture(Scratch, ERHITextureState::ColorAttachment));
							MAHO_VERIFY(P.WriteBuffer(Words, ERHIBufferState::TransferDst));
							return [ColorH, Scratch, Words](const FRDGPassContext& Ctx)
							{
								Ctx.CommandList.FillBuffer(Ctx.GetRHIBuffer(Words), 0, 256, 0x12345678u);
								FRHIRenderingColorAttachment ColorAtt{};
								ColorAtt.Texture    = Ctx.GetRHITexture(ColorH);
								ColorAtt.LoadOp     = ERHILoadOp::Clear;
								ColorAtt.StoreOp    = ERHIStoreOp::Store;
								ColorAtt.ClearValue = FRHIClearColor{ 0.25f, 0.75f, 0.50f, 1.0f };
								FRHIRenderingInfo Info{};
								Info.RenderArea       = FRHIExtent2D{ 16, 16 };
								Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&ColorAtt, 1u);
								Ctx.CommandList.BeginRendering(Info);
								Ctx.CommandList.EndRendering();
								ColorAtt.Texture = Ctx.GetRHITexture(Scratch);
								Ctx.CommandList.BeginRendering(Info);
								Ctx.CommandList.EndRendering();
							};
						},
						ERDGPassFlags::NeverCull);
					MAHO_VERIFY(bAdded1);
				}

				// Dead pass to prove culled passes appear in RDG inspect snapshot
				{
					FRHITextureDesc DeadDesc = RtDesc;
					DeadDesc.DebugName = "UnusedTemp";
					const FRDGTextureHandle DeadH = Graph.CreateTransientTexture(DeadDesc);
					const bool bAdded3 = Graph.AddPass("DeadUnusedPass",
						[DeadH](IRDGPassBuilder& P) -> FRDGExecuteFn
						{
							const bool bOk = P.WriteTexture(DeadH, ERHITextureState::ColorAttachment);
							MAHO_VERIFY(bOk);
							return [](const FRDGPassContext&) {};
						});
					MAHO_VERIFY(bAdded3);
				}

				const auto Execution = Graph.Execute(Tasks);
				MAHO_VERIFY(Execution && Execution.Task.IsValid());
				MAHO_VERIFY(Execution.GraphId == GraphId && Execution.Slot == RenderSlot);
				// Leave the image in ColorAttachment and request it immediately.
				const auto First = Inspect->QueryPath("/render/rdg/rt/InspectColor?savePng=false&slot="
					+ std::to_string(RenderSlot));
				MAHO_VERIFY(First.bOk && Execution.GetStatus() == ERDGSubmitStatus::Accepted);
				MAHO_VERIFY(!Inspect->QueryPath("/render/rdg/rt/InspectColor?savePng=false&slot=0").bOk);
			}

			const auto CheckRhiCounters = [&](std::string_view Json)
			{
				FRHIResourceInspectStats Stats{};
				Rhi->GetResourceInspectStats(Stats);
				const auto Resources = CounterObject(Json, "\"resources\":{");
				CheckCounter(Resources, "bufferCreates", Stats.BufferCreates);
				CheckCounter(Resources, "bufferDestroys", Stats.BufferDestroys);
				CheckCounter(Resources, "textureCreates", Stats.TextureCreates);
				CheckCounter(Resources, "textureDestroys", Stats.TextureDestroys);
				CheckCounter(Resources, "heapCreates", Stats.HeapCreates);
				CheckCounter(Resources, "heapDestroys", Stats.HeapDestroys);
				CheckCounter(Resources, "placementProbes", Stats.PlacementProbes);
				return Stats;
			};
			const auto CheckRdgCounters = [&](std::string_view Json)
			{
				const auto Stats = Rdg->GetLastCompileStats();
				CheckCounter(CounterObject(Json, "\"compileStats\":{"), "placementQueryCount", Stats.PlacementQueryCount);
				MAHO_VERIFY(Json.find(Stats.bReusedPlacementPlan
					? "\"reusedPlacementPlan\":true" : "\"reusedPlacementPlan\":false") != std::string_view::npos);
				CheckTransientCounters(CounterObject(Json, "\"transient\":{"), Stats.Transient);
				CheckTransientCounters(CounterObject(Json, "\"transientTotals\":{"), Rdg->GetTransientStats());
				return Stats;
			};
			const auto RhiRes = Inspect->QueryPath("/render/rhi");
			MAHO_VERIFY(RhiRes.bOk);
			MAHO_VERIFY(RhiRes.PayloadJson.find("\"asyncCompute\":") != std::string::npos);
			MAHO_VERIFY(RhiRes.PayloadJson.find("\"lazyAllocation\":") != std::string::npos);
			MAHO_VERIFY(RhiRes.PayloadJson.find("\"initialized\":true") != std::string::npos);

			const auto RdgRes = Inspect->QueryPath("/render/rdg");
			MAHO_VERIFY(RdgRes.bOk);
			MAHO_VERIFY(RdgRes.PayloadJson.find("\"graphId\":" + std::to_string(GraphId)) != std::string::npos);
			MAHO_VERIFY(RdgRes.PayloadJson.find("ClearGreen") != std::string::npos);
			MAHO_VERIFY(RdgRes.PayloadJson.find("DeadUnusedPass") != std::string::npos);
			MAHO_VERIFY(RdgRes.PayloadJson.find("\"alive\":false") != std::string::npos);

			const auto Live = CheckRhiCounters(RhiRes.PayloadJson);
			const auto GraphStats = CheckRdgCounters(RdgRes.PayloadJson);
			MAHO_VERIFY(GraphStats.Transient.BufferCreates && GraphStats.Transient.TextureCreates);
			MAHO_VERIFY(GraphStats.PlacementQueryCount && Live.PlacementProbes >= GraphStats.PlacementQueryCount);
			MAHO_VERIFY(Live.BufferCreates >= GraphStats.Transient.BufferCreates
				&& Live.TextureCreates >= GraphStats.Transient.TextureCreates);

			const auto PngPath = TempRoot / "inspect_color.png";
			const auto RtRes = Inspect->QueryPath("/render/rdg/rt/InspectColor?slot="
				+ std::to_string(RenderSlot) + "&out=" + PngPath.generic_string());
			MAHO_VERIFY(RtRes.bOk);
			MAHO_VERIFY(RtRes.PayloadJson.find("\"isAllBlack\":false") != std::string::npos);
			MAHO_VERIFY(std::filesystem::exists(PngPath));
			const std::string PngBytes = ReadWholeFile(PngPath);
			MAHO_VERIFY(PngBytes.size() > 32u
				&& static_cast<unsigned char>(PngBytes[0]) == 137u
				&& PngBytes[1] == 'P' && PngBytes[2] == 'N' && PngBytes[3] == 'G');

			// Reusing the original slot publishes the older graph's GPU timings.
			// A later application frame without new measurements must not count it twice.
			for (std::size_t N = 0; N < Rdg->GetSlotCount(); ++N)
			{
				FRDGBuilder Next(*Rdg);
				MAHO_VERIFY(Next && Next.GetGraphId() > GraphId && Next.Execute(Tasks));
			}
			MAHO_VERIFY(Rdg->WaitForSubmissions());
			const auto EmptyRes = Inspect->QueryPath("/render/rdg");
			MAHO_VERIFY(EmptyRes.bOk);
			const auto Empty = CheckRdgCounters(EmptyRes.PayloadJson);
			MAHO_VERIFY(!Empty.Transient.TextureCreates && !Empty.Transient.BufferCreates && !Empty.PlacementQueryCount);
			MAHO_VERIFY(Rdg->GetTransientStats().BufferCreates >= GraphStats.Transient.BufferCreates);
			std::vector<FRDGPassGpuTiming> Timings;
			if (Rdg->GetLastGraphGpuTimings(Timings))
			{
				MAHO_VERIFY(!Timings.empty() && Timings.front().GraphId == GraphId);
				const auto Latest = Inspect->QueryPath("/render/rdg");
				MAHO_VERIFY(Latest.bOk && Latest.PayloadJson.find("\"graphId\":" + std::to_string(GraphId) + ",\"ms\"")
					!= std::string::npos);
				Inspect->MarkFrameEnd(2);
				std::vector<FInspectFrameSummary> Observed;
				Inspect->CopyRecentFrameSummaries(1, Observed);
				MAHO_VERIFY(Observed.size() == 1 && Observed.back().GpuPassCount == Timings.size());
				Inspect->MarkFrameEnd(3);
				Observed.clear();
				Inspect->CopyRecentFrameSummaries(1, Observed);
				MAHO_VERIFY(Observed.size() == 1 && Observed.back().GpuPassCount == 0);
			}
			VerifySharedCapture(Tasks, *Rdg, *Rhi, *Inspect, RtDesc);
			MAHO_VERIFY(Rhi->GetCounters().ValidationErrors == ValidationErrors);
			Rdg->Shutdown();
			MAHO_VERIFY(!Inspect->QueryPath("/render/rdg/rt/InspectColor?savePng=false").bOk);
			MAHO_VERIFY(Rhi->WaitIdle());
			const auto RetiredRes = Inspect->QueryPath("/render/rhi");
			MAHO_VERIFY(RetiredRes.bOk);
			const auto Retired = CheckRhiCounters(RetiredRes.PayloadJson);
			MAHO_VERIFY(Retired.BufferDestroys > Live.BufferDestroys && Retired.TextureDestroys > Live.TextureDestroys);
			MAHO_VERIFY(Retired.HeapDestroys >= Live.HeapCreates);
			Rhi->ShutdownDevice();
			const auto Stopped = Inspect->QueryPath("/render/rhi");
			MAHO_VERIFY(Stopped.bOk && Stopped.PayloadJson == "{\"available\":true,\"initialized\":false}");
		}

		// Also directly test PNG writer & pixel health even if no Vulkan device exists on CI
		{
			std::vector<std::byte> Pixels(4u * 4u * 4u);
			for (std::size_t I = 0; I < 16u; ++I)
			{
				Pixels[I * 4 + 0] = static_cast<std::byte>(200u);
				Pixels[I * 4 + 1] = static_cast<std::byte>(100u);
				Pixels[I * 4 + 2] = static_cast<std::byte>(50u);
				Pixels[I * 4 + 3] = static_cast<std::byte>(255u);
			}
			FInspectPixelHealth Health{};
			const auto DirectPng = TempRoot / "direct_test.png";
			MAHO_VERIFY(Inspect->AnalyzeAndWriteRgba8Png(4, 4, Pixels.data(), Pixels.size(), DirectPng, Health));
			MAHO_VERIFY(!Health.bIsAllBlack && Health.bIsUniform && Health.Width == 4 && Health.Height == 4);
			MAHO_VERIFY(std::filesystem::exists(DirectPng));
		}

		// ── 5. Verify Live File-Mailbox IPC (Both AnyThread and MainThread marshalling) ──────
		{
			const auto ReqDir = Cfg.IpcDirectory / "requests";
			const auto ResDir = Cfg.IpcDirectory / "responses";

			// A directory poll can run as soon as a .req.json name exists. Publish
			// only closed, complete payloads so it never consumes a partial request.
			const auto Publish = [&](const std::string& Id, const std::string& Query)
			{
				const auto Tmp = ReqDir / (Id + ".tmp");
				std::ofstream Stream(Tmp, std::ios::binary | std::ios::trunc);
				Stream << "{\"id\":\"" << Id << "\",\"path\":\"" << Query << "\"}\n";
				Stream.close();
				MAHO_VERIFY(Stream.good());
				std::filesystem::rename(Tmp, ReqDir / (Id + ".req.json"), Ec);
				MAHO_VERIFY(!Ec);
			};
			Publish("req_any", "/profile/summary?window=5");
			Publish("req_main", "/world/main/ecs?entity=" + std::to_string(Hero.Pack()));

			const auto Res1Path = ResDir / "req_any.res.json";
			const auto Res2Path = ResDir / "req_main.res.json";
			const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (std::chrono::steady_clock::now() < Deadline)
			{
				(void)Inspect->PumpMainThread(0);
				if (std::filesystem::exists(Res1Path) && std::filesystem::exists(Res2Path))
				{
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}

			MAHO_VERIFY(std::filesystem::exists(Res1Path));
			MAHO_VERIFY(std::filesystem::exists(Res2Path));
			const std::string R1 = ReadWholeFile(Res1Path);
			const std::string R2 = ReadWholeFile(Res2Path);
			MAHO_VERIFY(R1.find("\"ok\":true") != std::string::npos);
			MAHO_VERIFY(R1.find("frameMsP50") != std::string::npos);
			MAHO_VERIFY(R2.find("\"ok\":true") != std::string::npos);
			MAHO_VERIFY(R2.find("\"CurrentHp\":87.5000") != std::string::npos);
		}

		// ── 6. Verify Full FlightRecorder Snapshot Dump ──────────────────────────────────────
		{
			const auto FullSnap = TempRoot / "full_snapshot.json";
			std::string Err;
			MAHO_VERIFY(Inspect->WriteFlightRecorderSnapshot(FullSnap, &Err));
			const std::string Json = ReadWholeFile(FullSnap);
			MAHO_VERIFY(Json.find("\"schemaVersion\": 1") != std::string::npos);
			MAHO_VERIFY(Json.find("\"profile\":") != std::string::npos);
			MAHO_VERIFY(Json.find("\"render\":") != std::string::npos);
			MAHO_VERIFY(Json.find("\"worlds\":") != std::string::npos);
		}

		// Clean teardown in reverse dependency order
		MAHO_VERIFY(Inspect->UnregisterWorld("main"));
		MAHO_VERIFY(PartFac->DestroySession(Part));
		MAHO_VERIFY(SpatialSvc->DestroyIndex(Spatial));
		MAHO_VERIFY(EcsSvc->DestroyRegistry(Reg));
		MAHO_VERIFY(Reflect->UnregisterType(TypeToken<FTestWorldClockSingleton>()));
		MAHO_VERIFY(Reflect->UnregisterType(TypeToken<FTestHealthComponent>()));

		FInspectConfig StopCfg = Cfg;
		StopCfg.bEnableLiveIpc = false;
		MAHO_VERIFY(Inspect->Configure(StopCfg));
		MAHO_VERIFY(!Inspect->IsLiveIpcActive());

		// Publish alternating zero/default and small ring limits while recording.
		std::atomic<unsigned> Samples{0};
		std::atomic<bool> Finish{false};
		MAHO_VERIFY(TestServer.Initialize());
		MAHO_VERIFY(TestServer.TryPost([&]
		{
			while (!Finish.load(std::memory_order_acquire))
			{
				Inspect->RecordScope("Test", "Reconfigure", 1, 1);
				Inspect->RecordCounter("Test", "Reconfigure", 1.0);
				Samples.fetch_add(1, std::memory_order_release);
			}
		}));
		StopCfg.bDumpOnSpike = false;
		StopCfg.MaxRetainedFrames = StopCfg.MaxSpikeSnapshots = StopCfg.MainThreadQueryTimeoutMs = 0;
		const auto Until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		for (unsigned I = 0; I < 128; ++I)
		{
			StopCfg.MaxRetainedSpans = StopCfg.MaxRetainedCounters = I % 2;
			MAHO_VERIFY(Inspect->Configure(StopCfg));
			const auto Published = Inspect->GetConfig();
			MAHO_VERIFY(Published.MaxRetainedFrames == 1 && Published.MaxSpikeSnapshots == 1
				&& Published.MaxRetainedSpans == (I % 2 ? 1u : 64u)
				&& Published.MaxRetainedCounters == Published.MaxRetainedSpans
				&& Published.MainThreadQueryTimeoutMs == 2000);
			const auto Start = Samples.load(std::memory_order_acquire);
			while (Samples.load(std::memory_order_acquire) == Start)
			{
				MAHO_VERIFY(std::chrono::steady_clock::now() < Until);
				std::this_thread::yield();
			}
		}
		Finish.store(true, std::memory_order_release);
		TestServer.Shutdown();
		std::vector<FInspectFrameSummary> Retained;
		Inspect->CopyRecentFrameSummaries(32, Retained);
		MAHO_VERIFY(Retained.size() == 1);

		std::filesystem::remove_all(TempRoot, Ec);
		std::printf("[InspectIntegrationTests] PASS\n");
		return 0;
	}
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FInspectIntegrationApp)
