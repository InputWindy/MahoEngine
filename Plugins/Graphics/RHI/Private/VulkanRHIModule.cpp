// Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief `MahoRHI` module entry: `IRHI` Vulkan 1.3 Core device service, dedicated `FThreadedServer("RHI")`
///        submission thread, `HAL::FWindowSurface` presentation lifecycle + idle revocation watcher,
///        and Maho ABI 2 non-blocking `RequestStop` / `PollStop` teardown.

#include <Config/IConfig.h>
#include "VulkanLog.h"
#include <RHI/IRHI.h>

#include <Core/Diagnostics/Fatal.h>
#include <Core/Module/Module.h>
#include <Runtime/Async/Async.h>

#include "VulkanCommandList.h"
#include "VulkanContext.h"
#include "VulkanResources.h"
#include "VulkanSwapchain.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(MAHO_TEST_RHI_EXECUTION)
#include <cstdlib>
#endif

namespace Maho::RHI
{
#if defined(MAHO_TEST_RHI_EXECUTION)
// Used only by the separately linked contract fixture. Never replace a real failure with success.
bool InjectOnce(std::string_view Point)
{
	static bool Injected = false;
	if (Injected) { return false; }
	// The CTest process receives an immutable environment before startup.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable: 4996)
#endif
	const char* Name = std::getenv("MAHO_TEST_RHI_FAILURE");
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
	if (!Name || Name != Point) { return false; }
	Injected = true;
	return true;
}
#endif

namespace
{

constexpr const char* KForceRenderPassFallbackCVar   = "r.RHI.ForceRenderPassFallback";
constexpr const char* KForceLegacySyncCVar           = "r.RHI.ForceLegacySync";
constexpr const char* KDisableBindlessCVar           = "r.RHI.DisableBindless";
constexpr const char* KDisableBDACVar                = "r.RHI.DisableBufferDeviceAddress";
constexpr const char* KDisableAsyncComputeCVar       = "r.RHI.DisableAsyncCompute";
constexpr const char* KDisableDrawIndirectCountCVar  = "r.RHI.DisableDrawIndirectCount";
constexpr const char* KDisableTimelineSemaphoreCVar  = "r.RHI.DisableTimelineSemaphore";
#if MAHO_DO_CHECK
constexpr const char* KValidationCVar                = "r.RHI.Validation";
#endif

class FVulkanRHIModule final : public IModule, public IRHI
{
public:
	FVulkanRHIModule()           = default;
	~FVulkanRHIModule() override = default;

	// ── IModule ──────────────────────────────────────────────────────────────────────────

	bool              Startup(FModuleContext& ModuleContext) override;
	void              RequestStop(FModuleContext& ModuleContext) noexcept override;
	EModuleStopStatus PollStop(FModuleContext& ModuleContext) noexcept override;
	void              Shutdown(FModuleContext& ModuleContext) override;

	// ── IRHI lifetime & presentation surface ─────────────────────────────────────────────

	bool Initialize(FRHIInitDesc&& Desc) override;
	void ShutdownDevice() override;
	bool AttachSurface(HAL::FWindowSurface&& Surface) override;
	ERHISurfaceStatus DetachSurface() override;
	void SetVSync(bool Enabled) noexcept override { bRequestedVSync.store(Enabled, std::memory_order_release); }
	bool Resize(std::uint32_t Width, std::uint32_t Height) override;
	bool WaitIdle() override;
	ERHIDeviceFault GetDeviceFault() const noexcept override { return Context.GetFault(); }

	// ── IRHI resources ───────────────────────────────────────────────────────────────────

	FRHIBufferHandle  CreateBuffer(const FRHIBufferDesc& Desc) override;
	bool              WriteHostBuffers(std::span<const FRHIHostBufferWrite> Writes) override;

	FRHITextureHandle CreateTexture(const FRHITextureDesc& Desc) override;
	bool              UploadTextureBlocking(FRHITextureHandle Texture, std::span<const std::byte> PixelData) override;

	FRHIPipelineHandle CreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc) override;
	void               DestroyPipeline(FRHIPipelineHandle Pipeline) override;

	std::uint32_t RegisterBindlessTexture(FRHITextureHandle Texture,
		ERHISamplerType Sampler) override;
	void          UnregisterBindlessTexture(std::uint32_t BindlessIndex) override;

	FRHIComputePipelineHandle CreateComputePipeline(const FRHIComputePipelineDesc& Desc) override;
	void                      DestroyComputePipeline(FRHIComputePipelineHandle Pipeline) override;
	bool                      ReadbackBuffer(FRHIBufferHandle Buffer, std::span<std::byte> OutData,
		std::uint64_t SrcOffset) override;
	bool                      ReadbackTexture(FRHITextureHandle Texture, std::uint32_t& OutWidth,
		std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8,
		ERHITextureState CurrentState, FRHIQueuePoint WaitFor) override;

	[[nodiscard]] std::uint32_t GetMaxGpuIntervalsPerSlot() const noexcept override
	{
		return MaxTimestampQueries / 2u;
	}
	[[nodiscard]] std::uint32_t ReadGpuIntervals(std::size_t Slot, std::span<FRHIGpuInterval> Out) const override;

	// ── IRHI frame execution ─────────────────────────────────────────────────────────────

	bool              BeginFrameSlot(std::size_t Slot) override;
	IRHICommandList*  AcquireCommandList(std::size_t Slot, std::size_t ParallelWorkerSlot, ERHIQueueType Queue) override;
	FRHITextureHandle AcquireSwapchainTexture(std::size_t Slot) override;
	void              ReleaseSwapchainTexture(std::size_t Slot) override;
	// ── IRHI read-only state ─────────────────────────────────────────────────────────────

	[[nodiscard]] bool          IsInitialized() const noexcept override { return bInitialized.load(std::memory_order_acquire); }
	[[nodiscard]] FRHISwapchainInfo GetSwapchainInfo() const noexcept override;
	[[nodiscard]] const FRHICapabilities& GetCapabilities() const noexcept override
	{
		return Context.Capabilities();
	}
	[[nodiscard]] FRHICounters GetCounters() const noexcept override
	{
		return {Context.ValidationErrorCount(), Context.ValidationWarningCount(),
			Resources.BlockingUploadCount(), Resources.BlockingReadbackCount()};
	}
	void GetResourceInspectStats(FRHIResourceInspectStats& OutStats) const override
	{
		Resources.GetResourceInspectStats(OutStats);
	}
	void CopyRecentValidationMessages(std::vector<FRHIValidationMessage>& OutMessages) const override
	{
		Context.CopyRecentValidationMessages(OutMessages);
	}
	[[nodiscard]] std::uint64_t GetBufferDeviceAddress(FRHIBufferHandle Buffer) const noexcept override
	{
		if (!Context.Capabilities().bBufferDeviceAddress)
		{
			return 0;
		}
		return Resources.GetBufferDeviceAddress(Buffer);
	}

	// ── IRHI explicit frame-ordering epochs ──────────────────────────────────────────────

	[[nodiscard]] std::uint64_t GetCurrentFrameEpoch() const noexcept override
	{
		return CurrentFrameEpoch.load(std::memory_order_acquire);
	}
	[[nodiscard]] FRHIFramePoint GetCompletedFramePoint() const noexcept override;
	[[nodiscard]] bool IsSlotComplete(std::size_t Slot) const noexcept override;
	[[nodiscard]] std::size_t GetFramesInFlight() const noexcept override { return FramesInFlight; }
	[[nodiscard]] std::size_t GetParallelWorkerSlots() const noexcept override { return WorkerSlots; }

	// ── IRHI persistent pipeline cache ───────────────────────────────────────────────────

	bool LoadPipelineCacheBytes(std::span<const std::byte> CacheBytes) override;
	bool SavePipelineCacheBytes(std::vector<std::byte>& OutCacheBytes) override;
	void GetPipelineCacheStats(FRHIPipelineCacheStats& OutStats) override;

	// ── IRHI async compute ───────────────────────────────────────────────────────────────

	bool             SubmitAsyncCompute(FRHICommandListHandle CommandList,
		FRHIQueuePoint& OutPoint) override;
	bool             IsQueuePointComplete(FRHIQueuePoint Point) const noexcept override;
	IRHICommandList* AcquireAsyncComputeCommandList() override;
	bool             DiscardAsyncComputeCommandList(FRHICommandListHandle CommandList) override;
	FRHISubmitResult SubmitBatches(std::size_t Slot,
		std::span<const FRHISubmitBatch> Batches, std::span<FRHIQueuePoint> Outputs) override;

	// ── IRHI transient aliasing heaps ────────────────────────────────────────────────────

	FRHIMemoryRequirements GetTextureMemoryRequirements(const FRHITextureDesc& Desc) override;
	FRHIMemoryRequirements GetBufferMemoryRequirements(const FRHIBufferDesc& Desc) override;
	FRHIAliasingHeapHandle CreateAliasingHeap(const FRHIMemoryRequirements& Requirements) override;
	void                   DestroyAliasingHeap(FRHIAliasingHeapHandle Heap) noexcept override;
	bool CreateAliasedResources(FRHIAliasingHeapHandle Heap, std::span<FRHITexturePlacement> Textures,
		std::span<FRHIBufferPlacement> Buffers) override;
	void DestroyResources(std::span<const FRHITextureHandle> Textures,
		std::span<const FRHIBufferHandle> Buffers) noexcept override;

private:
	template<class THandle>
	void RetireOnServer(THandle Handle) noexcept
	{
		if (!Handle.IsValid()) return;
		try
		{
			if constexpr (std::is_same_v<THandle, FRHITextureHandle>) (void)Resources.DestroyTexture(Handle);
			else (void)Resources.DestroyBuffer(Handle);
		}
		catch (...)
		{
			// Keep processing the rest of this batch. A failed retirement
			// leaves ownership with the device until its final drain.
			(void)Context.CheckExecution(VK_ERROR_UNKNOWN);
		}
	}

	[[nodiscard]] bool IsAcceptingCalls() const noexcept
	{
		return !bStopping.load(std::memory_order_acquire) && Server.IsRunning()
			&& Context.GetFault() == ERHIDeviceFault::None;
	}

	// Recheck on the owner thread as stop or a previous failed submission can overtake a caller.
	template<class F>
	auto InvokeLive(F&& Job) -> std::invoke_result_t<F>
	{
		using TResult = std::invoke_result_t<F>;
		return Server.Invoke([this, Fn = std::forward<F>(Job)]() mutable -> TResult
		{
			if (!IsAcceptingCalls())
			{
				if constexpr (std::is_same_v<TResult, std::uint32_t>) { return UINT32_MAX; }
				else { return TResult(); }
			}
			return Fn();
		});
	}

	[[nodiscard]] bool InitializeOnServer(std::size_t InFramesInFlight,
		std::size_t ParallelWorkerSlots, const FVulkanCapabilityMask& CapabilityMask, bool bEnableValidation,
		HAL::FWindowSurface&& InSurface);
	bool ShutdownOnServer();

	// Presentation surface management (RHI server thread only)
	void DetachSurfaceOnServer();
	void ReleaseSurfaceOnServer();
	void InvalidateSwapchainFramebuffersOnServer();
	void ClearAcquiredSwapchainOnServer(std::size_t Slot);
	void ClearAllAcquiredSwapchainsOnServer();
	[[nodiscard]] FRHITextureHandle AcquireSwapchainTextureOnServer(std::size_t Slot);
	[[nodiscard]] bool AttachSurfaceOnServer(HAL::FWindowSurface&& NewSurface);
	[[nodiscard]] bool SyncPresentationSurfaceOnServer(int VSync, bool bAllowSwapchainCreate, bool bPublish = true);
	bool ScheduleSurfaceWatchOnServer();
	void StopSurfaceWatchOnServer();
	bool DrainPresentationQueue();
	bool AnyImageAcquired() const;
	bool PresentOnServer(std::uint32_t ImageIndex, ERHIPresentationResult& Presentation);
	void AbandonImageOnServer(std::size_t Slot);
	bool PreparePresentation(std::size_t Slot, const FRHIPresentRequest& Request, std::uint32_t& ImageIndex,
		ERHIPresentationResult& Presentation);
	bool CanBlitToSurface(FRHITextureHandle Source);
	VkFormat VerifiedBlitFormat = VK_FORMAT_UNDEFINED;
	bool RebuildIfNeeded(const HAL::FWindowSurfaceState& State, int VSync);

	[[nodiscard]] bool CreateFrameSyncObjects();
	void               DestroyFrameSyncObjects();

	[[nodiscard]] bool SubmitBatchesOnServer(std::size_t Slot,
		std::span<const FRHISubmitBatch> Batches, std::span<FRHIQueuePoint> Outputs, FRHISubmitResult& Result);
	[[nodiscard]] bool SubmitWithoutPresent(std::size_t Slot,
		const std::vector<VkCommandBuffer>& CommandBuffers);
	bool RecordPresentBlit(std::size_t Slot, std::uint32_t ImageIndex,
		FRHITextureHandle PresentSrcTexture);

	[[nodiscard]] bool CreateTimestampQueryPools();
	void               DestroyTimestampQueryPools();
	void               CaptureTimestamps(std::size_t Slot, std::uint32_t Count);

	[[nodiscard]] FVulkanCapabilityMask ReadCapabilityMask() const;
	[[nodiscard]] bool                  ReadValidationRequest() const;
	[[nodiscard]] int                   ReadVSyncRequest() const noexcept { return bRequestedVSync.load(std::memory_order_acquire) ? 1 : 0; }
	void                                PublishSwapchainState();

	void AdvanceSubmittedEpoch(std::size_t Slot, bool Graphics = true, bool Compute = false) noexcept;
	void RefreshCompletedEpoch(std::uint64_t PollThrough) noexcept;
	void PublishSlotCompletion(std::size_t Slot) noexcept;
	void PublishAllEpochsComplete() noexcept;
	void ResetFrameEpochs() noexcept;

	[[nodiscard]] bool CreateAsyncComputeObjects();
	void               DestroyAsyncComputeObjects();
	[[nodiscard]] bool SubmitAsyncComputeOnServer(FRHICommandListHandle CommandList,
		FRHIQueuePoint& OutPoint);
	void               PollAsyncCompletionsOnServer(bool Flush = true) noexcept;

	static constexpr std::size_t KAsyncComputeFenceRing = 8;

	const FServiceRegistry*   Services = nullptr;
	FThreadedServer           Server{ "RHI" };
	std::atomic<bool>         bRequestedVSync{true};
	std::uint64_t AcquireTimeoutNs = 0;
	bool bIdleConfirmed = false;
	VkResult DrainDevice()
	{
		if (bIdleConfirmed && Context.GetFault() == ERHIDeviceFault::None) { return VK_SUCCESS; }
		const auto Result = Context.WaitDeviceIdle();
		bIdleConfirmed = Result == VK_SUCCESS;
		return Result;
	}
	FVulkanContext            Context;
	FVulkanResourceManager    Resources;
	FVulkanCommandListManager CommandLists;
	FVulkanSwapchain          Swapchain;

	// Presentation surface lease owned strictly on the RHI server thread once attached.
	HAL::FWindowSurface ActiveSurface{};
	std::uint64_t       ActiveSurfaceGeneration = 0;
	std::uint64_t       LastObservedRevision    = 0;
	std::uint64_t       SurfaceWatchEpoch       = 0;
	bool bDetachPending = false;
	bool bPresentationPaused = false;
	FThreadedServer     SurfaceWatcher{ "RHISurface" };
	std::atomic<bool>   bCancelWatch{ true };

	std::size_t       FramesInFlight = 0;
	std::size_t       WorkerSlots    = 0;
	std::atomic<bool> bInitialized{ false };
	std::atomic<bool> bStopping{ false };
	std::atomic<bool> bStopFailed{ false };
	std::atomic<bool> bStopDrained{ false };

	std::atomic<bool>          bResizeRequested{ false };

	FRHIExtent2D LastSubmitWindowExtent{};

	mutable std::mutex SwapchainInfoMutex;
	FRHISwapchainInfo  CachedSwapchainInfo{};

	struct FAcquiredSwapchainSlot
	{
		bool              bAcquired  = false;
		std::uint32_t     ImageIndex = 0;
		FRHITextureHandle Handle{};
	};
	std::array<FAcquiredSwapchainSlot, KMaxFramesInFlight> AcquiredSwapchainSlots{};

	// Server-owned. Each queue contributes a fence only if it received batches.
	struct FFrameFences
	{
		VkFence Graphics = VK_NULL_HANDLE;
		VkFence Compute = VK_NULL_HANDLE;
		std::array<VkFence, 2> Pending{};
		std::uint32_t Count = 0;
	};
	std::vector<FFrameFences>    InFlightFences;
	std::vector<VkSemaphore>     ImageAvailableSemaphores;
	std::vector<VkCommandPool>   PresentCommandPools;
	std::vector<VkCommandBuffer> PresentCommandBuffers;

	// Probes never wait for the server. Only publication and short native status reads
	// share this lock. Slot ownership, cleanup and blocking waits stay on the server.
	mutable std::mutex ProbeMutex;
	mutable std::atomic<std::uint64_t> ObservedFrameEpoch{0};
	[[nodiscard]] bool ProbeSlot(std::size_t Slot) const noexcept;
	std::atomic<std::uint64_t> CurrentFrameEpoch{ 0 };
	std::atomic<std::uint64_t> CompletedFrameEpoch{ 0 };
	std::array<std::atomic<std::uint64_t>, KMaxFramesInFlight> SlotSubmittedEpoch{};
	std::array<std::atomic<bool>, KMaxFramesInFlight> SlotSubmitting{};
	std::array<std::atomic<bool>, KMaxFramesInFlight> SlotAdmitted{};
	mutable std::array<std::atomic<std::uint64_t>, KMaxFramesInFlight> SlotCompleteEpoch{};

	std::vector<VkQueryPool>                TimestampQueryPools;
	mutable std::mutex                      TimestampMutex;
	std::vector<std::vector<FRHIGpuInterval>> SlotIntervals;
	double TimestampPeriodNs = 0.0;
	std::uint64_t TimestampMask = 0;
	std::uint32_t MaxTimestampQueries = 0;
	std::array<std::uint32_t, KMaxFramesInFlight> SubmittedIntervals{};

	std::array<VkFence, KAsyncComputeFenceRing>       AsyncFences{};
	std::array<std::uint64_t, KAsyncComputeFenceRing> AsyncFenceEpochs{};
	std::array<FRHICommandListHandle, KAsyncComputeFenceRing> AsyncFenceLists{};
	std::atomic<std::uint64_t> CurrentAsyncEpoch{ 0 };
	std::atomic<std::uint64_t> CompletedAsyncEpoch{ 0 };
	PFN_vkGetSemaphoreCounterValue ReadCounter = nullptr;
	mutable std::array<std::atomic<std::uint64_t>, 2> ObservedPoints{};

	// Each queue is the sole signaler of both its timelines. Keeping internal
	// dependencies separate makes issued points contiguous without retaining history.
	struct FQueueProgress
	{
		VkSemaphore   Local = VK_NULL_HANDLE;
		VkSemaphore   Published = VK_NULL_HANDLE;
		std::uint64_t LocalValue = 0;
		std::uint64_t PublishedValue = 0;
	};
	std::array<FQueueProgress, 2> QueueProgress{};
	std::uint64_t QueueDeviceId = 0;

	// Read only on the server or under ProbeMutex. Only the server publishes new points.
	[[nodiscard]] bool IsValidQueueWait(FRHIQueuePoint Point) const noexcept
	{
		if (!Point.Value && !Point.DeviceId && Point.Queue == ERHIQueueType::Graphics) return true;
		if (!Point.IsValid() || Point.DeviceId != QueueDeviceId) return false;
		const auto Source = static_cast<std::size_t>(Point.Queue);
		// The low bit tags the issuing queue. Only exported, already accepted
		// points are legal. No operation can wait for itself or a future submit.
		const auto Ordinal = Point.Value >> 1;
		return (Point.Value & 1u) == Source && Ordinal && Ordinal <= QueueProgress[Source].PublishedValue;
	}
};

// ── Module lifecycle ───────────────────────────────────────────────────────────────────────

bool FVulkanRHIModule::Startup(FModuleContext& ModuleContext)
{
	Services = &ModuleContext.Services;
	bStopping.store(false, std::memory_order_release);
	bStopFailed.store(false, std::memory_order_release);
	bStopDrained.store(false, std::memory_order_release);

	if (auto CVars = GetCVarRegistry(ModuleContext.Services))
	{
		(void)CVars->RegisterInt(KForceRenderPassFallbackCVar, 0,
			"1 = force cached VkRenderPass/VkFramebuffer fallback instead of Dynamic Rendering.",
			ECVarFlags::Shipping);
		(void)CVars->RegisterInt(KForceLegacySyncCVar, 0,
			"1 = force Vulkan 1.1 legacy pipeline barriers & queue submit instead of Synchronization2.",
			ECVarFlags::Shipping);
		(void)CVars->RegisterInt(KDisableBindlessCVar, 0,
			"1 = mask out Set 1 Bindless descriptor indexing capability.", ECVarFlags::Shipping);
		(void)CVars->RegisterInt(KDisableBDACVar, 0,
			"1 = mask out Buffer Device Address capability.", ECVarFlags::Shipping);
		(void)CVars->RegisterInt(KDisableAsyncComputeCVar, 0,
			"1 = mask out dedicated AsyncCompute queue family.", ECVarFlags::Shipping);
		(void)CVars->RegisterInt(KDisableDrawIndirectCountCVar, 0,
			"1 = mask out DrawIndirectCount capability.", ECVarFlags::Shipping);
		(void)CVars->RegisterInt(KDisableTimelineSemaphoreCVar, 0,
			"1 = mask out Timeline Semaphore capability.", ECVarFlags::Shipping);
#if MAHO_DO_CHECK
		(void)CVars->RegisterInt(KValidationCVar, 1,
			"1 = enable the Vulkan validation layer (Development only; Shipping never loads it).",
			ECVarFlags::None);
#endif
	}

	if (!Server.Initialize())
	{
		MAHO_RHI_LOG(Error, "RHI", "FThreadedServer(\"RHI\") failed to start");
		return false;
	}

	// Publish the owner last. A borrower of the resource view cannot initialize
	// a device while we are rolling back a conflicting owner registration.
	auto& Registry = ModuleContext.Services;
	auto* ResourceView = &ResourceAccess();
	try
	{
		if (Registry.Register<::Maho::IRHIResources>(ResourceView) && Registry.Register<IRHI>(this))
			return true;
	}
	catch (...) {}
	Registry.Unregister<::Maho::IRHIResources>(ResourceView);
	Server.Shutdown();
	MAHO_RHI_LOG(Error, "RHI", "resource or device service registration failed");
	return false;
}

void FVulkanRHIModule::RequestStop(FModuleContext&) noexcept
{
	const bool bFirst = !bStopping.exchange(true, std::memory_order_acq_rel);
	if (!bFirst)
	{
		return;
	}
	if (!Server.IsRunning())
	{
		bStopDrained.store(true, std::memory_order_release);
		return;
	}

	try
	{
		if (!Server.TryPost([this]() noexcept
			{
				try
				{
					// Stop private producers now. Borrowers may still be finishing CPU recording.
					// Command pools, resources and the surface lease live until final Shutdown.
					StopSurfaceWatchOnServer();
					const auto Drain = Context.IsInitialized() ? DrainDevice() : VK_SUCCESS;
					if (Context.CheckExecution(Drain) || Drain == VK_ERROR_DEVICE_LOST)
					{
						bStopDrained.store(true, std::memory_order_release);
						return;
					}
				}
				catch (...) {}
				bStopFailed.store(true, std::memory_order_release);
			}))
		{
			bStopFailed.store(true, std::memory_order_release);
		}
	}
	catch (...)
	{
		bStopFailed.store(true, std::memory_order_release);
	}
}

EModuleStopStatus FVulkanRHIModule::PollStop(FModuleContext&) noexcept
{
	if (bStopFailed.load(std::memory_order_acquire))
	{
		return EModuleStopStatus::Failed;
	}
	if (!Server.IsRunning())
	{
		return EModuleStopStatus::Ready;
	}
	if (!bStopDrained.load(std::memory_order_acquire))
	{
		return EModuleStopStatus::Pending;
	}
	return Server.IsIdle() ? EModuleStopStatus::Ready : EModuleStopStatus::Pending;
}

void FVulkanRHIModule::Shutdown(FModuleContext& ModuleContext)
{
	ModuleContext.Services.Unregister<IRHI>(this);
	ModuleContext.Services.Unregister<::Maho::IRHIResources>(&ResourceAccess());

	// The module manager has now observed quiescence AND the last service lease return.
	if (Server.IsRunning())
	{
		Server.Shutdown();
		(void)ShutdownOnServer();
	}

	Services = nullptr;
	MAHO_RHI_LOG(Info, "RHI", "Vulkan 1.1+ RHI plugin shut down");
}

// ── CVar queries ───────────────────────────────────────────────────────────────────────────

FVulkanCapabilityMask FVulkanRHIModule::ReadCapabilityMask() const
{
	FVulkanCapabilityMask Mask{};
	const FServiceRegistry& Registry = Services ? *Services : GetServiceRegistry();
	if (auto CVars = GetCVarRegistry(Registry))
	{
		const auto ReadFlag = [&CVars](const char* Name) -> bool
		{
			if (IConsoleVariable* Var = CVars->Find(Name))
			{
				return Var->GetInt() != 0;
			}
			return false;
		};
		Mask.bForceRenderPassFallback    = ReadFlag(KForceRenderPassFallbackCVar);
		Mask.bForceLegacySync            = ReadFlag(KForceLegacySyncCVar);
		Mask.bDisableBindless            = ReadFlag(KDisableBindlessCVar);
		Mask.bDisableBufferDeviceAddress = ReadFlag(KDisableBDACVar);
		Mask.bDisableAsyncCompute        = ReadFlag(KDisableAsyncComputeCVar);
		Mask.bDisableDrawIndirectCount   = ReadFlag(KDisableDrawIndirectCountCVar);
		Mask.bDisableTimelineSemaphore   = ReadFlag(KDisableTimelineSemaphoreCVar);
	}
	return Mask;
}

bool FVulkanRHIModule::ReadValidationRequest() const
{
#if MAHO_DO_CHECK
	const FServiceRegistry& Registry = Services ? *Services : GetServiceRegistry();
	if (auto CVars = GetCVarRegistry(Registry))
	{
		if (IConsoleVariable* Variable = CVars->Find(KValidationCVar))
		{
			return Variable->GetInt() != 0;
		}
	}
	return true;
#else
	return false;
#endif
}

// ── Presentation surface lifecycle (RHI server thread only) ───────────────────────────────

void FVulkanRHIModule::InvalidateSwapchainFramebuffersOnServer()
{
	const std::size_t Count = Swapchain.GetImageCount();
	for (std::size_t I = 0; I < Count; ++I)
	{
		const VkImageView View = Swapchain.GetImageView(static_cast<std::uint32_t>(I));
		if (View != VK_NULL_HANDLE)
		{
			Resources.InvalidateFramebuffersForView(View);
		}
	}
}

void FVulkanRHIModule::ClearAcquiredSwapchainOnServer(std::size_t Slot)
{
	if (Slot >= AcquiredSwapchainSlots.size())
	{
		return;
	}
	FAcquiredSwapchainSlot& Entry = AcquiredSwapchainSlots[Slot];
	if (Entry.Handle.IsValid())
	{
		Resources.UnregisterExternalSwapchainTexture(Entry.Handle);
	}
	Entry = FAcquiredSwapchainSlot{};
}

void FVulkanRHIModule::ClearAllAcquiredSwapchainsOnServer()
{
	for (std::size_t Slot = 0; Slot < AcquiredSwapchainSlots.size(); ++Slot)
	{
		ClearAcquiredSwapchainOnServer(Slot);
	}
}

void FVulkanRHIModule::DetachSurfaceOnServer()
{
	// Close new acquisitions even if a recorder still owns an old slot. The
	// last release consumes its semaphore and comes back here for physical teardown.
	bDetachPending = true;
	bPresentationPaused = false;
	if (AnyImageAcquired() || (Swapchain.IsValid() && !DrainPresentationQueue()))
	{
		PublishSwapchainState();
		return;
	}
	ReleaseSurfaceOnServer();
}

// Only after drain, or while rolling back an attachment before issuing its first image.
void FVulkanRHIModule::ReleaseSurfaceOnServer()
{
	StopSurfaceWatchOnServer();
	ClearAllAcquiredSwapchainsOnServer();
	InvalidateSwapchainFramebuffersOnServer();
	Swapchain.Shutdown();
	Context.DestroySurface();
	ActiveSurface.Reset();
	ActiveSurfaceGeneration = 0;
	LastObservedRevision    = 0;
	LastSubmitWindowExtent  = FRHIExtent2D{};
	bDetachPending = false;
	bResizeRequested.store(false, std::memory_order_release);
	PublishSwapchainState();
}

bool FVulkanRHIModule::AnyImageAcquired() const
{
	return std::any_of(AcquiredSwapchainSlots.begin(), AcquiredSwapchainSlots.end(),
		[](const auto& Entry) { return Entry.bAcquired; });
}

bool FVulkanRHIModule::DrainPresentationQueue()
{
	// Only the graphics queue touches WSI images. No device-wide wait for resize.
	return !AnyImageAcquired() && (bIdleConfirmed
		|| Context.CheckExecution(vkQueueWaitIdle(Context.GetGraphicsQueue())));
}

void FVulkanRHIModule::StopSurfaceWatchOnServer()
{
	++SurfaceWatchEpoch;
	bCancelWatch.store(true, std::memory_order_release);
	// Never release the surface lease while a reader can still be inside WaitForChange.
	if (SurfaceWatcher.IsRunning())
	{
		SurfaceWatcher.Shutdown();
	}
}

bool FVulkanRHIModule::ScheduleSurfaceWatchOnServer()
{
	if (!ActiveSurface || !IsAcceptingCalls() || !SurfaceWatcher.Initialize())
	{
		return false;
	}
	bCancelWatch.store(false, std::memory_order_release);
	const auto Epoch = SurfaceWatchEpoch;
	return SurfaceWatcher.TryPost([this, Epoch, Seen = LastObservedRevision]() mutable
	{
		// The watcher only reads the lease. All presentation mutations remain on the RHI server.
		while (!bCancelWatch.load(std::memory_order_acquire))
		{
			if (!ActiveSurface.WaitForChange(Seen, std::chrono::milliseconds(10)))
			{
				continue;
			}
			const auto State = ActiveSurface.GetState();
			Seen = State.Revision;
			if (bCancelWatch.load(std::memory_order_acquire))
			{
				break;
			}
			if (!Server.TryPost([this, Epoch]()
				{
					if (Epoch != SurfaceWatchEpoch || !ActiveSurface || !IsAcceptingCalls() || bDetachPending)
					{
						return;
					}
					const auto Live = ActiveSurface.GetState();
					if (Live.Revoking || Live.Lost)
					{
						DetachSurfaceOnServer();
					}
					else if (AnyImageAcquired() || bPresentationPaused)
					{
						// A resize can wait for the last outstanding slot. Revocation cannot.
						bResizeRequested.store(true, std::memory_order_release);
					}
					else if (!Live.CanPresent())
					{
						(void)SyncPresentationSurfaceOnServer(ReadVSyncRequest(), false);
					}
					else if (!Swapchain.IsValid()
						|| Live.Metrics.Generation != ActiveSurfaceGeneration
						|| Live.Metrics.PixelWidth != static_cast<int>(Swapchain.GetExtent().width)
						|| Live.Metrics.PixelHeight != static_cast<int>(Swapchain.GetExtent().height))
					{
						bResizeRequested.store(true, std::memory_order_release);
					}
				}))
			{
				(void)Context.CheckExecution(VK_ERROR_UNKNOWN);
				break;
			}
			if (State.Revoking || State.Lost)
			{
				break;
			}
		}
	});
}

bool FVulkanRHIModule::AttachSurfaceOnServer(HAL::FWindowSurface&& NewSurface)
{
	// Replacing a surface is explicit: failed attachment never destroys an existing lease.
	if (!NewSurface || ActiveSurface || bDetachPending || !IsAcceptingCalls()) return false;
	if (!Context.IsInitialized() || !Context.IsWsiEnabled())
	{
		MAHO_RHI_LOG(Error, "RHI", "AttachSurface rejected: device was initialized headless (WSI disabled)");
		NewSurface.Reset();
		return false;
	}

	const HAL::FWindowSurfaceState State = NewSurface.GetState();
	if (State.Revoking || State.Lost)
	{
		MAHO_RHI_LOG(Warn, "RHI", "AttachSurface rejected: surface is already revoking or lost");
		NewSurface.Reset();
		return false;
	}

	ActiveSurface           = std::move(NewSurface);
	ActiveSurfaceGeneration = State.Metrics.Generation;
	LastObservedRevision    = State.Revision;

	// The lease stays private until both native setup and observation succeed.
	// No image from this attempt has reached the GPU, even if setup throws.
	try
	{
		if (SyncPresentationSurfaceOnServer(ReadVSyncRequest(), true, false)
			&& ActiveSurface && ScheduleSurfaceWatchOnServer())
		{
#if defined(MAHO_TEST_RHI_EXECUTION)
			if (InjectOnce("AttachWatchException")) throw std::bad_alloc{};
#endif
			PublishSwapchainState();
			return true;
		}
	}
	catch (...) {}
	if (ActiveSurface) ReleaseSurfaceOnServer();
	return false;
}

bool FVulkanRHIModule::SyncPresentationSurfaceOnServer(int VSync, bool bAllowSwapchainCreate, bool bPublish)
{
	if (!ActiveSurface)
	{
		return true;
	}

	const HAL::FWindowSurfaceState State = ActiveSurface.GetState();
	LastObservedRevision                 = State.Revision;

	if (bDetachPending || State.Revoking || State.Lost)
	{
		MAHO_RHI_LOG(Info, "RHI", "presentation surface revoked/lost (revoking="
			<< State.Revoking << ", lost=" << State.Lost << "); releasing");
		DetachSurfaceOnServer();
		return true;
	}

	if (bPresentationPaused) return true;
	if (!State.CanPresent())
	{
		if (Swapchain.IsValid())
		{
			if (!DrainPresentationQueue())
			{
				return false;
			}
			ClearAllAcquiredSwapchainsOnServer();
			InvalidateSwapchainFramebuffersOnServer();
			(void)Swapchain.Recreate(0, 0, VSync);
			PublishSwapchainState();
		}
		return true;
	}

	HAL::FNativeWindow Native{};
	if (!ActiveSurface.TryGetNative(Native))
	{
		const HAL::FWindowSurfaceState After = ActiveSurface.GetState();
		if (After.Revoking || After.Lost)
		{
			DetachSurfaceOnServer();
		}
		else if (Swapchain.IsValid())
		{
			if (!DrainPresentationQueue())
			{
				return false;
			}
			ClearAllAcquiredSwapchainsOnServer();
			InvalidateSwapchainFramebuffersOnServer();
			(void)Swapchain.Recreate(0, 0, VSync);
			PublishSwapchainState();
		}
		return true;
	}

	const bool bGenerationChanged = (ActiveSurfaceGeneration != 0 && Native.Generation != ActiveSurfaceGeneration);
	if (Context.GetSurface() == VK_NULL_HANDLE || bGenerationChanged)
	{
		if (Swapchain.IsValid() && !DrainPresentationQueue())
		{
			return false;
		}
		ClearAllAcquiredSwapchainsOnServer();
		InvalidateSwapchainFramebuffersOnServer();
		Swapchain.Shutdown();
		if (!Context.CreateSurfaceFromNative(Native))
		{
			MAHO_RHI_LOG(Error, "RHI", "failed to create VkSurfaceKHR for attached FWindowSurface");
			return false;
		}
		ActiveSurfaceGeneration = Native.Generation;
	}

	if (bAllowSwapchainCreate && !Swapchain.IsValid())
	{
		const std::uint32_t W = static_cast<std::uint32_t>(std::max(0, State.Metrics.PixelWidth));
		const std::uint32_t H = static_cast<std::uint32_t>(std::max(0, State.Metrics.PixelHeight));
		if (W > 0 && H > 0)
		{
			Swapchain.Initialize(Context, W, H, VSync);
#if defined(MAHO_TEST_RHI_EXECUTION)
			if (!bPublish && InjectOnce("AttachSyncException")) throw std::bad_alloc{};
#endif
			if (!Swapchain.IsValid() && !Swapchain.IsMinimized())
			{
				bResizeRequested.store(true, std::memory_order_release);
			}
			else
			{
				bResizeRequested.store(false, std::memory_order_release);
			}
			if (bPublish) PublishSwapchainState();
		}
	}

	return true;
}

// ── Device lifetime ────────────────────────────────────────────────────────────────────────

bool FVulkanRHIModule::Initialize(FRHIInitDesc&& Desc) try
{
	if (bInitialized.load(std::memory_order_acquire))
	{
		Desc.Surface.Reset();
		return false;
	}
	if (!Server.IsRunning() || bStopping.load(std::memory_order_acquire))
	{
		MAHO_RHI_LOG(Error, "RHI", "Initialize called while RHI server is stopped or stopping");
		Desc.Surface.Reset();
		return false;
	}
	if (Desc.ParallelWorkerSlots == 0 || Desc.ParallelWorkerSlots > 4096)
	{
		Desc.Surface.Reset();
		return false;
	}
	if (Desc.FramesInFlight == 0 || Desc.FramesInFlight > KMaxFramesInFlight)
	{
		MAHO_RHI_LOG(Error, "RHI", "Initialize rejected K=" << Desc.FramesInFlight << " (allowed 1.."
			<< KMaxFramesInFlight << ")");
		Desc.Surface.Reset();
		return false;
	}

	const FVulkanCapabilityMask CapabilityMask    = ReadCapabilityMask();
	const bool                  bEnableValidation = ReadValidationRequest();

	// Invoke can wake its caller before destroying the callable. Own a refused
	// lease here, so its release never depends on cleanup of server captures.
	auto Surface = std::move(Desc.Surface);
	const bool bOk = Server.Invoke([this,
		InFramesInFlight = Desc.FramesInFlight,
		InWorkerSlots    = Desc.ParallelWorkerSlots,
		TimeoutMs        = Desc.AcquireTimeoutMs,
		InitialVSync     = Desc.bVSync,
		CapabilityMask,
		bEnableValidation,
		&Surface]() -> bool
	{
		if (bInitialized.load() || bStopping.load()) { return false; }
		bIdleConfirmed = false;
		VerifiedBlitFormat = VK_FORMAT_UNDEFINED;
		AcquireTimeoutNs = static_cast<std::uint64_t>(TimeoutMs) * 1000000u;
		SetVSync(InitialVSync);
		try
		{
			if (InitializeOnServer(InFramesInFlight, InWorkerSlots, CapabilityMask,
				bEnableValidation, std::move(Surface))) return true;
		}
		catch (...) {} // A partially created device has no submissions or external borrowers.
		bIdleConfirmed = true;
		(void)ShutdownOnServer();
		Surface.Reset();
		return false;
	});

	if (!bOk)
	{
		MAHO_RHI_LOG(Error, "RHI", "device initialization failed");
	}
	return bOk;
}
catch (...)
{
	// Failed to marshal the request. The server handles all partial-device rollback.
	Desc.Surface.Reset();
	return false;
}

bool FVulkanRHIModule::InitializeOnServer(std::size_t InFramesInFlight,
	std::size_t ParallelWorkerSlots, const FVulkanCapabilityMask& CapabilityMask, bool bEnableValidation,
	HAL::FWindowSurface&& InSurface)
{
	const bool bHeadlessMode = !static_cast<bool>(InSurface);
	FramesInFlight           = InFramesInFlight;
	WorkerSlots              = ParallelWorkerSlots;
	ResetFrameEpochs();

	HAL::FNativeWindow InitialNative{};
	bool bHasInitialNative = false;
	HAL::FWindowSurfaceState InitialState{};
	if (!bHeadlessMode)
	{
		InitialState = InSurface.GetState();
		if (InitialState.Revoking || InitialState.Lost)
		{
			MAHO_RHI_LOG(Error, "RHI", "Initialize rejected a revoking/lost FWindowSurface");
			InSurface.Reset();
			return false;
		}
		if (InitialState.CanPresent())
		{
			bHasInitialNative = InSurface.TryGetNative(InitialNative);
		}
	}

	if (!Context.Initialize(bHeadlessMode, CapabilityMask, bEnableValidation,
			bHasInitialNative ? &InitialNative : nullptr, FramesInFlight))
	{
		InSurface.Reset();
		return false;
	}

	if (!Resources.Initialize(Context, FramesInFlight)) return false;
	CommandLists.Initialize(Context, Resources, FramesInFlight, WorkerSlots);

	if (!CreateFrameSyncObjects()) return false;
#if defined(MAHO_TEST_RHI_EXECUTION)
	if (InjectOnce("InitException")) throw std::bad_alloc{};
#endif
	if (!CreateTimestampQueryPools())
	{
		MAHO_RHI_LOG(Warn, "RHI", "GPU timestamps are unavailable on this device; per-pass profiling is off");
	}
	if (!CreateAsyncComputeObjects()) return false;

	if (!bHeadlessMode)
	{
		ActiveSurface           = std::move(InSurface);
		ActiveSurfaceGeneration = bHasInitialNative ? InitialNative.Generation : InitialState.Metrics.Generation;
		LastObservedRevision    = InitialState.Revision;

		if (Context.GetSurface() != VK_NULL_HANDLE)
		{
			const std::uint32_t W = static_cast<std::uint32_t>(std::max(0, InitialState.Metrics.PixelWidth));
			const std::uint32_t H = static_cast<std::uint32_t>(std::max(0, InitialState.Metrics.PixelHeight));
			if (W > 0 && H > 0)
			{
				Swapchain.Initialize(Context, W, H, ReadVSyncRequest());
				if (!Swapchain.IsValid() && !Swapchain.IsMinimized())
				{
					MAHO_RHI_LOG(Error, "RHI", "initial swapchain creation failed (" << W << "x" << H << ")");
					return false;
				}
			}
		}

		if (!ScheduleSurfaceWatchOnServer()) return false;
	}

	PublishSwapchainState();
	bInitialized.store(true, std::memory_order_release);
	return true;
}

bool FVulkanRHIModule::AttachSurface(HAL::FWindowSurface&& Surface) try
{
	// The caller owns the candidate until the server moves it to ActiveSurface.
	// A rejected call (including a stop raced in InvokeLive) releases it before return.
	auto Candidate = std::move(Surface);
	if (!Candidate || !IsInitialized() || !IsAcceptingCalls()) return false;
	return InvokeLive([this, &Candidate]() { return AttachSurfaceOnServer(std::move(Candidate)); });
}
catch (...)
{
	return false;
}

ERHISurfaceStatus FVulkanRHIModule::DetachSurface()
{
	if (IsInitialized() && IsAcceptingCalls())
	{
		try
		{
			InvokeLive([this]() { if (ActiveSurface) DetachSurfaceOnServer(); });
		}
		catch (...) {}
	}
	return GetSwapchainInfo().Surface;
}

bool FVulkanRHIModule::CreateFrameSyncObjects()
{
	const VkDevice Device = Context.GetDevice();

	InFlightFences.assign(FramesInFlight, FFrameFences{});
	ImageAvailableSemaphores.assign(FramesInFlight, VK_NULL_HANDLE);
	PresentCommandPools.assign(FramesInFlight, VK_NULL_HANDLE);
	PresentCommandBuffers.assign(FramesInFlight, VK_NULL_HANDLE);

	VkFenceCreateInfo FenceInfo{};
	FenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	FenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;

	VkSemaphoreCreateInfo SemaphoreInfo{};
	SemaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

	for (std::size_t Slot = 0; Slot < FramesInFlight; ++Slot)
	{
		if (vkCreateFence(Device, &FenceInfo, nullptr, &InFlightFences[Slot].Graphics) != VK_SUCCESS
			|| (Context.Capabilities().bSupportsAsyncComputeBatches
				&& vkCreateFence(Device, &FenceInfo, nullptr, &InFlightFences[Slot].Compute) != VK_SUCCESS)
			|| vkCreateSemaphore(Device, &SemaphoreInfo, nullptr, &ImageAvailableSemaphores[Slot]) != VK_SUCCESS)
		{
			MAHO_RHI_LOG(Error, "RHI", "frame sync object creation failed for slot " << Slot);
			return false;
		}

		VkCommandPoolCreateInfo PoolInfo{};
		PoolInfo.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		PoolInfo.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		PoolInfo.queueFamilyIndex = Context.GetGraphicsFamily();
		if (vkCreateCommandPool(Device, &PoolInfo, nullptr, &PresentCommandPools[Slot]) != VK_SUCCESS)
		{
			MAHO_RHI_LOG(Error, "RHI", "present command pool creation failed for slot " << Slot);
			return false;
		}

		VkCommandBufferAllocateInfo AllocateInfo{};
		AllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		AllocateInfo.commandPool        = PresentCommandPools[Slot];
		AllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		AllocateInfo.commandBufferCount = 1;
		if (vkAllocateCommandBuffers(Device, &AllocateInfo, &PresentCommandBuffers[Slot]) != VK_SUCCESS)
		{
			MAHO_RHI_LOG(Error, "RHI", "present command buffer allocation failed for slot " << Slot);
			return false;
		}
	}
	return true;
}

bool FVulkanRHIModule::CreateTimestampQueryPools()
{
	DestroyTimestampQueryPools();

	TimestampPeriodNs   = 0.0;
	MaxTimestampQueries = 0;

	const VkPhysicalDevice PhysicalDevice = Context.GetPhysicalDevice();
	if (PhysicalDevice == VK_NULL_HANDLE || Context.GetDevice() == VK_NULL_HANDLE)
	{
		return false;
	}

	VkPhysicalDeviceProperties Properties{};
	vkGetPhysicalDeviceProperties(PhysicalDevice, &Properties);
	if (!(Properties.limits.timestampPeriod > 0.0f))
	{
		return false;
	}

	std::uint32_t FamilyCount = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(PhysicalDevice, &FamilyCount, nullptr);
	if (FamilyCount == 0)
	{
		return false;
	}
	std::vector<VkQueueFamilyProperties> Families(FamilyCount);
	vkGetPhysicalDeviceQueueFamilyProperties(PhysicalDevice, &FamilyCount, Families.data());

	const std::uint32_t GraphicsFamily = Context.GetGraphicsFamily();
	if (GraphicsFamily >= Families.size() || Families[GraphicsFamily].timestampValidBits == 0)
	{
		return false;
	}

	const VkDevice Device = Context.GetDevice();

	VkQueryPoolCreateInfo PoolInfo{};
	PoolInfo.sType      = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
	PoolInfo.queryType  = VK_QUERY_TYPE_TIMESTAMP;
	PoolInfo.queryCount = KMaxTimestampQueriesPerSlot;

	TimestampQueryPools.assign(FramesInFlight, VK_NULL_HANDLE);
	for (std::size_t Slot = 0; Slot < FramesInFlight; ++Slot)
	{
		if (vkCreateQueryPool(Device, &PoolInfo, nullptr, &TimestampQueryPools[Slot]) != VK_SUCCESS)
		{
			MAHO_RHI_LOG(Error, "RHI", "timestamp query pool creation failed for slot " << Slot);
			DestroyTimestampQueryPools();
			return false;
		}
	}

	{
		const std::lock_guard Lock(TimestampMutex);
		SlotIntervals.resize(FramesInFlight);
	}
	CommandLists.SetTimestampPools(std::span<const VkQueryPool>(TimestampQueryPools));
	const auto Bits = Families[GraphicsFamily].timestampValidBits;
	TimestampMask = Bits >= 64 ? UINT64_MAX : (std::uint64_t{1} << Bits) - 1;
	TimestampPeriodNs   = static_cast<double>(Properties.limits.timestampPeriod);
	MaxTimestampQueries = KMaxTimestampQueriesPerSlot;

	MAHO_RHI_LOG(Info, "RHI", "GPU timestamps ready: " << MaxTimestampQueries << " queries x "
		<< FramesInFlight << " slots, " << TimestampPeriodNs << " ns/tick");
	return true;
}

void FVulkanRHIModule::DestroyTimestampQueryPools()
{
	const VkDevice Device = Context.GetDevice();
	if (Device != VK_NULL_HANDLE)
	{
		for (VkQueryPool& Pool : TimestampQueryPools)
		{
			if (Pool != VK_NULL_HANDLE)
			{
				vkDestroyQueryPool(Device, Pool, nullptr);
			}
			Pool = VK_NULL_HANDLE;
		}
	}
	TimestampQueryPools.clear();
	SubmittedIntervals.fill(0);
	const std::lock_guard Lock(TimestampMutex);
	SlotIntervals.clear();
	TimestampPeriodNs = 0.0;
	TimestampMask = 0;
	MaxTimestampQueries = 0;
}

void FVulkanRHIModule::CaptureTimestamps(std::size_t Slot, std::uint32_t Count)
{
	if (Slot >= TimestampQueryPools.size() || !MaxTimestampQueries) return;
	if (!Count)
	{
		const std::lock_guard Lock(TimestampMutex);
		SlotIntervals[Slot].clear();
		return;
	}

	// Only submitted reset/write pairs are visible. The frame fence is complete,
	// so read availability without a waiting query or a device-wide drain.
	struct FSample { std::uint64_t Ticks, Available; };
	std::array<FSample, KMaxTimestampQueriesPerSlot> Samples;
	const auto Result = vkGetQueryPoolResults(Context.GetDevice(), TimestampQueryPools[Slot], 0,
		2u * Count, sizeof(Samples), Samples.data(), sizeof(FSample),
		VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
	if (Result != VK_SUCCESS && Result != VK_NOT_READY)
	{
		(void)Context.CheckExecution(Result);
		const std::lock_guard Lock(TimestampMutex);
		SlotIntervals[Slot].clear();
		return;
	}
	const std::lock_guard Lock(TimestampMutex);
	auto& Intervals = SlotIntervals[Slot];
	Intervals.resize(Count);
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		const auto& First = Samples[2u * Index];
		const auto& Last = Samples[2u * Index + 1u];
		const bool bReady = First.Available && Last.Available;
		const auto Delta = bReady ? (Last.Ticks - First.Ticks) & TimestampMask : 0;
		Intervals[Index] = {static_cast<double>(Delta) * TimestampPeriodNs, bReady};
	}
}

std::uint32_t FVulkanRHIModule::ReadGpuIntervals(std::size_t Slot, std::span<FRHIGpuInterval> Out) const
{
	const std::lock_guard Lock(TimestampMutex);
	if (Slot >= SlotIntervals.size() || Out.empty()) return 0;
	const auto Count = (std::min)(Out.size(), SlotIntervals[Slot].size());
	std::copy_n(SlotIntervals[Slot].begin(), Count, Out.begin());
	return static_cast<std::uint32_t>(Count);
}

void FVulkanRHIModule::DestroyFrameSyncObjects()
{
	const VkDevice Device = Context.GetDevice();
	if (Device != VK_NULL_HANDLE)
	{
		for (VkCommandPool Pool : PresentCommandPools)
		{
			if (Pool != VK_NULL_HANDLE)
			{
				vkDestroyCommandPool(Device, Pool, nullptr);
			}
		}
		for (const auto& Fences : InFlightFences)
		{
			if (Fences.Graphics) vkDestroyFence(Device, Fences.Graphics, nullptr);
			if (Fences.Compute) vkDestroyFence(Device, Fences.Compute, nullptr);
		}
		for (VkSemaphore Semaphore : ImageAvailableSemaphores)
		{
			if (Semaphore != VK_NULL_HANDLE)
			{
				vkDestroySemaphore(Device, Semaphore, nullptr);
			}
		}
	}

	InFlightFences.clear();
	ImageAvailableSemaphores.clear();
	PresentCommandPools.clear();
	PresentCommandBuffers.clear();
	DestroyTimestampQueryPools();
}

// ── Frame epochs ───────────────────────────────────────────────────────────────────────────

// ProbeMutex prevents a slot's pending set from being retired or reused under a
// query. A fence leaves this set before reset. A query never releases list references.
bool FVulkanRHIModule::ProbeSlot(std::size_t Slot) const noexcept
{
	const auto Epoch = SlotSubmittedEpoch[Slot].load(std::memory_order_relaxed);
	if (SlotCompleteEpoch[Slot].load(std::memory_order_relaxed) >= Epoch) return true;
	const auto& Fences = InFlightFences[Slot];
	if (!Fences.Count) return false;
	for (std::uint32_t I = 0; I < Fences.Count; ++I)
	{
		const auto Status = vkGetFenceStatus(Context.GetDevice(), Fences.Pending[I]);
		if (Status == VK_NOT_READY || !Context.CheckExecution(Status)) return false;
	}
	SlotCompleteEpoch[Slot].store(Epoch, std::memory_order_release);
	return true;
}

bool FVulkanRHIModule::IsSlotComplete(std::size_t Slot) const noexcept
{
	if (!IsInitialized() || Slot >= FramesInFlight || GetDeviceFault() != ERHIDeviceFault::None
		|| SlotSubmitting[Slot].load(std::memory_order_acquire)) return false;
	const auto Submitted = SlotSubmittedEpoch[Slot].load(std::memory_order_acquire);
	if (SlotCompleteEpoch[Slot].load(std::memory_order_acquire) >= Submitted) return true;

	const std::unique_lock Probe(ProbeMutex, std::try_to_lock);
	return Probe && !SlotSubmitting[Slot].load(std::memory_order_acquire) && ProbeSlot(Slot);
}

FRHIFramePoint FVulkanRHIModule::GetCompletedFramePoint() const noexcept
{
	if (!IsInitialized()) return {};
	const auto Published = [this]()
	{
		return FRHIFramePoint{QueueDeviceId, (std::max)(CompletedFrameEpoch.load(std::memory_order_acquire),
			ObservedFrameEpoch.load(std::memory_order_acquire))};
	};
	const auto Known = Published();
	if (Known.Epoch >= GetCurrentFrameEpoch() || GetDeviceFault() != ERHIDeviceFault::None) return Known;
	const std::unique_lock Probe(ProbeMutex, std::try_to_lock);
	if (!Probe) return Published();
	auto Complete = GetCurrentFrameEpoch();
	for (std::size_t Slot = 0; Slot < FramesInFlight; ++Slot)
	{
		const auto Epoch = SlotSubmittedEpoch[Slot].load(std::memory_order_relaxed);
		if (Epoch && Epoch <= Complete && !ProbeSlot(Slot)) Complete = Epoch - 1;
	}
	ObservedFrameEpoch.store(Complete, std::memory_order_release);
	return {QueueDeviceId, Complete};
}

void FVulkanRHIModule::AdvanceSubmittedEpoch(std::size_t Slot, bool Graphics, bool Compute) noexcept
{
	if (Slot >= KMaxFramesInFlight)
	{
		return;
	}
	const std::lock_guard Publish(ProbeMutex);
	const std::uint64_t Epoch = CurrentFrameEpoch.fetch_add(1, std::memory_order_acq_rel) + 1;
	bIdleConfirmed = false;
	auto& Fences = InFlightFences[Slot];
	Fences.Count = 0;
	if (Graphics) Fences.Pending[Fences.Count++] = Fences.Graphics;
	if (Compute) Fences.Pending[Fences.Count++] = Fences.Compute;
	SlotSubmittedEpoch[Slot].store(Epoch, std::memory_order_release);
	Resources.SetSubmittedEpochs(Epoch, CurrentAsyncEpoch.load(std::memory_order_relaxed));
	SlotSubmitting[Slot].store(false, std::memory_order_release);
	SlotAdmitted[Slot] = false;
}

void FVulkanRHIModule::PublishSlotCompletion(std::size_t Slot) noexcept
{
	const std::lock_guard Retire(ProbeMutex);
	InFlightFences[Slot].Count = 0;
	SlotCompleteEpoch[Slot].store(SlotSubmittedEpoch[Slot].load(std::memory_order_relaxed),
		std::memory_order_release);
}

void FVulkanRHIModule::RefreshCompletedEpoch(std::uint64_t PollThrough) noexcept
{
	// A newer graphics frame can finish before an earlier compute frame.
	// Poll older gaps only, so a slot the caller stops reusing cannot pin deletes.
	auto CompleteThrough = CurrentFrameEpoch.load(std::memory_order_relaxed);
	for (std::size_t Slot = 0; Slot < InFlightFences.size(); ++Slot)
	{
		const auto& Fences = InFlightFences[Slot];
		if (!Fences.Count) continue;
		const auto Epoch = SlotSubmittedEpoch[Slot].load(std::memory_order_relaxed);
		bool Ready = SlotCompleteEpoch[Slot].load(std::memory_order_acquire) >= Epoch;
		if (!Ready && Epoch <= PollThrough)
		{
			const std::lock_guard Probe(ProbeMutex);
			Ready = ProbeSlot(Slot);
			if (GetDeviceFault() != ERHIDeviceFault::None) return;
		}
		if (Ready)
		{
			CommandLists.ReleaseSlotReferences(Slot);
			PublishSlotCompletion(Slot);
			continue;
		}
		CompleteThrough = (std::min)(CompleteThrough, Epoch - 1);
	}
	CompletedFrameEpoch.store(CompleteThrough, std::memory_order_release);
}

void FVulkanRHIModule::PublishAllEpochsComplete() noexcept
{
	for (std::size_t Slot = 0; Slot < InFlightFences.size(); ++Slot)
	{
		if (!InFlightFences[Slot].Count) continue;
		CommandLists.ReleaseSlotReferences(Slot);
		PublishSlotCompletion(Slot);
	}
	CompletedFrameEpoch.store(CurrentFrameEpoch.load(std::memory_order_relaxed), std::memory_order_release);
}

void FVulkanRHIModule::ResetFrameEpochs() noexcept
{
	ObservedFrameEpoch.store(0, std::memory_order_release);
	CurrentFrameEpoch.store(0, std::memory_order_release);
	CompletedFrameEpoch.store(0, std::memory_order_release);
	for (std::size_t Slot = 0; Slot < KMaxFramesInFlight; ++Slot)
	{
		SlotSubmittedEpoch[Slot].store(0, std::memory_order_release);
		SlotSubmitting[Slot].store(false, std::memory_order_release);
		SlotAdmitted[Slot] = false;
		SlotCompleteEpoch[Slot].store(0, std::memory_order_release);
	}
}

// ── Async compute ──────────────────────────────────────────────────────────────────────────

bool FVulkanRHIModule::CreateAsyncComputeObjects()
{
	DestroyAsyncComputeObjects();

	if (!Context.IsInitialized() || Context.GetDevice() == VK_NULL_HANDLE)
	{
		return false;
	}
	if (!CommandLists.InitializeAsync())
	{
		MAHO_RHI_LOG(Error, "RHI", "the async-compute command pool could not be created");
		return false;
	}

	VkFenceCreateInfo FenceInfo{};
	FenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	FenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;

	for (std::size_t Index = 0; Index < KAsyncComputeFenceRing; ++Index)
	{
		if (vkCreateFence(Context.GetDevice(), &FenceInfo, nullptr, &AsyncFences[Index]) != VK_SUCCESS)
		{
			MAHO_RHI_LOG(Error, "RHI", "async-compute fence " << Index << " creation failed");
			AsyncFences[Index] = VK_NULL_HANDLE;
			DestroyAsyncComputeObjects();
			return false;
		}
		AsyncFenceEpochs[Index] = 0;
	}

	CurrentAsyncEpoch.store(0, std::memory_order_release);
	CompletedAsyncEpoch.store(0, std::memory_order_release);
	for (auto& Point : ObservedPoints) Point.store(0, std::memory_order_relaxed);
	ReadCounter = nullptr;
	static std::atomic<std::uint64_t> NextDeviceId{1};
	QueueDeviceId = NextDeviceId.fetch_add(1, std::memory_order_relaxed);
	if (!QueueDeviceId) return false;

	if (Context.Capabilities().bSupportsAsyncComputeBatches)
	{
		const auto Name = Context.Support().bKhrTimelineSemaphore
			? "vkGetSemaphoreCounterValueKHR" : "vkGetSemaphoreCounterValue";
		ReadCounter = reinterpret_cast<PFN_vkGetSemaphoreCounterValue>(
			vkGetDeviceProcAddr(Context.GetDevice(), Name));
		if (!ReadCounter) return false;
		VkSemaphoreTypeCreateInfo TypeInfo{};
		TypeInfo.sType         = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
		TypeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
		TypeInfo.initialValue  = 0;

		VkSemaphoreCreateInfo SemInfo{};
		SemInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
		SemInfo.pNext = &TypeInfo;
		for (auto& Queue : QueueProgress)
		{
			if (vkCreateSemaphore(Context.GetDevice(), &SemInfo, nullptr, &Queue.Local) != VK_SUCCESS
				|| vkCreateSemaphore(Context.GetDevice(), &SemInfo, nullptr, &Queue.Published) != VK_SUCCESS)
			{
				DestroyAsyncComputeObjects();
				return false;
			}
		}
	}
	return true;
}

void FVulkanRHIModule::DestroyAsyncComputeObjects()
{
	const VkDevice Device = Context.GetDevice();
	if (Device != VK_NULL_HANDLE)
	{
		QueueDeviceId = 0;
		for (auto& Queue : QueueProgress)
		{
			if (Queue.Local) vkDestroySemaphore(Device, Queue.Local, nullptr);
			if (Queue.Published) vkDestroySemaphore(Device, Queue.Published, nullptr);
			Queue = {};
		}
		for (VkFence& Fence : AsyncFences)
		{
			if (Fence != VK_NULL_HANDLE)
			{
				vkDestroyFence(Device, Fence, nullptr);
			}
			Fence = VK_NULL_HANDLE;
		}
	}
	AsyncFenceEpochs.fill(0);
	CurrentAsyncEpoch.store(0, std::memory_order_release);
	CompletedAsyncEpoch.store(0, std::memory_order_release);
	CommandLists.ShutdownAsync();
}

void FVulkanRHIModule::PollAsyncCompletionsOnServer(bool Flush) noexcept
{
	const VkDevice Device = Context.GetDevice();
	if (Device == VK_NULL_HANDLE)
	{
		return;
	}

	std::uint64_t       Completed = CompletedAsyncEpoch.load(std::memory_order_acquire);
	const std::uint64_t Current   = CurrentAsyncEpoch.load(std::memory_order_acquire);

	while (Completed < Current)
	{
		const std::uint64_t Next  = Completed + 1;
		const std::size_t   Index = static_cast<std::size_t>(Next % KAsyncComputeFenceRing);
		if (AsyncFenceEpochs[Index] != Next || AsyncFences[Index] == VK_NULL_HANDLE)
		{
			break;
		}
		const VkResult Status = vkGetFenceStatus(Device, AsyncFences[Index]);
		if (Status == VK_NOT_READY || !Context.CheckExecution(Status))
		{
			break;
		}
		CommandLists.CompleteAsync(AsyncFenceLists[Index]);
		++Completed;
	}

	if (Completed != CompletedAsyncEpoch.load(std::memory_order_relaxed))
	{
		CompletedAsyncEpoch.store(Completed, std::memory_order_release);
		// A headless app may switch permanently to standalone compute.
		RefreshCompletedEpoch(GetCurrentFrameEpoch());
		if (Flush) Resources.FlushDeferredDeletes(CompletedFrameEpoch.load(std::memory_order_relaxed), Completed);
	}
}

bool FVulkanRHIModule::SubmitAsyncComputeOnServer(FRHICommandListHandle CommandList,
	FRHIQueuePoint& OutPoint)
{
	OutPoint = {};
	if (!Context.IsInitialized() || Context.GetDevice() == VK_NULL_HANDLE)
	{
		return false;
	}

	FCommandListSubmission Submission;
	VkCommandBuffer NativeCommandBuffer = VK_NULL_HANDLE;
	if (!CommandLists.ResolveAsync(CommandList, NativeCommandBuffer, Submission)
		|| NativeCommandBuffer == VK_NULL_HANDLE)
	{
		MAHO_RHI_LOG(Error, "RHI", "SubmitAsyncCompute rejected invalid or repeated async command list "
			<< CommandList.Index << "/" << CommandList.Generation);
		return false;
	}

	const VkQueue Queue = Context.GetComputeQueue();
	if (Queue == VK_NULL_HANDLE)
	{
		return false;
	}

	const VkDevice Device = Context.GetDevice();
	PollAsyncCompletionsOnServer();

	const std::uint64_t Epoch = CurrentAsyncEpoch.load(std::memory_order_acquire) + 1;
	const auto Type = Context.HasDedicatedComputeQueue() ? ERHIQueueType::AsyncCompute : ERHIQueueType::Graphics;
	auto& Progress = QueueProgress[static_cast<std::size_t>(Type)];
	if (!Epoch || Progress.PublishedValue >= (UINT64_MAX >> 1)) return false;
	const auto Ordinal = Progress.PublishedValue + 1;
	const std::size_t   Index = static_cast<std::size_t>(Epoch % KAsyncComputeFenceRing);

	// Bounded backpressure. A full async ring never blocks the graphics submission server.
	if (!IsAcceptingCalls() || AsyncFenceEpochs[Index] > CompletedAsyncEpoch.load(std::memory_order_acquire)
		|| !AsyncFences[Index]) return false;
	{
		// A prior non-timeline query must finish before this fence can be reset.
		const std::lock_guard Reset(ProbeMutex);
		if (!Context.CheckExecution(vkResetFences(Device, 1, &AsyncFences[Index]))) return false;
		AsyncFenceEpochs[Index] = 0;
	}

	VkSubmitInfo SubmitInfo{};
	VkTimelineSemaphoreSubmitInfo Timeline{};
	Timeline.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
	if (Progress.Published)
	{
		Timeline.signalSemaphoreValueCount = 1;
		Timeline.pSignalSemaphoreValues = &Ordinal;
		SubmitInfo.pNext = &Timeline;
		SubmitInfo.signalSemaphoreCount = 1;
		SubmitInfo.pSignalSemaphores = &Progress.Published;
	}
	SubmitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	SubmitInfo.commandBufferCount = 1;
	SubmitInfo.pCommandBuffers    = &NativeCommandBuffer;

	const VkResult Result = vkQueueSubmit(Queue, 1, &SubmitInfo, AsyncFences[Index]);
	if (Result != VK_SUCCESS)
	{
		MAHO_RHI_LOG(Error, "RHI", "async-compute vkQueueSubmit failed: " << static_cast<int>(Result));
		(void)Context.CheckExecution(Result);
		return false;
	}

	Submission.Commit();
	bIdleConfirmed = false;
	AsyncFenceLists[Index] = CommandList;
	{
		const std::lock_guard Publish(ProbeMutex);
		AsyncFenceEpochs[Index] = Epoch;
		Progress.PublishedValue = Ordinal;
	}
	Resources.SetSubmittedEpochs(GetCurrentFrameEpoch(), Epoch);
	CurrentAsyncEpoch.store(Epoch, std::memory_order_release);
	OutPoint = {Type, (Ordinal << 1) | static_cast<std::uint64_t>(Type), QueueDeviceId};
	PollAsyncCompletionsOnServer();
	return true;
}

bool FVulkanRHIModule::SubmitAsyncCompute(FRHICommandListHandle CommandList,
	FRHIQueuePoint& OutPoint)
{
	OutPoint = {};
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return false;
	}
	return InvokeLive([this, CommandList, &OutPoint]() -> bool
	{
		return SubmitAsyncComputeOnServer(CommandList, OutPoint);
	});
}

bool FVulkanRHIModule::IsQueuePointComplete(FRHIQueuePoint Point) const noexcept
{
	if (!IsInitialized() || !Point.IsValid() || Point.DeviceId != QueueDeviceId
		|| GetDeviceFault() != ERHIDeviceFault::None) return false;
	const auto Source = static_cast<std::size_t>(Point.Queue);
	const auto Ordinal = Point.Value >> 1;
	if (!Ordinal || (Point.Value & 1u) != Source) return false;
	auto& Known = ObservedPoints[Source];
	if (Ordinal <= Known.load(std::memory_order_acquire)) return true;

	const std::unique_lock Probe(ProbeMutex, std::try_to_lock);
	if (!Probe || !IsValidQueueWait(Point)) return false;
	auto Observed = Known.load(std::memory_order_relaxed);
	const auto& Progress = QueueProgress[Source];
	if (Progress.Published)
	{
		std::uint64_t Completed = 0;
		if (!Context.CheckExecution(ReadCounter(Context.GetDevice(), Progress.Published, &Completed))) return false;
		Observed = (std::min)(Completed, Progress.PublishedValue);
	}
	else
	{
		// Without published timelines only standalone submissions issue points.
		// Their ordinal is the fence-ring epoch, even on a shared graphics queue.
		Observed = (std::max)(Observed, CompletedAsyncEpoch.load(std::memory_order_acquire));
		while (Observed < Ordinal)
		{
			const auto Next = Observed + 1;
			const auto Index = static_cast<std::size_t>(Next % KAsyncComputeFenceRing);
			if (AsyncFenceEpochs[Index] != Next) return false;
			const auto Status = vkGetFenceStatus(Context.GetDevice(), AsyncFences[Index]);
			if (Status == VK_NOT_READY || !Context.CheckExecution(Status)) return false;
			Observed = Next;
		}
	}
	Known.store(Observed, std::memory_order_release);
	return Ordinal <= Observed;
}

IRHICommandList* FVulkanRHIModule::AcquireAsyncComputeCommandList()
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls()) return nullptr;
	return InvokeLive([this]() -> IRHICommandList*
	{
		if (!Context.IsInitialized())
		{
			return nullptr;
		}
		PollAsyncCompletionsOnServer();
		return IsAcceptingCalls() ? CommandLists.AcquireAsync() : nullptr;
	});
}

bool FVulkanRHIModule::DiscardAsyncComputeCommandList(FRHICommandListHandle CommandList)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls()) return false;
	return InvokeLive([this, CommandList]()
	{
		if (!CommandLists.DiscardAsync(CommandList)) return false;
		Resources.FlushDeferredDeletes(CompletedFrameEpoch.load(std::memory_order_relaxed), CompletedAsyncEpoch.load(std::memory_order_relaxed));
		return true;
	});
}

// ── Transient aliasing heaps ───────────────────────────────────────────────────────────────

FRHIMemoryRequirements FVulkanRHIModule::GetTextureMemoryRequirements(const FRHITextureDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return {};
	}
	return InvokeLive([this, &Desc]() { return Resources.GetTextureMemoryRequirements(Desc); });
}

FRHIMemoryRequirements FVulkanRHIModule::GetBufferMemoryRequirements(const FRHIBufferDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return {};
	}
	return InvokeLive([this, &Desc]() { return Resources.GetBufferMemoryRequirements(Desc); });
}

FRHIAliasingHeapHandle FVulkanRHIModule::CreateAliasingHeap(const FRHIMemoryRequirements& Requirements)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls()) return {};
	return InvokeLive([this, Requirements]() { return Resources.CreateAliasingHeap(Requirements); });
}

void FVulkanRHIModule::DestroyAliasingHeap(FRHIAliasingHeapHandle Heap) noexcept
{
	if (!Heap.IsValid() || !bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return;
	}
	try
	{
		InvokeLive([this, Heap]() { (void)Resources.DestroyAliasingHeap(Heap); });
	}
	catch (...)
	{
		// Keep ownership in the device tables if the server cannot accept retirement.
		if (IsAcceptingCalls()) (void)Context.CheckExecution(VK_ERROR_UNKNOWN);
	}
}

bool FVulkanRHIModule::CreateAliasedResources(FRHIAliasingHeapHandle Heap,
	std::span<FRHITexturePlacement> Textures, std::span<FRHIBufferPlacement> Buffers)
{
	if (!Heap.IsValid() || !IsInitialized() || !IsAcceptingCalls()) return false;
	const auto Occupied = [](const auto& Item) { return Item.Handle.Index || Item.Handle.Generation; };
	if (std::any_of(Textures.begin(), Textures.end(), Occupied)
		|| std::any_of(Buffers.begin(), Buffers.end(), Occupied)) return false;
	if (Textures.empty() && Buffers.empty()) return true;
	try
	{
		return InvokeLive([this, Heap, Textures, Buffers]()
		{
			const auto Create = [&]()
			{
				for (auto& Item : Textures)
				{
					Item.Handle = Resources.CreateAliasedTexture(Heap, Item.Offset, Item.Desc);
					if (!Item.Handle.IsValid()) return false;
				}
				for (auto& Item : Buffers)
				{
					Item.Handle = Resources.CreateAliasedBuffer(Heap, Item.Offset, Item.Desc);
					if (!Item.Handle.IsValid()) return false;
				}
				return IsAcceptingCalls();
			};
			try
			{
				if (Create()) return true;
			}
			catch (...) {}

			// The new handles have never been visible to GPU work. Roll back
			// here even if a fault or stop has closed public entry points.
			for (auto& Item : Buffers) RetireOnServer(std::exchange(Item.Handle, {}));
			for (auto& Item : Textures) RetireOnServer(std::exchange(Item.Handle, {}));
			return false;
		});
	}
	catch (...) { return false; }
}

void FVulkanRHIModule::DestroyResources(std::span<const FRHITextureHandle> Textures,
	std::span<const FRHIBufferHandle> Buffers) noexcept
{
	if ((Textures.empty() && Buffers.empty()) || !IsInitialized() || !IsAcceptingCalls()) return;
	try
	{
		// A partially submitted frame may have no published epoch after a
		// device fault. In that case the device drain owns the live pools.
		InvokeLive([this, Textures, Buffers]()
		{
			for (const auto Handle : Textures) RetireOnServer(Handle);
			for (const auto Handle : Buffers) RetireOnServer(Handle);
		});
	}
	catch (...)
	{
		if (IsAcceptingCalls()) (void)Context.CheckExecution(VK_ERROR_UNKNOWN);
	}
}

FRHISubmitResult FVulkanRHIModule::SubmitBatches(std::size_t Slot,
	std::span<const FRHISubmitBatch> Batches, std::span<FRHIQueuePoint> Outputs)
{
	if (!IsInitialized() || !IsAcceptingCalls()) return {};
	return InvokeLive([this, Slot, Batches, Outputs]()
	{
		FRHISubmitResult Result{ERHISubmitStatus::Rejected};
		try
		{
			if (SubmitBatchesOnServer(Slot, Batches, Outputs, Result))
				Result.Status = ERHISubmitStatus::Accepted;
			else if (Result.Status == ERHISubmitStatus::Rejected && GetDeviceFault() != ERHIDeviceFault::None)
				Result.Status = ERHISubmitStatus::Failed;
		}
		catch (...)
		{
			// A previous batch may already be executing. Never reuse this slot on failure.
			(void)Context.CheckExecution(VK_ERROR_UNKNOWN);
			if (Result.Status == ERHISubmitStatus::Rejected) Result.Status = ERHISubmitStatus::Failed;
		}
		return Result;
	});
}

bool FVulkanRHIModule::LoadPipelineCacheBytes(std::span<const std::byte> CacheBytes)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return false;
	}
	return InvokeLive([this, CacheBytes]() -> bool
	{
		return Resources.LoadPipelineCacheBytes(CacheBytes);
	});
}

bool FVulkanRHIModule::SavePipelineCacheBytes(std::vector<std::byte>& OutCacheBytes)
{
	OutCacheBytes.clear();
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return false;
	}
	return InvokeLive([this, &OutCacheBytes]() -> bool
	{
		return Resources.SavePipelineCacheBytes(OutCacheBytes);
	});
}

void FVulkanRHIModule::GetPipelineCacheStats(FRHIPipelineCacheStats& OutStats)
{
	OutStats = FRHIPipelineCacheStats{};
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return;
	}
	Resources.GetPipelineCacheStats(OutStats);
}

// ── Shutdown / WaitIdle / Resize ───────────────────────────────────────────────────────────

bool FVulkanRHIModule::ShutdownOnServer()
{
	StopSurfaceWatchOnServer();
	bDetachPending = false;
	bPresentationPaused = false;
	bResizeRequested.store(false, std::memory_order_release);
	LastSubmitWindowExtent = {};
	if (!Context.IsInitialized())
	{
		Context.Shutdown(); // A probe/instance may have succeeded before device selection failed.
		FramesInFlight = WorkerSlots = 0;
		PublishSwapchainState();
		ActiveSurface.Reset();
		ActiveSurfaceGeneration = 0;
		LastObservedRevision    = 0;
		bInitialized.store(false, std::memory_order_release);
		ResetFrameEpochs();
		return true;
	}

	const VkResult Drain = bStopDrained.load() ? VK_SUCCESS : DrainDevice();
	if (Context.CheckExecution(Drain))
	{
		if (Context.GetFault() == ERHIDeviceFault::None) { PublishAllEpochsComplete(); }
	}
	else if (Drain != VK_ERROR_DEVICE_LOST)
	{
		return false;
	}

	ClearAllAcquiredSwapchainsOnServer();
	InvalidateSwapchainFramebuffersOnServer();
	DestroyAsyncComputeObjects();
	CommandLists.Shutdown();
	Resources.Shutdown();
	Swapchain.Shutdown();
	DestroyFrameSyncObjects();
	Context.Shutdown();
	FramesInFlight = WorkerSlots = 0;

	// Release the window surface lease ONLY after every Vulkan swapchain & VkSurfaceKHR is destroyed.
	ActiveSurface.Reset();
	ActiveSurfaceGeneration = 0;
	LastObservedRevision    = 0;

	PublishSwapchainState();
	bInitialized.store(false, std::memory_order_release);
	ResetFrameEpochs();
	return true;
}

void FVulkanRHIModule::ShutdownDevice()
{
	if (!Server.IsRunning() || bStopping.load())
	{
		return;
	}
	try
	{
		Server.Invoke([this]() { if (!bStopping.load()) { (void)ShutdownOnServer(); } });
	}
	catch (...)
	{
		(void)Context.CheckExecution(VK_ERROR_UNKNOWN);
	}
}

bool FVulkanRHIModule::WaitIdle()
{
	if (!IsInitialized() || !IsAcceptingCalls())
	{
		return false;
	}
	try
	{
		return InvokeLive([this]()
		{
#if defined(MAHO_TEST_RHI_EXECUTION)
			if (InjectOnce("Idle")) { return Context.CheckExecution(VK_ERROR_OUT_OF_HOST_MEMORY); }
#endif
			if (!IsAcceptingCalls() || !Context.CheckExecution(DrainDevice()))
			{
				return false;
			}
			PublishAllEpochsComplete();
			const auto Current = CurrentAsyncEpoch.load(std::memory_order_acquire);
			for (auto Done = CompletedAsyncEpoch.load(std::memory_order_relaxed); Done < Current; ++Done)
			{
				CommandLists.CompleteAsync(AsyncFenceLists[(Done + 1) % KAsyncComputeFenceRing]);
			}
			CompletedAsyncEpoch.store(Current, std::memory_order_release);
			Resources.FlushDeferredDeletes(CompletedFrameEpoch.load(std::memory_order_relaxed), Current);
			return true;
		});
	}
	catch (...)
	{
		return false;
	}
}

bool FVulkanRHIModule::Resize(std::uint32_t Width, std::uint32_t Height)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return false;
	}

	return InvokeLive([this, Width, Height]() -> bool
	{
		if (!Context.IsInitialized())
		{
			return false;
		}
		if (bDetachPending || !ActiveSurface)
		{
			return true;
		}

		if (AnyImageAcquired()) return false;
		bPresentationPaused = Width == 0 || Height == 0;
		const int VSync = ReadVSyncRequest();
		if (!SyncPresentationSurfaceOnServer(VSync, false))
		{
			return false;
		}
		if (!ActiveSurface || Context.GetSurface() == VK_NULL_HANDLE)
		{
			return true;
		}

		const HAL::FWindowSurfaceState State = ActiveSurface.GetState();
		if ((!State.CanPresent() && !bPresentationPaused) || !Swapchain.IsValid())
		{
			if (bPresentationPaused || !State.CanPresent()) return true;
			return SyncPresentationSurfaceOnServer(VSync, true) && Swapchain.IsValid();
		}

		if (Width != 0 && Height != 0 && Swapchain.IsValid()
			&& Swapchain.GetExtent().width == Width && Swapchain.GetExtent().height == Height
			&& Swapchain.GetVSync() == VSync)
		{
			// Matching dimensions do not release abandoned images or repair an
			// out-of-date swapchain. Keep the mandatory rebuild for next acquire.
			return true;
		}

		if (Swapchain.IsValid() && !DrainPresentationQueue())
		{
			return false;
		}
		ClearAllAcquiredSwapchainsOnServer();
		InvalidateSwapchainFramebuffersOnServer();
		const bool bOk = Swapchain.Recreate(Width, Height, VSync);
		bResizeRequested.store(!bOk, std::memory_order_release);
		PublishSwapchainState();
		return bOk;
	});
}

// ── Resource passthrough ───────────────────────────────────────────────────────────────────

FRHIBufferHandle FVulkanRHIModule::CreateBuffer(const FRHIBufferDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return {};
	}
	return InvokeLive([this, &Desc]() { return Resources.CreateBuffer(Desc); });
}

bool FVulkanRHIModule::WriteHostBuffers(std::span<const FRHIHostBufferWrite> Writes)
{
	if (!IsInitialized() || !IsAcceptingCalls()) return false;
	if (Writes.empty()) return true;
	return InvokeLive([this, Writes]()
	{
		for (const auto& Write : Writes)
		{
#if defined(MAHO_TEST_RHI_EXECUTION)
			if (InjectOnce("UploadBuffer")) return false;
#endif
			if (!Resources.WriteHostBuffer(Write.Buffer, Write.Data, Write.Offset)) return false;
		}
		return true;
	});
}

FRHITextureHandle FVulkanRHIModule::CreateTexture(const FRHITextureDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return {};
	}
	try { return InvokeLive([this, &Desc]() { return Resources.CreateTexture(Desc); }); }
	catch (...) { return {}; }
}

bool FVulkanRHIModule::UploadTextureBlocking(FRHITextureHandle Texture, std::span<const std::byte> PixelData)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return false;
	}
	return InvokeLive([this, Texture, PixelData]()
	{
		return Resources.UploadTextureBlocking(Texture, PixelData);
	});
}

FRHIPipelineHandle FVulkanRHIModule::CreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return {};
	}
	try { return InvokeLive([this, &Desc]() { return Resources.CreateGraphicsPipeline(Desc); }); }
	catch (...) { return {}; }
}

void FVulkanRHIModule::DestroyPipeline(FRHIPipelineHandle Pipeline)
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return;
	}
	try
	{
		InvokeLive([this, Pipeline]() { (void)Resources.DestroyPipeline(Pipeline); });
	}
	catch (...)
	{
	}
}

std::uint32_t FVulkanRHIModule::RegisterBindlessTexture(FRHITextureHandle Texture,
	ERHISamplerType Sampler)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls()
		|| !Context.Capabilities().bBindless)
	{
		return KInvalidBindlessIndex;
	}
	return InvokeLive([this, Texture, Sampler]()
	{
		return Resources.RegisterBindlessTexture(Texture, Sampler);
	});
}

void FVulkanRHIModule::UnregisterBindlessTexture(std::uint32_t BindlessIndex)
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning()
		|| !Context.Capabilities().bBindless)
	{
		return;
	}
	try
	{
		InvokeLive([this, BindlessIndex]() { Resources.UnregisterBindlessTexture(BindlessIndex); });
	}
	catch (...)
	{
	}
}

FRHIComputePipelineHandle FVulkanRHIModule::CreateComputePipeline(const FRHIComputePipelineDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return {};
	}
	try { return InvokeLive([this, &Desc]() { return Resources.CreateComputePipeline(Desc); }); }
	catch (...) { return {}; }
}

void FVulkanRHIModule::DestroyComputePipeline(FRHIComputePipelineHandle Pipeline)
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return;
	}
	try
	{
		InvokeLive([this, Pipeline]() { (void)Resources.DestroyComputePipeline(Pipeline); });
	}
	catch (...)
	{
	}
}

bool FVulkanRHIModule::ReadbackBuffer(FRHIBufferHandle Buffer, std::span<std::byte> OutData,
	std::uint64_t SrcOffset)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return false;
	}
	return InvokeLive([this, Buffer, OutData, SrcOffset]()
	{
		return Resources.ReadbackBuffer(Buffer, OutData, SrcOffset);
	});
}

bool FVulkanRHIModule::ReadbackTexture(FRHITextureHandle Texture, std::uint32_t& OutWidth,
	std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8, ERHITextureState CurrentState,
	FRHIQueuePoint WaitFor)
{
	OutWidth  = 0;
	OutHeight = 0;
	OutRgba8.clear();

	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return false;
	}
	return InvokeLive([this, Texture, &OutWidth, &OutHeight, &OutRgba8, CurrentState, WaitFor]()
	{
		if (!IsValidQueueWait(WaitFor) || (WaitFor.Queue == ERHIQueueType::AsyncCompute
			&& !Context.Capabilities().bSupportsAsyncComputeBatches)) return false;
		const VkSemaphore Wait = WaitFor.Queue == ERHIQueueType::AsyncCompute
			? QueueProgress[static_cast<std::size_t>(WaitFor.Queue)].Published : VK_NULL_HANDLE;
		return Resources.ReadbackTexture(Texture, OutWidth, OutHeight, OutRgba8, CurrentState,
			Wait, Wait ? WaitFor.Value >> 1 : 0);
	});
}

// ── Frame protocol ─────────────────────────────────────────────────────────────────────────

bool FVulkanRHIModule::BeginFrameSlot(std::size_t Slot)
{
	if (!IsInitialized() || !IsAcceptingCalls())
	{
		return false;
	}
	return InvokeLive([this, Slot]()
	{
		if (!IsAcceptingCalls() || !Context.IsInitialized() || Slot >= InFlightFences.size()
			|| AcquiredSwapchainSlots[Slot].bAcquired)
		{
			return false;
		}
		const VkDevice Device = Context.GetDevice();
#if defined(MAHO_TEST_RHI_EXECUTION)
		if (SlotSubmittedEpoch[Slot].load() && InjectOnce("Fence"))
		{
			return Context.CheckExecution(VK_ERROR_DEVICE_LOST);
		}
#endif
		// This is the slot's only blocking wait. Other slots remain independent.
		const auto& Fences = InFlightFences[Slot];
		const auto Epoch = SlotSubmittedEpoch[Slot].load(std::memory_order_relaxed);
		if (Fences.Count && SlotCompleteEpoch[Slot].load(std::memory_order_acquire) < Epoch
			&& !Context.CheckExecution(vkWaitForFences(Device, Fences.Count,
				Fences.Pending.data(), VK_TRUE, UINT64_MAX))) return false;
		SlotAdmitted[Slot].store(false, std::memory_order_release);
		if (Fences.Count)
		{
			PublishSlotCompletion(Slot);
			RefreshCompletedEpoch(Epoch);
			if (!IsAcceptingCalls()) return false;
		}

		CaptureTimestamps(Slot, std::exchange(SubmittedIntervals[Slot], 0u));
		if (!IsAcceptingCalls()) { return false; }

		if (!Context.CheckExecution(CommandLists.BeginFrameSlot(Slot))
			|| (Slot < PresentCommandPools.size() && PresentCommandPools[Slot] != VK_NULL_HANDLE
				&& !Context.CheckExecution(vkResetCommandPool(Device, PresentCommandPools[Slot], 0))))
		{
			return false;
		}
		PollAsyncCompletionsOnServer(false);
		if (!IsAcceptingCalls())
		{
			return false;
		}
		Resources.FlushDeferredDeletes(CompletedFrameEpoch.load(std::memory_order_relaxed), CompletedAsyncEpoch.load(std::memory_order_relaxed));
		SlotAdmitted[Slot] = (!ActiveSurface || AnyImageAcquired()
			|| SyncPresentationSurfaceOnServer(ReadVSyncRequest(), true)) && IsAcceptingCalls();
		return SlotAdmitted[Slot].load(std::memory_order_acquire);
	});
}

IRHICommandList* FVulkanRHIModule::AcquireCommandList(std::size_t Slot,
	std::size_t ParallelWorkerSlot, ERHIQueueType Queue)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls()
		|| Slot >= FramesInFlight || !SlotAdmitted[Slot].load(std::memory_order_acquire))
	{
		return nullptr;
	}
	return CommandLists.Acquire(Slot, ParallelWorkerSlot, Queue);
}

bool FVulkanRHIModule::RebuildIfNeeded(const HAL::FWindowSurfaceState& SurfaceState, int VSync)
{
	const FRHIExtent2D Window{
		static_cast<std::uint32_t>(std::max(0, SurfaceState.Metrics.PixelWidth)),
		static_cast<std::uint32_t>(std::max(0, SurfaceState.Metrics.PixelHeight))
	};
	const bool bWindowMatchesSwapchain = Window.Width == Swapchain.GetExtent().width
		&& Window.Height == Swapchain.GetExtent().height;
	const bool bWindowStableSinceLastSubmit = Window.Width == LastSubmitWindowExtent.Width
		&& Window.Height == LastSubmitWindowExtent.Height;
	LastSubmitWindowExtent = Window;

	const bool bSwapchainStale = !bWindowMatchesSwapchain
		&& (bWindowStableSinceLastSubmit || !Swapchain.IsValid());

	if (bResizeRequested.load(std::memory_order_acquire) || VSync != Swapchain.GetVSync()
		|| bSwapchainStale)
	{
		if (Swapchain.IsValid() && !DrainPresentationQueue())
		{
			return false;
		}
		ClearAllAcquiredSwapchainsOnServer();
		InvalidateSwapchainFramebuffersOnServer();
		const bool bRebuilt = Swapchain.Recreate(Window.Width, Window.Height, VSync);
		bResizeRequested.store(!bRebuilt, std::memory_order_release);
		PublishSwapchainState();
		return bRebuilt;
	}

	return true;
}

void FVulkanRHIModule::AbandonImageOnServer(std::size_t Slot)
{
	// Consume the signalled acquire semaphore. Track the empty GPU submission on
	// the slot fence, then retire this swapchain before acquiring another image.
	// A discarded image must never be shown to the user.
	ClearAcquiredSwapchainOnServer(Slot);
	const VkPipelineStageFlags Stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	VkSubmitInfo Consume{};
	Consume.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	Consume.waitSemaphoreCount = 1;
	Consume.pWaitSemaphores = &ImageAvailableSemaphores[Slot];
	Consume.pWaitDstStageMask = &Stage;
	SlotAdmitted[Slot] = false;
	bResizeRequested.store(true);
	SlotSubmitting[Slot].store(true, std::memory_order_release);
	bIdleConfirmed = false;
	if (!Context.CheckExecution(vkResetFences(Context.GetDevice(), 1, &InFlightFences[Slot].Graphics))
		|| !Context.CheckExecution(vkQueueSubmit(Context.GetGraphicsQueue(), 1, &Consume, InFlightFences[Slot].Graphics)))
	{
		return;
	}
	AdvanceSubmittedEpoch(Slot);
	if (!AnyImageAcquired()) { (void)SyncPresentationSurfaceOnServer(ReadVSyncRequest(), false); }
}

FRHITextureHandle FVulkanRHIModule::AcquireSwapchainTextureOnServer(std::size_t Slot)
{
	if (!Context.IsInitialized() || Slot >= ImageAvailableSemaphores.size()
		|| Slot >= AcquiredSwapchainSlots.size() || !SlotAdmitted[Slot] || !IsSlotComplete(Slot))
	{
		return {};
	}
	if (bDetachPending || !ActiveSurface || bPresentationPaused
		|| Context.GetSurface() == VK_NULL_HANDLE) return {};

	if (AcquiredSwapchainSlots[Slot].bAcquired)
	{
		const auto State = ActiveSurface.GetState();
		if (State.Revoking || State.Lost)
		{
			DetachSurfaceOnServer();
			return {};
		}
		if (!State.CanPresent() || State.Metrics.Generation != ActiveSurfaceGeneration) return {};
		return AcquiredSwapchainSlots[Slot].Handle;
	}

	const int VSync = ReadVSyncRequest();
	if (!SyncPresentationSurfaceOnServer(VSync, true)) return {};

	if (!ActiveSurface)
	{
		return {};
	}
	const HAL::FWindowSurfaceState SurfaceState = ActiveSurface.GetState();
	if (SurfaceState.Revoking || SurfaceState.Lost)
	{
		DetachSurfaceOnServer();
		return {};
	}
	if (!SurfaceState.CanPresent())
	{
		if (Swapchain.IsValid())
		{
			if (!DrainPresentationQueue())
			{
				return {};
			}
			ClearAllAcquiredSwapchainsOnServer();
			InvalidateSwapchainFramebuffersOnServer();
			(void)Swapchain.Recreate(0, 0, VSync);
			PublishSwapchainState();
		}
		return {};
	}

	if (!RebuildIfNeeded(SurfaceState, VSync)) { return {}; }

	if (!Swapchain.IsValid())
	{
		return {};
	}

	HAL::FNativeWindow NativeCheck{};
	if (!ActiveSurface.TryGetNative(NativeCheck) || NativeCheck.Generation != ActiveSurfaceGeneration)
	{
		const HAL::FWindowSurfaceState After = ActiveSurface.GetState();
		if (After.Revoking || After.Lost)
		{
			DetachSurfaceOnServer();
		}
		return {};
	}

	std::uint32_t  ImageIndex    = 0;
	const VkResult AcquireResult = Swapchain.Acquire(ImageAvailableSemaphores[Slot], ImageIndex, AcquireTimeoutNs);
	if (AcquireResult == VK_ERROR_SURFACE_LOST_KHR)
	{
		DetachSurfaceOnServer();
		return {};
	}
	if (AcquireResult == VK_ERROR_OUT_OF_DATE_KHR)
	{
		if (Swapchain.IsValid() && !DrainPresentationQueue())
		{
			return {};
		}
		ClearAllAcquiredSwapchainsOnServer();
		InvalidateSwapchainFramebuffersOnServer();
		const HAL::FWindowSurfaceState Live = ActiveSurface ? ActiveSurface.GetState() : HAL::FWindowSurfaceState{};
		if (Live.Revoking || Live.Lost)
		{
			DetachSurfaceOnServer();
		}
		else
		{
			const FRHIExtent2D LiveWindow{
				static_cast<std::uint32_t>(std::max(0, Live.Metrics.PixelWidth)),
				static_cast<std::uint32_t>(std::max(0, Live.Metrics.PixelHeight))
			};
			LastSubmitWindowExtent = LiveWindow;
			const bool bRebuilt = Swapchain.Recreate(LiveWindow.Width, LiveWindow.Height, VSync);
			bResizeRequested.store(!bRebuilt, std::memory_order_release);
			PublishSwapchainState();
		}
		return {};
	}
	if (AcquireResult != VK_SUCCESS && AcquireResult != VK_SUBOPTIMAL_KHR)
	{
		if (AcquireResult == VK_TIMEOUT || AcquireResult == VK_NOT_READY)
		{
			return {};
		}
		(void)Context.CheckExecution(AcquireResult);
		MAHO_RHI_LOG(Error, "RHI", "AcquireSwapchainTexture vkAcquireNextImageKHR failed: "
			<< static_cast<int>(AcquireResult));
		return {};
	}
	if (AcquireResult == VK_SUBOPTIMAL_KHR)
	{
		bResizeRequested.store(true, std::memory_order_release);
	}

	// Acquiring can block. Do not publish the handle if the lease changed while waiting.
	const auto AfterAcquire = ActiveSurface.GetState();
	if (!AfterAcquire.CanPresent() || AfterAcquire.Revoking || AfterAcquire.Lost
		|| AfterAcquire.Metrics.Generation != ActiveSurfaceGeneration)
	{
		if (AfterAcquire.Revoking || AfterAcquire.Lost) bDetachPending = true;
		AbandonImageOnServer(Slot);
		return {};
	}
	const FRHITextureHandle Handle = Resources.RegisterExternalSwapchainTexture(
		Swapchain.GetImage(ImageIndex), Swapchain.GetImageView(ImageIndex),
		Swapchain.GetFormat(), Swapchain.GetExtent().width, Swapchain.GetExtent().height);
	if (!Handle.IsValid())
	{
		AbandonImageOnServer(Slot);
		return {};
	}

	AcquiredSwapchainSlots[Slot].bAcquired  = true;
	AcquiredSwapchainSlots[Slot].ImageIndex = ImageIndex;
	AcquiredSwapchainSlots[Slot].Handle     = Handle;
	return Handle;
}

FRHITextureHandle FVulkanRHIModule::AcquireSwapchainTexture(std::size_t Slot)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return {};
	}
	return InvokeLive([this, Slot]() -> FRHITextureHandle
	{
		return AcquireSwapchainTextureOnServer(Slot);
	});
}

void FVulkanRHIModule::ReleaseSwapchainTexture(std::size_t Slot)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return;
	}
	try
	{
		InvokeLive([this, Slot]()
		{
			if (Slot >= AcquiredSwapchainSlots.size() || !SlotAdmitted[Slot] || !IsSlotComplete(Slot)
				|| !AcquiredSwapchainSlots[Slot].bAcquired)
			{
				return;
			}
			AbandonImageOnServer(Slot);
		});
	}
	catch (...)
	{
	}
}

bool FVulkanRHIModule::SubmitWithoutPresent(std::size_t Slot,
	const std::vector<VkCommandBuffer>& CommandBuffers)
{
	if (!IsAcceptingCalls() || Slot >= InFlightFences.size() || InFlightFences[Slot].Graphics == VK_NULL_HANDLE)
	{
		return false;
	}

	const VkDevice Device = Context.GetDevice();

	VkSubmitInfo SubmitInfo{};
	SubmitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	SubmitInfo.commandBufferCount = static_cast<std::uint32_t>(CommandBuffers.size());
	SubmitInfo.pCommandBuffers    = CommandBuffers.empty() ? nullptr : CommandBuffers.data();

	if (!Context.CheckExecution(vkResetFences(Device, 1, &InFlightFences[Slot].Graphics)))
	{
		return false;
	}
#if defined(MAHO_TEST_RHI_EXECUTION)
	if (InjectOnce("Submit")) { return Context.CheckExecution(VK_ERROR_DEVICE_LOST); }
#endif
	const VkResult Result = vkQueueSubmit(Context.GetGraphicsQueue(), 1, &SubmitInfo,
		InFlightFences[Slot].Graphics);
	if (Result != VK_SUCCESS)
	{
		MAHO_RHI_LOG(Error, "RHI", "off-screen vkQueueSubmit failed: " << static_cast<int>(Result));
		(void)Context.CheckExecution(Result);
		return false;
	}
	AdvanceSubmittedEpoch(Slot);
	return true;
}

bool FVulkanRHIModule::CanBlitToSurface(FRHITextureHandle Source)
{
	FVulkanTexture Texture;
	if (!Resources.GetTexture(Source, Texture)
		|| !HasFlag(Texture.Usage, ERHITextureUsage::TransferSrc)
		|| Texture.SampleCount != ERHISampleCount::Count1
		|| Texture.Dimension != ERHITextureDimension::Texture2D || Texture.ArrayLayers != 1
		|| Texture.Aspect != VK_IMAGE_ASPECT_COLOR_BIT || Texture.bExternalSwapchain
		|| Texture.Format == ERHIFormat::R32_UInt || Texture.Format == ERHIFormat::R32G32_UInt
		|| Texture.VkFormat == VK_FORMAT_UNDEFINED)
	{
		return false;
	}
	if (VerifiedBlitFormat != Texture.VkFormat)
	{
		VkFormatProperties Props{};
		vkGetPhysicalDeviceFormatProperties(Context.GetPhysicalDevice(), Texture.VkFormat, &Props);
		constexpr VkFormatFeatureFlags Required = VK_FORMAT_FEATURE_BLIT_SRC_BIT
			| VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
		if ((Props.optimalTilingFeatures & Required) != Required) { return false; }
		VerifiedBlitFormat = Texture.VkFormat;
	}
	return true;
}

bool FVulkanRHIModule::RecordPresentBlit(std::size_t Slot, std::uint32_t ImageIndex,
	FRHITextureHandle PresentSrcTexture)
{
	if (Slot >= PresentCommandBuffers.size() || PresentCommandBuffers[Slot] == VK_NULL_HANDLE)
	{
		return Context.CheckExecution(VK_ERROR_UNKNOWN);
	}

	const VkCommandBuffer CommandBuffer = PresentCommandBuffers[Slot];

	VkCommandBufferBeginInfo BeginInfo{};
	BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if (!Context.CheckExecution(vkBeginCommandBuffer(CommandBuffer, &BeginInfo)))
	{
		MAHO_RHI_LOG(Error, "RHI", "present command buffer begin failed");
		return Context.CheckExecution(VK_ERROR_UNKNOWN);
	}

	const VkImage                  SwapchainImage = Swapchain.GetImage(ImageIndex);
	const FVulkanDynamicFunctions* DynFns         = &Context.DynamicFunctions();
	FVulkanTexture                 PresentTexture;
	const bool                     bBlit = PresentSrcTexture.IsValid()
		&& Resources.GetTexture(PresentSrcTexture, PresentTexture)
		&& HasFlag(PresentTexture.Usage, ERHITextureUsage::TransferSrc)
		&& PresentTexture.Width > 0 && PresentTexture.Height > 0;

	if (!bBlit)
	{
		return Context.CheckExecution(VK_ERROR_UNKNOWN);
	}
	{
		RecordImageBarrier(CommandBuffer, SwapchainImage, VK_IMAGE_ASPECT_COLOR_BIT,
			ERHITextureState::Undefined, ERHITextureState::TransferDst, 0, VK_REMAINING_MIP_LEVELS,
			0, VK_REMAINING_ARRAY_LAYERS, false, DynFns, VK_PIPELINE_STAGE_2_TRANSFER_BIT);

		VkImageBlit Blit{};
		Blit.srcSubresource = VkImageSubresourceLayers{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		Blit.srcOffsets[0]  = VkOffset3D{ 0, 0, 0 };
		Blit.srcOffsets[1]  = VkOffset3D{ static_cast<std::int32_t>(PresentTexture.Width),
			static_cast<std::int32_t>(PresentTexture.Height), 1 };
		Blit.dstSubresource = VkImageSubresourceLayers{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		Blit.dstOffsets[0]  = VkOffset3D{ 0, 0, 0 };
		Blit.dstOffsets[1]  = VkOffset3D{ static_cast<std::int32_t>(Swapchain.GetExtent().width),
			static_cast<std::int32_t>(Swapchain.GetExtent().height), 1 };

		vkCmdBlitImage(CommandBuffer, PresentTexture.Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			SwapchainImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Blit, VK_FILTER_LINEAR);

		RecordImageBarrier(CommandBuffer, SwapchainImage, VK_IMAGE_ASPECT_COLOR_BIT,
			ERHITextureState::TransferDst, ERHITextureState::Present, 0, VK_REMAINING_MIP_LEVELS,
			0, VK_REMAINING_ARRAY_LAYERS, false, DynFns);
	}
	return Context.CheckExecution(vkEndCommandBuffer(CommandBuffer));
}

bool FVulkanRHIModule::PreparePresentation(std::size_t Slot, const FRHIPresentRequest& Request,
	std::uint32_t& ImageIndex, ERHIPresentationResult& Presentation)
{
	ImageIndex = UINT32_MAX;
	const auto& Acquired = AcquiredSwapchainSlots[Slot];
	if (Request.Mode == ERHIPresentMode::None)
	{
		if (Acquired.bAcquired || Request.Texture.IsValid()) return false;
		Presentation = ERHIPresentationResult::NotRequested;
		return true;
	}
	if (Request.Mode == ERHIPresentMode::Direct)
	{
		if (!Acquired.bAcquired || Acquired.Handle != Request.Texture) return false;
		const auto State = ActiveSurface ? ActiveSurface.GetState() : HAL::FWindowSurfaceState{};
		if (bDetachPending || !ActiveSurface || !State.CanPresent() || State.Revoking || State.Lost
			|| State.Metrics.Generation != ActiveSurfaceGeneration || !Swapchain.IsValid())
		{
			Presentation = State.Revoking || State.Lost ? ERHIPresentationResult::SurfaceLost
				: ERHIPresentationResult::Suspended;
			AbandonImageOnServer(Slot);
			return false;
		}
		ImageIndex = Acquired.ImageIndex;
		ClearAcquiredSwapchainOnServer(Slot);
		return true;
	}

	if (Request.Mode != ERHIPresentMode::Blit || Acquired.bAcquired || !CanBlitToSurface(Request.Texture))
	{
		return false;
	}
	// Validate the source even when the output surface is suspended. A valid
	// off-screen render may still complete independently of presentation.
	if (!ActiveSurface || bPresentationPaused || bDetachPending)
	{
		Presentation = ERHIPresentationResult::Suspended;
		return true;
	}
	if (AnyImageAcquired()) return false;
	const int VSync = ReadVSyncRequest();
	if (!SyncPresentationSurfaceOnServer(VSync, true)) return false;
	const auto State = ActiveSurface ? ActiveSurface.GetState() : HAL::FWindowSurfaceState{};
	if (!ActiveSurface || State.Revoking || State.Lost)
	{
		Presentation = ERHIPresentationResult::SurfaceLost;
		return true;
	}
	HAL::FNativeWindow Native{};
	if (!State.CanPresent() || !ActiveSurface.TryGetNative(Native) || Native.Generation != ActiveSurfaceGeneration)
	{
		Presentation = ERHIPresentationResult::Suspended;
		return true;
	}
	if (!RebuildIfNeeded(State, VSync) || !Swapchain.IsValid() || !Swapchain.SupportsBlitTarget()) return false;
	std::uint32_t AcquiredIndex = 0;
	const VkResult Result = Swapchain.Acquire(ImageAvailableSemaphores[Slot], AcquiredIndex, AcquireTimeoutNs);
	if (Result == VK_ERROR_SURFACE_LOST_KHR)
	{
		DetachSurfaceOnServer();
		Presentation = ERHIPresentationResult::SurfaceLost;
		return true;
	}
	if (Result == VK_ERROR_OUT_OF_DATE_KHR || Result == VK_SUBOPTIMAL_KHR)
	{
		bResizeRequested.store(true, std::memory_order_release);
		if (Result == VK_ERROR_OUT_OF_DATE_KHR)
		{
			Presentation = ERHIPresentationResult::ResizeNeeded;
			return true;
		}
	}
	else if (Result == VK_TIMEOUT || Result == VK_NOT_READY)
	{
		Presentation = ERHIPresentationResult::TimedOut;
		return true;
	}
	else if (!Context.CheckExecution(Result)) return false;
	ImageIndex = AcquiredIndex;
	return RecordPresentBlit(Slot, ImageIndex, Request.Texture);
}

bool FVulkanRHIModule::PresentOnServer(std::uint32_t ImageIndex, ERHIPresentationResult& Presentation)
{
	const auto Live = ActiveSurface ? ActiveSurface.GetState() : HAL::FWindowSurfaceState{};
	if (!ActiveSurface || !Live.CanPresent() || Live.Revoking || Live.Lost
		|| Live.Metrics.Generation != ActiveSurfaceGeneration)
	{
		Presentation = Live.Revoking || Live.Lost ? ERHIPresentationResult::SurfaceLost
			: ERHIPresentationResult::Suspended;
		bResizeRequested.store(true);
		return AnyImageAcquired() || (SyncPresentationSurfaceOnServer(ReadVSyncRequest(), false)
			&& GetDeviceFault() == ERHIDeviceFault::None);
	}
#if defined(MAHO_TEST_RHI_EXECUTION)
	if (InjectOnce("Present")) return Context.CheckExecution(VK_ERROR_OUT_OF_HOST_MEMORY);
#endif
	const VkResult Result = Swapchain.Present(Context.GetGraphicsQueue(), ImageIndex);
	if (Result == VK_ERROR_SURFACE_LOST_KHR)
	{
		Presentation = ERHIPresentationResult::SurfaceLost;
		DetachSurfaceOnServer();
		return GetDeviceFault() == ERHIDeviceFault::None;
	}
	if (Result == VK_ERROR_OUT_OF_DATE_KHR || Result == VK_SUBOPTIMAL_KHR)
	{
		bResizeRequested.store(true, std::memory_order_release);
		Presentation = Result == VK_ERROR_OUT_OF_DATE_KHR
			? ERHIPresentationResult::ResizeNeeded : ERHIPresentationResult::Presented;
	}
	else
	{
		Presentation = Result == VK_SUCCESS ? ERHIPresentationResult::Presented : ERHIPresentationResult::Failed;
		if (!Context.CheckExecution(Result)) { return false; }
	}
	if (ActiveSurface)
	{
		const auto After = ActiveSurface.GetState();
		if (After.Revoking || After.Lost) { DetachSurfaceOnServer(); }
	}
	// A concurrent stop cannot change the outcome of an already completed present.
	return true;
}

bool FVulkanRHIModule::SubmitBatchesOnServer(std::size_t Slot,
	std::span<const FRHISubmitBatch> Batches, std::span<FRHIQueuePoint> Outputs, FRHISubmitResult& Result)
{
	auto& Presentation = Result.Presentation;
	Presentation = std::any_of(Batches.begin(), Batches.end(), [](const auto& Batch)
	{
		return Batch.Present.Mode != ERHIPresentMode::None || Batch.Present.Texture.IsValid();
	}) ? ERHIPresentationResult::Failed : ERHIPresentationResult::NotRequested;
	if (!IsAcceptingCalls() || !Context.IsInitialized() || Slot >= InFlightFences.size()
		|| !SlotAdmitted[Slot].load(std::memory_order_acquire)
		|| SlotSubmittedEpoch[Slot].load(std::memory_order_acquire)
			> SlotCompleteEpoch[Slot].load(std::memory_order_acquire))
	{
		return false;
	}

	bool UseTimelines = false;
	std::size_t LastCompute = Batches.size();
	if (!Outputs.empty() && Outputs.size() != Batches.size()) return false;
	std::size_t FirstGraphics = Batches.size();
	std::size_t LastGraphicsBatchIndex = Batches.size();
	std::size_t GraphicsCommandCount = 0;
	FRHIPresentRequest Request{};
	for (std::size_t Index = 0; Index < Batches.size(); ++Index)
	{
		const auto& Batch = Batches[Index];
		const auto Dep = Batch.WaitBatchIndex;
		if (Dep != FRHISubmitBatch::KInvalidBatchIndex
			&& (Dep >= Index || Batches[Dep].Queue == Batch.Queue)) return false;
		if ((Batch.Present.Mode != ERHIPresentMode::None) != Batch.Present.Texture.IsValid()) return false;
		if (Batch.Queue == ERHIQueueType::Graphics)
		{
			// Presentation is terminal on this queue. Never insert missing
			// transitions, infer an output, or change a batch's queue.
			if (Request.Mode != ERHIPresentMode::None) return false;
			Request = Batch.Present;
			if (Request.Mode != ERHIPresentMode::None && Batch.CommandLists.empty()) return false;
			FirstGraphics = (std::min)(FirstGraphics, Index);
			LastGraphicsBatchIndex = Index;
			GraphicsCommandCount += Batch.CommandLists.size();
		}
		else if (Batch.Queue == ERHIQueueType::AsyncCompute)
		{
			if (Batch.Present.Mode != ERHIPresentMode::None) return false;
			UseTimelines = true;
			LastCompute = Index;
		}
		else return false;

		if (!IsValidQueueWait(Batch.WaitFor)) return false;
		if (Batch.WaitFor.IsValid() && Batch.WaitFor.Queue != Batch.Queue) UseTimelines = true;
		if (Batch.bExportPoint)
		{
			if (Outputs.empty()) return false;
			UseTimelines = true;
		}
	}
	if (UseTimelines && !Context.Capabilities().bSupportsAsyncComputeBatches) return false;

	const auto SemaphoreInfo = [](VkSemaphore Semaphore, std::uint64_t Value,
		VkPipelineStageFlags2 Stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT)
	{
		VkSemaphoreSubmitInfo Info{};
		Info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
		Info.semaphore = Semaphore;
		Info.value = Value;
		Info.stageMask = Stage;
		return Info;
	};
	auto NextProgress = QueueProgress;
	std::vector<VkSemaphoreSubmitInfo> BatchSignals;
	if (UseTimelines)
	{
		BatchSignals.resize(Batches.size());
		// Signal only batches with a consumer. An exported point can also serve
		// in-submit dependencies without a second signal.
		const auto UseLocalSignal = [&](std::size_t Producer)
		{
			BatchSignals[Producer].semaphore = NextProgress[static_cast<std::size_t>(Batches[Producer].Queue)].Local;
		};
		for (const auto& Batch : Batches)
		{
			if (Batch.WaitBatchIndex != FRHISubmitBatch::KInvalidBatchIndex)
				UseLocalSignal(Batch.WaitBatchIndex);
		}
		for (std::size_t I = 0; I < Batches.size(); ++I)
		{
			auto& Queue = NextProgress[static_cast<std::size_t>(Batches[I].Queue)];
			if (Batches[I].bExportPoint)
			{
				if (Queue.PublishedValue == (UINT64_MAX >> 1)) return false;
				BatchSignals[I] = SemaphoreInfo(Queue.Published, ++Queue.PublishedValue);
			}
			else if (BatchSignals[I].semaphore)
			{
				if (Queue.LocalValue == UINT64_MAX) return false;
				BatchSignals[I] = SemaphoreInfo(Queue.Local, ++Queue.LocalValue);
			}
		}
	}

	// Resolve all lists before acquiring an image. Until Commit, rejecting the
	// output request or any handle releases every reservation for a retry.
	FCommandListSubmission Submission;
	std::vector<VkCommandBuffer> GraphicsCmds;
	std::vector<std::vector<VkCommandBuffer>> ResolvedCmds;
	if (UseTimelines) ResolvedCmds.resize(Batches.size());
	else GraphicsCmds.reserve(GraphicsCommandCount + 1);
	for (std::size_t Index = 0; Index < Batches.size(); ++Index)
	{
		const auto& Batch = Batches[Index];
		auto& Cmds = UseTimelines ? ResolvedCmds[Index] : GraphicsCmds;
		if (UseTimelines) Cmds.reserve(Batch.CommandLists.size() + (Index == LastGraphicsBatchIndex));
		for (const auto Handle : Batch.CommandLists)
		{
			VkCommandBuffer Cmd = VK_NULL_HANDLE;
			const bool bOk = (Batch.Queue == ERHIQueueType::AsyncCompute)
				? CommandLists.ResolveAsync(Handle, Cmd, Submission, Slot)
				: CommandLists.Resolve(Handle, Slot, Cmd, Submission);
			if (!bOk || !Cmd)
			{
				MAHO_RHI_LOG(Error, "RHI", "SubmitBatches rejected invalid or repeated command list "
					<< Handle.Index << "/" << Handle.Generation << " in batch " << Index);
				return false;
			}
			Cmds.push_back(Cmd);
		}
	}

	if (!Submission.HasCompleteIntervals()) return false;
	// Reserve before taking ownership of a presentation image. Reuse the
	// scratch storage across batches so no CPU allocation interrupts a submit.
	std::vector<VkCommandBufferSubmitInfo> CmdInfos;
	if (UseTimelines && Context.DynamicFunctions().bUseSync2)
	{
		std::size_t MaxCommands = 0;
		for (const auto& Cmds : ResolvedCmds) MaxCommands = (std::max)(MaxCommands, Cmds.capacity());
		CmdInfos.reserve(MaxCommands);
	}
	std::uint32_t PresentImageIndex = UINT32_MAX;
	if (!PreparePresentation(Slot, Request, PresentImageIndex, Presentation) || !IsAcceptingCalls())
	{
		if (!SlotAdmitted[Slot]) Result.Status = ERHISubmitStatus::Failed;
		return false;
	}
	const bool bDoPresent = PresentImageIndex != UINT32_MAX;
	const bool bDirectSwapchain = Request.Mode == ERHIPresentMode::Direct;
	if (bDoPresent && !bDirectSwapchain)
	{
		auto& Cmds = UseTimelines ? ResolvedCmds[LastGraphicsBatchIndex] : GraphicsCmds;
		Cmds.push_back(PresentCommandBuffers[Slot]);
	}
	Result.Status = ERHISubmitStatus::Failed;
	Submission.Commit();
	SubmittedIntervals[Slot] = Submission.IntervalCount();
	bIdleConfirmed = false;
	SlotSubmitting[Slot].store(true, std::memory_order_release);
	SlotAdmitted[Slot] = false;
	const VkDevice Device = Context.GetDevice();
	if (!UseTimelines)
	{
		if (!bDoPresent)
		{
			if (!SubmitWithoutPresent(Slot, GraphicsCmds)) return false;
			Result.Frame = {QueueDeviceId, GetCurrentFrameEpoch()};
			return true;
		}
		const VkPipelineStageFlags Stage = bDirectSwapchain
			? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT;
		const VkSemaphore Signal = Swapchain.GetRenderFinishedSemaphore(PresentImageIndex);
		VkSubmitInfo Info{};
		Info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		Info.waitSemaphoreCount = 1;
		Info.pWaitSemaphores = &ImageAvailableSemaphores[Slot];
		Info.pWaitDstStageMask = &Stage;
		Info.commandBufferCount = static_cast<std::uint32_t>(GraphicsCmds.size());
		Info.pCommandBuffers = GraphicsCmds.data();
		Info.signalSemaphoreCount = 1;
		Info.pSignalSemaphores = &Signal;
		if (!Context.CheckExecution(vkResetFences(Device, 1, &InFlightFences[Slot].Graphics))
			|| !Context.CheckExecution(vkQueueSubmit(Context.GetGraphicsQueue(), 1, &Info, InFlightFences[Slot].Graphics)))
		{
			return false;
		}
		AdvanceSubmittedEpoch(Slot);
		Result.Frame = {QueueDeviceId, GetCurrentFrameEpoch()};
		Result.Status = ERHISubmitStatus::PresentationFailed;
		return PresentOnServer(PresentImageIndex, Presentation);
	}

	// At most one dependency on the other queue and one presentation semaphore.
	constexpr std::size_t KBatchSemaphores = 2;
	const auto SubmitOneBatch = [&](VkQueue Queue, std::span<const VkCommandBuffer> Cmds,
		std::span<const VkSemaphoreSubmitInfo> Waits, std::span<const VkSemaphoreSubmitInfo> Signals,
		VkFence Fence) -> bool
	{
		const FVulkanDynamicFunctions& DynFns = Context.DynamicFunctions();
		if (DynFns.bUseSync2)
		{
			CmdInfos.clear();
			for (VkCommandBuffer Cmd : Cmds)
			{
				VkCommandBufferSubmitInfo Info{};
				Info.sType         = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
				Info.commandBuffer = Cmd;
				CmdInfos.push_back(Info);
			}

			VkSubmitInfo2 Submit2{};
			Submit2.sType                    = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
			Submit2.waitSemaphoreInfoCount   = static_cast<std::uint32_t>(Waits.size());
			Submit2.pWaitSemaphoreInfos      = Waits.empty() ? nullptr : Waits.data();
			Submit2.commandBufferInfoCount   = static_cast<std::uint32_t>(CmdInfos.size());
			Submit2.pCommandBufferInfos      = CmdInfos.empty() ? nullptr : CmdInfos.data();
			Submit2.signalSemaphoreInfoCount = static_cast<std::uint32_t>(Signals.size());
			Submit2.pSignalSemaphoreInfos    = Signals.empty() ? nullptr : Signals.data();

			const VkResult Res = DynFns.QueueSubmit2(Queue, 1, &Submit2, Fence);
			if (!Context.CheckExecution(Res))
			{
				MAHO_RHI_LOG(Error, "RHI", "vkQueueSubmit2 failed: " << static_cast<int>(Res));
				return false;
			}
			return true;
		}

		std::array<VkSemaphore, KBatchSemaphores> WaitSems{}, SignalSems{};
		std::array<VkPipelineStageFlags, KBatchSemaphores> WaitStages{};
		std::array<std::uint64_t, KBatchSemaphores> WaitValues{}, SignalValues{};
		for (std::size_t I = 0; I < Waits.size(); ++I)
		{
			WaitSems[I] = Waits[I].semaphore;
			WaitStages[I] = ToLegacyPipelineStages(Waits[I].stageMask);
			WaitValues[I] = Waits[I].value;
		}
		for (std::size_t I = 0; I < Signals.size(); ++I)
		{
			SignalSems[I] = Signals[I].semaphore;
			SignalValues[I] = Signals[I].value;
		}

		VkTimelineSemaphoreSubmitInfo TimelineInfo{};
		TimelineInfo.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
		TimelineInfo.waitSemaphoreValueCount   = static_cast<std::uint32_t>(Waits.size());
		TimelineInfo.pWaitSemaphoreValues      = Waits.empty() ? nullptr : WaitValues.data();
		TimelineInfo.signalSemaphoreValueCount = static_cast<std::uint32_t>(Signals.size());
		TimelineInfo.pSignalSemaphoreValues    = Signals.empty() ? nullptr : SignalValues.data();

		VkSubmitInfo LegacySubmit{};
		LegacySubmit.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		LegacySubmit.pNext                = &TimelineInfo;
		LegacySubmit.waitSemaphoreCount   = static_cast<std::uint32_t>(Waits.size());
		LegacySubmit.pWaitSemaphores      = Waits.empty() ? nullptr : WaitSems.data();
		LegacySubmit.pWaitDstStageMask    = Waits.empty() ? nullptr : WaitStages.data();
		LegacySubmit.commandBufferCount   = static_cast<std::uint32_t>(Cmds.size());
		LegacySubmit.pCommandBuffers      = Cmds.empty() ? nullptr : Cmds.data();
		LegacySubmit.signalSemaphoreCount = static_cast<std::uint32_t>(Signals.size());
		LegacySubmit.pSignalSemaphores    = Signals.empty() ? nullptr : SignalSems.data();

		const VkResult Res = vkQueueSubmit(Queue, 1, &LegacySubmit, Fence);
		if (!Context.CheckExecution(Res))
		{
			MAHO_RHI_LOG(Error, "RHI", "legacy timeline vkQueueSubmit failed: " << static_cast<int>(Res));
			return false;
		}
		return true;
	};

	for (std::size_t Index = 0; Index < Batches.size(); ++Index)
	{
		const FRHISubmitBatch& Batch       = Batches[Index];
		const bool             bIsLastGfx  = (Index == LastGraphicsBatchIndex);
		const VkQueue          TargetQueue = (Batch.Queue == ERHIQueueType::AsyncCompute)
			? Context.GetComputeQueue()
			: Context.GetGraphicsQueue();

		// There is only one other queue. An in-call producer on it is newer
		// than any external point and its signal already covers the earlier work.
		std::array<VkSemaphoreSubmitInfo, KBatchSemaphores> Waits{}, Signals{};
		std::size_t WaitCount = 0, SignalCount = 0;
		if (Batch.WaitBatchIndex != FRHISubmitBatch::KInvalidBatchIndex)
		{
			Waits[WaitCount++] = BatchSignals[Batch.WaitBatchIndex];
		}
		else if (Batch.WaitFor.IsValid() && Batch.WaitFor.Queue != Batch.Queue)
		{
			const auto& Source = QueueProgress[static_cast<std::size_t>(Batch.WaitFor.Queue)];
			Waits[WaitCount++] = SemaphoreInfo(Source.Published, Batch.WaitFor.Value >> 1);
		}
		if (BatchSignals[Index].semaphore) Signals[SignalCount++] = BatchSignals[Index];

		auto& Cmds = ResolvedCmds[Index];
		VkFence                      Fence = VK_NULL_HANDLE;

		if (bDoPresent && Index == (bDirectSwapchain ? FirstGraphics : LastGraphicsBatchIndex))
		{
			Waits[WaitCount++] = SemaphoreInfo(ImageAvailableSemaphores[Slot], 0, bDirectSwapchain
				? VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_2_TRANSFER_BIT);
		}
		if (bIsLastGfx)
		{
			if (bDoPresent)
				Signals[SignalCount++] = SemaphoreInfo(Swapchain.GetRenderFinishedSemaphore(PresentImageIndex), 0);
			Fence = InFlightFences[Slot].Graphics;
		}
		else if (Index == LastCompute)
		{
			Fence = InFlightFences[Slot].Compute;
		}
		if (Fence && !Context.CheckExecution(vkResetFences(Device, 1, &Fence))) return false;
#if defined(MAHO_TEST_RHI_EXECUTION)
		if (Index == 1 && InjectOnce("Partial")) { return Context.CheckExecution(VK_ERROR_OUT_OF_DEVICE_MEMORY); }
#endif
		if (!SubmitOneBatch(TargetQueue, Cmds, std::span{ Waits }.first(WaitCount),
			std::span{ Signals }.first(SignalCount), Fence)) return false;
		Result.Status = ERHISubmitStatus::Partial;
	}

	AdvanceSubmittedEpoch(Slot, LastGraphicsBatchIndex != Batches.size(), LastCompute != Batches.size());
	Result.Frame = {QueueDeviceId, GetCurrentFrameEpoch()};
	Result.Status = ERHISubmitStatus::PresentationFailed;
	if (bDoPresent && !PresentOnServer(PresentImageIndex, Presentation))
	{
		// The GPU may already have signaled private values. They must never
		// be reused or published following a partially failed submission.
		if (IsAcceptingCalls()) (void)Context.CheckExecution(VK_ERROR_UNKNOWN);
		return false;
	}

	{
		const std::lock_guard Publish(ProbeMutex);
		QueueProgress = NextProgress;
	}
	for (std::size_t I = 0; I < Batches.size(); ++I)
	{
		if (Batches[I].bExportPoint)
		{
			const auto Queue = Batches[I].Queue;
			Outputs[I] = { Queue, (BatchSignals[I].value << 1) | static_cast<std::uint64_t>(Queue), QueueDeviceId };
		}
	}
	return true;
}

// ── Published read-only state ──────────────────────────────────────────────────────────────

void FVulkanRHIModule::PublishSwapchainState()
{
	FRHISwapchainInfo Info{};
	if (ActiveSurface)
		Info.Surface = bDetachPending ? ERHISurfaceStatus::Detaching : ERHISurfaceStatus::Attached;
	else if (Context.IsWsiEnabled())
		Info.Surface = ERHISurfaceStatus::Detached;
	if (Info.Surface == ERHISurfaceStatus::Attached && Swapchain.IsValid())
	{
		const auto Extent = Swapchain.GetExtent();
		Info.Extent = { Extent.width, Extent.height };
		Info.Format = FromVkFormat(Swapchain.GetFormat());
		Info.Transform = static_cast<ERHISurfaceTransform>(Swapchain.GetPreTransform());
	}
	const std::lock_guard Lock(SwapchainInfoMutex);
	CachedSwapchainInfo = Info;
}

FRHISwapchainInfo FVulkanRHIModule::GetSwapchainInfo() const noexcept
{
	const std::lock_guard Lock(SwapchainInfoMutex);
	return CachedSwapchainInfo;
}

} // namespace

} // namespace Maho::RHI

// Window is NOT a required dependency of RHI so pure off-screen / headless hosts can omit Window.
// Windowed apps that install both plugins still shut down consumers cleanly before Window stops,
// and RHI releases its FWindowSurface lease asynchronously on Revoking / RequestStop.
static constexpr const char* KRHIDependencies[] = { "Config", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::RHI::FVulkanRHIModule, "RHI", KRHIDependencies)
