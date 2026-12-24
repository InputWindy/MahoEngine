// Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief `MahoRHI` module entry: `IRHI` Vulkan 1.3 Core device service, dedicated `FThreadedServer("RHI")`
///        submission thread, `HAL::FWindowSurface` presentation lifecycle + idle revocation watcher,
///        and Maho ABI 2 non-blocking `RequestStop` / `PollStop` teardown.

#include <Config/IConfig.h>
#include <Log/ILog.h>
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
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::RHI
{

namespace
{

constexpr const char* KVSyncCVar                     = "r.VSync";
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
	void DetachSurface() override;
	[[nodiscard]] bool HasPresentationSurface() const noexcept override
	{
		return bHasPresentationSurface.load(std::memory_order_acquire);
	}
	bool Resize(std::uint32_t Width, std::uint32_t Height) override;
	void WaitIdle() override;

	// ── IRHI resources ───────────────────────────────────────────────────────────────────

	FRHIBufferHandle  CreateBuffer(const FRHIBufferDesc& Desc) override;
	void              DestroyBuffer(FRHIBufferHandle Buffer) override;
	bool              UploadBuffer(FRHIBufferHandle Buffer, std::span<const std::byte> Data,
		std::uint64_t DstOffset) override;

	FRHITextureHandle CreateTexture(const FRHITextureDesc& Desc) override;
	void              DestroyTexture(FRHITextureHandle Texture) override;
	bool              UploadTexture(FRHITextureHandle Texture, std::span<const std::byte> PixelData,
		const FRHITextureCopyRegion& Region, ERHITextureState FinalState) override;

	FRHIPipelineHandle CreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc) override;
	void               DestroyPipeline(FRHIPipelineHandle Pipeline) override;
	bool               GenerateTextureMipmaps(FRHITextureHandle Texture,
		ERHITextureState CurrentState, ERHITextureState FinalState) override;

	std::uint32_t RegisterBindlessTexture(FRHITextureHandle Texture,
		ERHISamplerType Sampler) override;
	void          UnregisterBindlessTexture(std::uint32_t BindlessIndex) override;

	FRHIComputePipelineHandle CreateComputePipeline(const FRHIComputePipelineDesc& Desc) override;
	void                      DestroyComputePipeline(FRHIComputePipelineHandle Pipeline) override;
	bool                      ReadbackBuffer(FRHIBufferHandle Buffer, std::span<std::byte> OutData,
		std::uint64_t SrcOffset) override;
	bool                      ReadbackTexture(FRHITextureHandle Texture, std::uint32_t& OutWidth,
		std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8,
		ERHITextureState CurrentState) override;

	[[nodiscard]] double        GetTimestampPeriodNs() const noexcept override { return TimestampPeriodNs; }
	[[nodiscard]] std::uint32_t GetMaxTimestampQueriesPerSlot() const noexcept override
	{
		return MaxTimestampQueries;
	}
	[[nodiscard]] std::uint32_t ReadFrameTimestamps(std::size_t Slot,
		std::span<std::uint64_t> OutTicks) const override;

	// ── IRHI frame execution ─────────────────────────────────────────────────────────────

	void              BeginFrameSlot(std::size_t Slot) override;
	IRHICommandList*  AcquireCommandList(std::size_t Slot, std::size_t ParallelWorkerSlot) override;
	FRHITextureHandle AcquireSwapchainTexture(std::size_t Slot) override;
	void              ReleaseSwapchainTexture(std::size_t Slot) override;
	bool              SubmitFrameAndPresent(std::size_t Slot,
		std::span<const FRHICommandListHandle> CommandLists, FRHITextureHandle PresentSrcTexture) override;

	// ── IRHI read-only state ─────────────────────────────────────────────────────────────

	[[nodiscard]] bool          IsInitialized() const noexcept override { return bInitialized.load(std::memory_order_acquire); }
	[[nodiscard]] bool          IsHeadless() const noexcept override { return bHeadless.load(std::memory_order_acquire); }
	[[nodiscard]] ERHIFormat    GetSwapchainFormat() const noexcept override;
	[[nodiscard]] FRHIExtent2D  GetSwapchainExtent() const noexcept override;
	[[nodiscard]] ERHISurfaceTransform GetSwapchainTransform() const noexcept override;
	[[nodiscard]] const FRHICapabilities& GetCapabilities() const noexcept override
	{
		return Context.Capabilities();
	}
	[[nodiscard]] FRHINativeVulkanHandles GetNativeVulkanHandles() const noexcept override;
	[[nodiscard]] std::uint64_t GetValidationErrorCount() const noexcept override
	{
		return Context.ValidationErrorCount();
	}
	[[nodiscard]] std::uint64_t GetValidationWarningCount() const noexcept override
	{
		return Context.ValidationWarningCount();
	}
	[[nodiscard]] std::uint64_t GetBlockingUploadCount() const noexcept override
	{
		return Resources.BlockingUploadCount();
	}
	[[nodiscard]] std::uint64_t GetReadbackCount() const noexcept override
	{
		return Resources.BlockingReadbackCount();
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
	[[nodiscard]] std::uint64_t GetCompletedFrameEpoch() const noexcept override
	{
		return CompletedFrameEpoch.load(std::memory_order_acquire);
	}
	[[nodiscard]] bool IsFrameEpochComplete(std::uint64_t Epoch) const noexcept override
	{
		return Epoch == 0 || Epoch <= CompletedFrameEpoch.load(std::memory_order_acquire);
	}
	[[nodiscard]] bool IsSlotComplete(std::size_t Slot) const noexcept override
	{
		if (Slot >= FramesInFlight || Slot >= KMaxFramesInFlight)
		{
			return false;
		}
		return SlotCompleteEpoch[Slot].load(std::memory_order_acquire)
			>= SlotSubmittedEpoch[Slot].load(std::memory_order_acquire);
	}
	[[nodiscard]] std::size_t GetFramesInFlight() const noexcept override { return FramesInFlight; }

	// ── IRHI persistent pipeline cache ───────────────────────────────────────────────────

	bool LoadPipelineCacheBytes(std::span<const std::byte> CacheBytes) override;
	bool SavePipelineCacheBytes(std::vector<std::byte>& OutCacheBytes) override;
	void GetPipelineCacheStats(FRHIPipelineCacheStats& OutStats) override;

	// ── IRHI async compute ───────────────────────────────────────────────────────────────

	bool             SubmitAsyncCompute(FRHICommandListHandle CommandList,
		std::uint64_t& OutAsyncEpoch) override;
	bool             IsAsyncComputeComplete(std::uint64_t AsyncEpoch) override;
	IRHICommandList* AcquireAsyncComputeCommandList(std::size_t Slot) override;
	IRHICommandList* AcquireAsyncComputeCommandListForWorker(std::size_t Slot,
		std::size_t ParallelWorkerSlot) override;
	bool             SubmitGraphBatches(std::size_t Slot,
		std::span<const FRHISubmitBatch> Batches, FRHITextureHandle PresentSrcTexture) override;

	// ── IRHI transient aliasing heaps ────────────────────────────────────────────────────

	FRHIMemoryRequirements GetTextureMemoryRequirements(const FRHITextureDesc& Desc) override;
	FRHIMemoryRequirements GetBufferMemoryRequirements(const FRHIBufferDesc& Desc) override;
	FRHIAliasingHeapHandle CreateAliasingHeap(std::uint64_t SizeBytes,
		std::uint32_t MemoryTypeBits) override;
	std::uint32_t          GetAliasingHeapMemoryTypeMask(
		FRHIAliasingHeapHandle Heap) const noexcept override;
	void                   DestroyAliasingHeap(FRHIAliasingHeapHandle Heap) override;
	FRHITextureHandle      CreateAliasedTexture(FRHIAliasingHeapHandle Heap,
		std::uint64_t HeapOffset, const FRHITextureDesc& Desc) override;
	FRHIBufferHandle       CreateAliasedBuffer(FRHIAliasingHeapHandle Heap,
		std::uint64_t HeapOffset, const FRHIBufferDesc& Desc) override;

private:
	[[nodiscard]] bool IsAcceptingCalls() const noexcept
	{
		return !bStopping.load(std::memory_order_acquire) && Server.IsRunning();
	}

	[[nodiscard]] bool InitializeOnServer(std::size_t InFramesInFlight,
		std::size_t ParallelWorkerSlots, const FVulkanCapabilityMask& CapabilityMask, bool bEnableValidation,
		HAL::FWindowSurface&& InSurface);
	void ShutdownOnServer();

	// Presentation surface management (RHI server thread only)
	void DetachSurfaceOnServer();
	void InvalidateSwapchainFramebuffersOnServer();
	void ClearAcquiredSwapchainOnServer(std::size_t Slot);
	void ClearAllAcquiredSwapchainsOnServer();
	[[nodiscard]] FRHITextureHandle AcquireSwapchainTextureOnServer(std::size_t Slot);
	[[nodiscard]] bool AttachSurfaceOnServer(HAL::FWindowSurface&& NewSurface);
	[[nodiscard]] bool SyncPresentationSurfaceOnServer(int VSync, bool bAllowSwapchainCreate);
	void ScheduleSurfaceWatchOnServer();

	[[nodiscard]] bool CreateFrameSyncObjects();
	void               DestroyFrameSyncObjects();
	[[nodiscard]] bool RecreateFenceSignalled(std::size_t Slot);

	[[nodiscard]] bool SubmitOnServer(std::size_t Slot,
		std::span<const FRHICommandListHandle> CommandLists, FRHITextureHandle PresentSrcTexture);
	[[nodiscard]] bool SubmitGraphBatchesOnServer(std::size_t Slot,
		std::span<const FRHISubmitBatch> Batches, FRHITextureHandle PresentSrcTexture);
	[[nodiscard]] bool SubmitWithoutPresent(std::size_t Slot,
		const std::vector<VkCommandBuffer>& CommandBuffers);
	void RecordPresentBlit(std::size_t Slot, std::uint32_t ImageIndex,
		FRHITextureHandle PresentSrcTexture);
	void RecordDirectSwapchainPresentBarrier(std::size_t Slot, std::uint32_t ImageIndex);

	[[nodiscard]] bool CreateTimestampQueryPools();
	void               DestroyTimestampQueryPools();
	void               CaptureTimestamps(std::size_t Slot, std::uint32_t UsedQueries);

	[[nodiscard]] FVulkanCapabilityMask ReadCapabilityMask() const;
	[[nodiscard]] bool                  ReadValidationRequest() const;
	[[nodiscard]] int                   ReadVSyncRequest() const;
	void                                PublishSwapchainState();

	void AdvanceSubmittedEpoch(std::size_t Slot) noexcept;
	void PublishSlotCompletion(std::size_t Slot) noexcept;
	void PublishAllEpochsComplete() noexcept;
	void ResetFrameEpochs() noexcept;

	[[nodiscard]] bool CreateAsyncComputeObjects();
	void               DestroyAsyncComputeObjects();
	[[nodiscard]] bool SubmitAsyncComputeOnServer(FRHICommandListHandle CommandList,
		std::uint64_t& OutAsyncEpoch);
	void               PollAsyncCompletionsOnServer() noexcept;
	[[nodiscard]] bool IsAsyncComputeIdleOnServer() noexcept;
	[[nodiscard]] bool RecreateAsyncFenceSignalled(std::size_t Index);

	static constexpr std::size_t KAsyncComputeFenceRing = 8;

	const FServiceRegistry*   Services = nullptr;
	FThreadedServer           Server{ "RHI" };
	FVulkanContext            Context;
	FVulkanResourceManager    Resources;
	FVulkanCommandListManager CommandLists;
	FVulkanSwapchain          Swapchain;

	// Presentation surface lease owned strictly on the RHI server thread once attached.
	HAL::FWindowSurface ActiveSurface{};
	std::uint64_t       ActiveSurfaceGeneration = 0;
	std::uint64_t       LastObservedRevision    = 0;
	std::uint64_t       SurfaceWatchEpoch       = 0;
	bool                bSurfaceWatchScheduled  = false;

	std::size_t       FramesInFlight = 0;
	std::size_t       WorkerSlots    = 0;
	std::atomic<bool> bInitialized{ false };
	std::atomic<bool> bHeadless{ true };
	std::atomic<bool> bHasPresentationSurface{ false };
	std::atomic<bool> bStopping{ false };
	std::atomic<bool> bStopPosted{ false };
	std::atomic<bool> bStopDrained{ false };

	std::atomic<bool>          bResizeRequested{ false };
	std::atomic<std::uint32_t> PendingWidth{ 0 };
	std::atomic<std::uint32_t> PendingHeight{ 0 };

	FRHIExtent2D LastSubmitWindowExtent{};

	std::atomic<int>           CachedSwapchainFormat{ static_cast<int>(ERHIFormat::Unknown) };
	std::atomic<std::uint32_t> CachedSwapchainWidth{ 0 };
	std::atomic<std::uint32_t> CachedSwapchainHeight{ 0 };
	std::atomic<int>           CachedSwapchainTransform{ static_cast<int>(ERHISurfaceTransform::Identity) };

	struct FAcquiredSwapchainSlot
	{
		bool              bAcquired  = false;
		std::uint32_t     ImageIndex = 0;
		FRHITextureHandle Handle{};
	};
	std::array<FAcquiredSwapchainSlot, KMaxFramesInFlight> AcquiredSwapchainSlots{};

	std::vector<VkFence>         InFlightFences;
	std::vector<VkSemaphore>     ImageAvailableSemaphores;
	std::vector<VkCommandPool>   PresentCommandPools;
	std::vector<VkCommandBuffer> PresentCommandBuffers;

	std::atomic<std::uint64_t> CurrentFrameEpoch{ 0 };
	std::atomic<std::uint64_t> CompletedFrameEpoch{ 0 };
	std::array<std::atomic<std::uint64_t>, KMaxFramesInFlight> SlotSubmittedEpoch{};
	std::array<std::atomic<std::uint64_t>, KMaxFramesInFlight> SlotCompleteEpoch{};

	std::vector<VkQueryPool>                TimestampQueryPools;
	mutable std::mutex                      TimestampMutex;
	std::vector<std::vector<std::uint64_t>> SlotTimestampTicks;
	double                                  TimestampPeriodNs   = 0.0;
	std::uint32_t                           MaxTimestampQueries = 0;
	std::unique_ptr<std::atomic<std::uint32_t>[]> SlotQueryHighWater;
	std::vector<std::atomic<std::uint32_t>*>      SlotQueryHighWaterView;

	std::array<VkFence, KAsyncComputeFenceRing>       AsyncFences{};
	std::array<std::uint64_t, KAsyncComputeFenceRing> AsyncFenceEpochs{};
	std::atomic<std::uint64_t> CurrentAsyncEpoch{ 0 };
	std::atomic<std::uint64_t> CompletedAsyncEpoch{ 0 };
	std::atomic<std::uint64_t> AsyncSubmitCount{ 0 };
	bool bAsyncPoolDirty = false;

	// Timeline semaphore for RDG multi-queue cross-batch synchronization (Graphics <-> AsyncCompute).
	VkSemaphore   GraphTimelineSemaphore = VK_NULL_HANDLE;
	std::uint64_t GraphTimelineCounter   = 0;
	std::array<std::uint64_t, KMaxFramesInFlight> SlotAsyncTimelineValue{};
};

// ── Module lifecycle ───────────────────────────────────────────────────────────────────────

bool FVulkanRHIModule::Startup(FModuleContext& ModuleContext)
{
	Services = &ModuleContext.Services;
	bStopping.store(false, std::memory_order_release);
	bStopPosted.store(false, std::memory_order_release);
	bStopDrained.store(false, std::memory_order_release);

	if (auto CVars = GetCVarRegistry(ModuleContext.Services))
	{
		(void)CVars->RegisterInt(KVSyncCVar, 1,
			"0 = mailbox/immediate present (no vsync), 1 = FIFO vsync.", ECVarFlags::Shipping);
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
		MAHO_LOG_ERROR("RHI", "FThreadedServer(\"RHI\") failed to start");
		return false;
	}

	if (!ModuleContext.Services.Register<IRHI>(this))
	{
		MAHO_LOG_ERROR("RHI", "IRHI service registration failed");
		Server.Shutdown();
		return false;
	}

	MAHO_LOG_INFO("RHI", "Vulkan 1.1+ RHI plugin ready (dedicated 'RHI' submission thread)");
	return true;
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
		const bool bPosted = Server.TryPost([this]()
		{
			ShutdownOnServer();
			bStopDrained.store(true, std::memory_order_release);
		});
		if (bPosted)
		{
			bStopPosted.store(true, std::memory_order_release);
		}
		else
		{
			bStopDrained.store(true, std::memory_order_release);
		}
	}
	catch (...)
	{
		// Fall back to reporting drained only if server is no longer running.
		if (!Server.IsRunning())
		{
			bStopDrained.store(true, std::memory_order_release);
		}
	}
}

EModuleStopStatus FVulkanRHIModule::PollStop(FModuleContext&) noexcept
{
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

	// By the time Shutdown runs, RequestStop + PollStop have drained ShutdownOnServer.
	// Guard defensively in case Shutdown is invoked directly without prior stop.
	if (Server.IsRunning())
	{
		try
		{
			if (!bStopDrained.load(std::memory_order_acquire))
			{
				Server.Invoke([this]() { ShutdownOnServer(); });
			}
		}
		catch (...)
		{
		}
		Server.Shutdown();
	}

	Services = nullptr;
	MAHO_LOG_INFO("RHI", "Vulkan 1.1+ RHI plugin shut down");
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

int FVulkanRHIModule::ReadVSyncRequest() const
{
	const FServiceRegistry& Registry = Services ? *Services : GetServiceRegistry();
	if (auto CVars = GetCVarRegistry(Registry))
	{
		if (IConsoleVariable* Variable = CVars->Find(KVSyncCVar))
		{
			return Variable->GetInt() != 0 ? 1 : 0;
		}
	}
	return 1;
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
	++SurfaceWatchEpoch;
	if (Context.IsInitialized())
	{
		Context.WaitDeviceIdle();
	}
	ClearAllAcquiredSwapchainsOnServer();
	InvalidateSwapchainFramebuffersOnServer();
	Swapchain.Shutdown();
	Context.DestroySurface();
	ActiveSurface.Reset();
	ActiveSurfaceGeneration = 0;
	LastObservedRevision    = 0;
	LastSubmitWindowExtent  = FRHIExtent2D{};
	bResizeRequested.store(false, std::memory_order_release);
	PendingWidth.store(0, std::memory_order_release);
	PendingHeight.store(0, std::memory_order_release);
	bHasPresentationSurface.store(false, std::memory_order_release);
	PublishSwapchainState();
}

void FVulkanRHIModule::ScheduleSurfaceWatchOnServer()
{
	if (!ActiveSurface || bSurfaceWatchScheduled || bStopping.load(std::memory_order_acquire)
		|| !Server.IsRunning())
	{
		return;
	}

	bSurfaceWatchScheduled = true;
	const std::uint64_t ExpectedEpoch = SurfaceWatchEpoch;

	// Lightweight idle revocation / state watcher running periodically on the RHI server thread.
	// Short wait (15 ms) ensures other RHI commands remain responsive while guaranteeing that
	// revocation or native loss is honoured promptly even when no frames are being submitted.
	if (!Server.TryPost([this, ExpectedEpoch]()
	{
		bSurfaceWatchScheduled = false;
		if (ExpectedEpoch != SurfaceWatchEpoch || !ActiveSurface
			|| bStopping.load(std::memory_order_acquire))
		{
			if (bStopping.load(std::memory_order_acquire))
			{
				ShutdownOnServer();
				bStopDrained.store(true, std::memory_order_release);
			}
			return;
		}

		const HAL::FWindowSurfaceState State = ActiveSurface.GetState();
		if (State.Revoking || State.Lost)
		{
			MAHO_LOG_INFO("RHI", "presentation surface revoked/lost while idle; releasing graphics surface");
			DetachSurfaceOnServer();
			return;
		}

		if (State.Revision != LastObservedRevision)
		{
			LastObservedRevision = State.Revision;
			if (!State.CanPresent())
			{
				if (Swapchain.IsValid())
				{
					Context.WaitDeviceIdle();
					(void)Swapchain.Recreate(0, 0, ReadVSyncRequest());
					PublishSwapchainState();
				}
			}
			else
			{
				bResizeRequested.store(true, std::memory_order_release);
			}
		}
		else if (ActiveSurface.WaitForChange(LastObservedRevision, std::chrono::milliseconds(15)))
		{
			const HAL::FWindowSurfaceState Updated = ActiveSurface.GetState();
			if (Updated.Revoking || Updated.Lost)
			{
				MAHO_LOG_INFO("RHI", "presentation surface revoked/lost during idle wait; releasing");
				DetachSurfaceOnServer();
				return;
			}
		}

		if (bStopping.load(std::memory_order_acquire))
		{
			ShutdownOnServer();
			bStopDrained.store(true, std::memory_order_release);
			return;
		}
		ScheduleSurfaceWatchOnServer();
	}))
	{
		bSurfaceWatchScheduled = false;
	}
}

bool FVulkanRHIModule::AttachSurfaceOnServer(HAL::FWindowSurface&& NewSurface)
{
	DetachSurfaceOnServer();

	if (!NewSurface)
	{
		bHeadless.store(true, std::memory_order_release);
		PublishSwapchainState();
		return true;
	}

	if (!Context.IsInitialized() || !Context.IsWsiEnabled())
	{
		MAHO_LOG_ERROR("RHI", "AttachSurface rejected: device was initialized headless (WSI disabled)");
		NewSurface.Reset();
		return false;
	}

	const HAL::FWindowSurfaceState State = NewSurface.GetState();
	if (State.Revoking || State.Lost)
	{
		MAHO_LOG_WARN("RHI", "AttachSurface rejected: surface is already revoking or lost");
		NewSurface.Reset();
		return false;
	}

	ActiveSurface           = std::move(NewSurface);
	ActiveSurfaceGeneration = State.Metrics.Generation;
	LastObservedRevision    = State.Revision;
	bHeadless.store(false, std::memory_order_release);
	bHasPresentationSurface.store(true, std::memory_order_release);

	// If the window is already visible/presentable, build the VkSurfaceKHR + Swapchain eagerly.
	// If it is currently hidden/minimized, keep the lease armed and build lazily once CanPresent().
	if (!SyncPresentationSurfaceOnServer(ReadVSyncRequest(), true))
	{
		DetachSurfaceOnServer();
		return false;
	}

	ScheduleSurfaceWatchOnServer();
	return true;
}

bool FVulkanRHIModule::SyncPresentationSurfaceOnServer(int VSync, bool bAllowSwapchainCreate)
{
	if (!ActiveSurface)
	{
		return true;
	}

	const HAL::FWindowSurfaceState State = ActiveSurface.GetState();
	LastObservedRevision                 = State.Revision;

	if (State.Revoking || State.Lost)
	{
		MAHO_LOG_INFO("RHI", "presentation surface revoked/lost (revoking={}, lost={}); releasing",
			State.Revoking, State.Lost);
		DetachSurfaceOnServer();
		return true;
	}

	if (!State.CanPresent())
	{
		if (Swapchain.IsValid())
		{
			Context.WaitDeviceIdle();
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
			Context.WaitDeviceIdle();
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
		Context.WaitDeviceIdle();
		ClearAllAcquiredSwapchainsOnServer();
		InvalidateSwapchainFramebuffersOnServer();
		Swapchain.Shutdown();
		if (!Context.CreateSurfaceFromNative(Native))
		{
			MAHO_LOG_ERROR("RHI", "failed to create VkSurfaceKHR for attached FWindowSurface");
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
			if (!Swapchain.IsValid() && !Swapchain.IsMinimized())
			{
				bResizeRequested.store(true, std::memory_order_release);
			}
			else
			{
				bResizeRequested.store(false, std::memory_order_release);
			}
			PublishSwapchainState();
		}
	}

	return true;
}

// ── Device lifetime ────────────────────────────────────────────────────────────────────────

bool FVulkanRHIModule::Initialize(FRHIInitDesc&& Desc)
{
	if (bInitialized.load(std::memory_order_acquire))
	{
		Desc.Surface.Reset();
		return true;
	}
	if (!IsAcceptingCalls())
	{
		MAHO_LOG_ERROR("RHI", "Initialize called while RHI server is stopped or stopping");
		Desc.Surface.Reset();
		return false;
	}
	if (Desc.FramesInFlight == 0 || Desc.FramesInFlight > KMaxFramesInFlight)
	{
		MAHO_LOG_ERROR("RHI", "Initialize rejected K={} (allowed 1..{})",
			Desc.FramesInFlight, KMaxFramesInFlight);
		Desc.Surface.Reset();
		return false;
	}

	const FVulkanCapabilityMask CapabilityMask    = ReadCapabilityMask();
	const bool                  bEnableValidation = ReadValidationRequest();

	const bool bOk = Server.Invoke([this,
		InFramesInFlight = Desc.FramesInFlight,
		InWorkerSlots    = Desc.ParallelWorkerSlots,
		CapabilityMask,
		bEnableValidation,
		Surface          = std::move(Desc.Surface)]() mutable -> bool
	{
		return InitializeOnServer(InFramesInFlight, InWorkerSlots, CapabilityMask,
			bEnableValidation, std::move(Surface));
	});

	if (!bOk)
	{
		MAHO_LOG_ERROR("RHI", "device initialization failed");
	}
	return bOk;
}

bool FVulkanRHIModule::InitializeOnServer(std::size_t InFramesInFlight,
	std::size_t ParallelWorkerSlots, const FVulkanCapabilityMask& CapabilityMask, bool bEnableValidation,
	HAL::FWindowSurface&& InSurface)
{
	if (bInitialized.load(std::memory_order_acquire))
	{
		InSurface.Reset();
		return true;
	}

	const bool bHeadlessMode = !static_cast<bool>(InSurface);
	FramesInFlight           = InFramesInFlight;
	WorkerSlots              = (std::max)(std::size_t{ 1 }, ParallelWorkerSlots);
	bHeadless.store(bHeadlessMode, std::memory_order_release);
	bHasPresentationSurface.store(false, std::memory_order_release);
	ResetFrameEpochs();

	HAL::FNativeWindow InitialNative{};
	bool bHasInitialNative = false;
	HAL::FWindowSurfaceState InitialState{};
	if (!bHeadlessMode)
	{
		InitialState = InSurface.GetState();
		if (InitialState.Revoking || InitialState.Lost)
		{
			MAHO_LOG_ERROR("RHI", "Initialize rejected a revoking/lost FWindowSurface");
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

	Resources.Initialize(Context, FramesInFlight);
	CommandLists.Initialize(Context, Resources, FramesInFlight, WorkerSlots);

	if (!CreateFrameSyncObjects())
	{
		InSurface.Reset();
		ShutdownOnServer();
		return false;
	}
	if (!CreateTimestampQueryPools())
	{
		MAHO_LOG_WARN("RHI", "GPU timestamps are unavailable on this device; per-pass profiling is off");
	}
	if (!CreateAsyncComputeObjects())
	{
		MAHO_LOG_WARN("RHI", "async compute is unavailable on this device; SubmitAsyncCompute will refuse");
	}

	if (!bHeadlessMode)
	{
		ActiveSurface           = std::move(InSurface);
		ActiveSurfaceGeneration = bHasInitialNative ? InitialNative.Generation : InitialState.Metrics.Generation;
		LastObservedRevision    = InitialState.Revision;
		bHasPresentationSurface.store(true, std::memory_order_release);

		if (Context.GetSurface() != VK_NULL_HANDLE)
		{
			const std::uint32_t W = static_cast<std::uint32_t>(std::max(0, InitialState.Metrics.PixelWidth));
			const std::uint32_t H = static_cast<std::uint32_t>(std::max(0, InitialState.Metrics.PixelHeight));
			if (W > 0 && H > 0)
			{
				Swapchain.Initialize(Context, W, H, ReadVSyncRequest());
				if (!Swapchain.IsValid() && !Swapchain.IsMinimized())
				{
					MAHO_LOG_ERROR("RHI", "initial swapchain creation failed ({}x{})", W, H);
					ShutdownOnServer();
					return false;
				}
			}
		}

		ScheduleSurfaceWatchOnServer();
	}

	PublishSwapchainState();
	bInitialized.store(true, std::memory_order_release);
	return true;
}

bool FVulkanRHIModule::AttachSurface(HAL::FWindowSurface&& Surface)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		Surface.Reset();
		return false;
	}
	return Server.Invoke([this, S = std::move(Surface)]() mutable -> bool
	{
		return AttachSurfaceOnServer(std::move(S));
	});
}

void FVulkanRHIModule::DetachSurface()
{
	if (!Server.IsRunning())
	{
		return;
	}
	try
	{
		Server.Invoke([this]() { DetachSurfaceOnServer(); });
	}
	catch (...)
	{
	}
}

bool FVulkanRHIModule::CreateFrameSyncObjects()
{
	const VkDevice Device = Context.GetDevice();

	InFlightFences.assign(FramesInFlight, VK_NULL_HANDLE);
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
		if (vkCreateFence(Device, &FenceInfo, nullptr, &InFlightFences[Slot]) != VK_SUCCESS
			|| vkCreateSemaphore(Device, &SemaphoreInfo, nullptr, &ImageAvailableSemaphores[Slot]) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI", "frame sync object creation failed for slot {}", Slot);
			return false;
		}

		VkCommandPoolCreateInfo PoolInfo{};
		PoolInfo.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		PoolInfo.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		PoolInfo.queueFamilyIndex = Context.GetGraphicsFamily();
		if (vkCreateCommandPool(Device, &PoolInfo, nullptr, &PresentCommandPools[Slot]) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI", "present command pool creation failed for slot {}", Slot);
			return false;
		}

		VkCommandBufferAllocateInfo AllocateInfo{};
		AllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		AllocateInfo.commandPool        = PresentCommandPools[Slot];
		AllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		AllocateInfo.commandBufferCount = 1;
		if (vkAllocateCommandBuffers(Device, &AllocateInfo, &PresentCommandBuffers[Slot]) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI", "present command buffer allocation failed for slot {}", Slot);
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
			MAHO_LOG_ERROR("RHI", "timestamp query pool creation failed for slot {}", Slot);
			DestroyTimestampQueryPools();
			return false;
		}
	}

	{
		const std::lock_guard Lock(TimestampMutex);
		SlotTimestampTicks.assign(FramesInFlight,
			std::vector<std::uint64_t>(KMaxTimestampQueriesPerSlot, 0));
	}

	SlotQueryHighWater = std::make_unique<std::atomic<std::uint32_t>[]>(FramesInFlight);
	SlotQueryHighWaterView.assign(FramesInFlight, nullptr);
	for (std::size_t Slot = 0; Slot < FramesInFlight; ++Slot)
	{
		SlotQueryHighWater[Slot].store(0, std::memory_order_relaxed);
		SlotQueryHighWaterView[Slot] = &SlotQueryHighWater[Slot];
	}

	CommandLists.SetTimestampPools(std::span<const VkQueryPool>(TimestampQueryPools));
	CommandLists.SetTimestampHighWater(std::span<std::atomic<std::uint32_t>*>(SlotQueryHighWaterView));

	TimestampPeriodNs   = static_cast<double>(Properties.limits.timestampPeriod);
	MaxTimestampQueries = KMaxTimestampQueriesPerSlot;

	MAHO_LOG_INFO("RHI", "GPU timestamps ready: {} queries x {} slots, {} ns/tick", MaxTimestampQueries,
		FramesInFlight, TimestampPeriodNs);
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
	SlotQueryHighWater.reset();
	SlotQueryHighWaterView.clear();

	const std::lock_guard Lock(TimestampMutex);
	SlotTimestampTicks.clear();
	TimestampPeriodNs   = 0.0;
	MaxTimestampQueries = 0;
}

void FVulkanRHIModule::CaptureTimestamps(std::size_t Slot, std::uint32_t UsedQueries)
{
	if (Slot >= TimestampQueryPools.size() || TimestampQueryPools[Slot] == VK_NULL_HANDLE
		|| MaxTimestampQueries == 0)
	{
		return;
	}

	if (UsedQueries == 0)
	{
		const std::lock_guard Lock(TimestampMutex);
		SlotTimestampTicks[Slot].assign(MaxTimestampQueries, 0);
		return;
	}

	const std::uint32_t QueryCount = (std::min)(UsedQueries, MaxTimestampQueries);
	std::vector<std::uint64_t> Raw(static_cast<std::size_t>(QueryCount) * 2, 0);
	const VkResult Result = vkGetQueryPoolResults(Context.GetDevice(), TimestampQueryPools[Slot], 0,
		QueryCount, Raw.size() * sizeof(std::uint64_t), Raw.data(), 2 * sizeof(std::uint64_t),
		VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);

	if (Result != VK_SUCCESS && Result != VK_NOT_READY)
	{
		return;
	}

	const std::lock_guard Lock(TimestampMutex);
	std::vector<std::uint64_t>& Ticks = SlotTimestampTicks[Slot];
	if (Ticks.size() != MaxTimestampQueries)
	{
		Ticks.assign(MaxTimestampQueries, 0);
	}
	for (std::uint32_t Query = 0; Query < MaxTimestampQueries; ++Query)
	{
		Ticks[Query] = (Query < QueryCount && Raw[Query * 2 + 1] != 0) ? Raw[Query * 2] : 0;
	}
}

std::uint32_t FVulkanRHIModule::ReadFrameTimestamps(std::size_t Slot,
	std::span<std::uint64_t> OutTicks) const
{
	if (OutTicks.empty())
	{
		return 0;
	}

	const std::lock_guard Lock(TimestampMutex);
	if (Slot >= SlotTimestampTicks.size())
	{
		return 0;
	}

	const std::vector<std::uint64_t>& Ticks = SlotTimestampTicks[Slot];
	const std::size_t Count = (std::min)(OutTicks.size(), Ticks.size());
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		OutTicks[Index] = Ticks[Index];
	}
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
		for (VkFence Fence : InFlightFences)
		{
			if (Fence != VK_NULL_HANDLE)
			{
				vkDestroyFence(Device, Fence, nullptr);
			}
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

bool FVulkanRHIModule::RecreateFenceSignalled(std::size_t Slot)
{
	if (Slot >= InFlightFences.size())
	{
		return false;
	}
	const VkDevice Device = Context.GetDevice();
	if (Device == VK_NULL_HANDLE)
	{
		return false;
	}
	if (InFlightFences[Slot] != VK_NULL_HANDLE)
	{
		vkDestroyFence(Device, InFlightFences[Slot], nullptr);
		InFlightFences[Slot] = VK_NULL_HANDLE;
	}

	VkFenceCreateInfo FenceInfo{};
	FenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	FenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
	return vkCreateFence(Device, &FenceInfo, nullptr, &InFlightFences[Slot]) == VK_SUCCESS;
}

// ── Frame epochs ───────────────────────────────────────────────────────────────────────────

void FVulkanRHIModule::AdvanceSubmittedEpoch(std::size_t Slot) noexcept
{
	if (Slot >= KMaxFramesInFlight)
	{
		return;
	}
	const std::uint64_t Epoch = CurrentFrameEpoch.fetch_add(1, std::memory_order_acq_rel) + 1;
	SlotSubmittedEpoch[Slot].store(Epoch, std::memory_order_release);
}

void FVulkanRHIModule::PublishSlotCompletion(std::size_t Slot) noexcept
{
	if (Slot >= KMaxFramesInFlight)
	{
		return;
	}
	const std::uint64_t Submitted = SlotSubmittedEpoch[Slot].load(std::memory_order_acquire);
	if (Submitted == 0)
	{
		return;
	}

	std::uint64_t SlotComplete = SlotCompleteEpoch[Slot].load(std::memory_order_acquire);
	while (SlotComplete < Submitted
		&& !SlotCompleteEpoch[Slot].compare_exchange_weak(SlotComplete, Submitted,
			std::memory_order_acq_rel, std::memory_order_acquire))
	{
	}

	std::uint64_t Completed = CompletedFrameEpoch.load(std::memory_order_acquire);
	while (Completed < Submitted
		&& !CompletedFrameEpoch.compare_exchange_weak(Completed, Submitted,
			std::memory_order_acq_rel, std::memory_order_acquire))
	{
	}
}

void FVulkanRHIModule::PublishAllEpochsComplete() noexcept
{
	const std::uint64_t Current = CurrentFrameEpoch.load(std::memory_order_acquire);
	CompletedFrameEpoch.store(Current, std::memory_order_release);
	for (std::size_t Slot = 0; Slot < KMaxFramesInFlight; ++Slot)
	{
		SlotCompleteEpoch[Slot].store(SlotSubmittedEpoch[Slot].load(std::memory_order_acquire),
			std::memory_order_release);
	}
}

void FVulkanRHIModule::ResetFrameEpochs() noexcept
{
	CurrentFrameEpoch.store(0, std::memory_order_release);
	CompletedFrameEpoch.store(0, std::memory_order_release);
	for (std::size_t Slot = 0; Slot < KMaxFramesInFlight; ++Slot)
	{
		SlotSubmittedEpoch[Slot].store(0, std::memory_order_release);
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
		MAHO_LOG_ERROR("RHI", "the async-compute command pool could not be created");
		return false;
	}

	VkFenceCreateInfo FenceInfo{};
	FenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	FenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;

	for (std::size_t Index = 0; Index < KAsyncComputeFenceRing; ++Index)
	{
		if (vkCreateFence(Context.GetDevice(), &FenceInfo, nullptr, &AsyncFences[Index]) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI", "async-compute fence {} creation failed", Index);
			AsyncFences[Index] = VK_NULL_HANDLE;
			DestroyAsyncComputeObjects();
			return false;
		}
		AsyncFenceEpochs[Index] = 0;
	}

	CurrentAsyncEpoch.store(0, std::memory_order_release);
	CompletedAsyncEpoch.store(0, std::memory_order_release);
	AsyncSubmitCount.store(0, std::memory_order_release);
	bAsyncPoolDirty = false;

	GraphTimelineCounter = 0;
	SlotAsyncTimelineValue.fill(0);
	if (Context.Capabilities().bTimelineSemaphore)
	{
		VkSemaphoreTypeCreateInfo TypeInfo{};
		TypeInfo.sType         = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
		TypeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
		TypeInfo.initialValue  = 0;

		VkSemaphoreCreateInfo SemInfo{};
		SemInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
		SemInfo.pNext = &TypeInfo;
		if (vkCreateSemaphore(Context.GetDevice(), &SemInfo, nullptr, &GraphTimelineSemaphore) != VK_SUCCESS)
		{
			GraphTimelineSemaphore = VK_NULL_HANDLE;
			MAHO_LOG_WARN("RHI", "failed to create RDG timeline semaphore; multi-queue sync will serialize");
		}
	}
	return true;
}

void FVulkanRHIModule::DestroyAsyncComputeObjects()
{
	const VkDevice Device = Context.GetDevice();
	if (Device != VK_NULL_HANDLE)
	{
		if (GraphTimelineSemaphore != VK_NULL_HANDLE)
		{
			vkDestroySemaphore(Device, GraphTimelineSemaphore, nullptr);
			GraphTimelineSemaphore = VK_NULL_HANDLE;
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
	bAsyncPoolDirty = false;
	CommandLists.ShutdownAsync();
}

bool FVulkanRHIModule::RecreateAsyncFenceSignalled(std::size_t Index)
{
	if (Index >= KAsyncComputeFenceRing || Context.GetDevice() == VK_NULL_HANDLE)
	{
		return false;
	}
	if (AsyncFences[Index] != VK_NULL_HANDLE)
	{
		vkDestroyFence(Context.GetDevice(), AsyncFences[Index], nullptr);
		AsyncFences[Index] = VK_NULL_HANDLE;
	}

	VkFenceCreateInfo FenceInfo{};
	FenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	FenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
	return vkCreateFence(Context.GetDevice(), &FenceInfo, nullptr, &AsyncFences[Index]) == VK_SUCCESS;
}

void FVulkanRHIModule::PollAsyncCompletionsOnServer() noexcept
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
		if (vkGetFenceStatus(Device, AsyncFences[Index]) != VK_SUCCESS)
		{
			break;
		}
		++Completed;
	}

	if (Completed != CompletedAsyncEpoch.load(std::memory_order_relaxed))
	{
		CompletedAsyncEpoch.store(Completed, std::memory_order_release);
	}
}

bool FVulkanRHIModule::IsAsyncComputeIdleOnServer() noexcept
{
	PollAsyncCompletionsOnServer();
	if (CompletedAsyncEpoch.load(std::memory_order_acquire)
		< CurrentAsyncEpoch.load(std::memory_order_acquire))
	{
		return false;
	}
	if (GraphTimelineSemaphore != VK_NULL_HANDLE && GraphTimelineCounter > 0)
	{
		const auto GetCounterFn = Context.DynamicFunctions().GetSemaphoreCounterValue;
		if (GetCounterFn == nullptr)
		{
			return false;
		}
		std::uint64_t CounterValue = 0;
		if (GetCounterFn(Context.GetDevice(), GraphTimelineSemaphore, &CounterValue) != VK_SUCCESS
			|| CounterValue < GraphTimelineCounter)
		{
			return false;
		}
	}
	return true;
}

bool FVulkanRHIModule::SubmitAsyncComputeOnServer(FRHICommandListHandle CommandList,
	std::uint64_t& OutAsyncEpoch)
{
	OutAsyncEpoch = 0;
	if (!Context.IsInitialized() || Context.GetDevice() == VK_NULL_HANDLE)
	{
		return false;
	}

	VkCommandBuffer NativeCommandBuffer = VK_NULL_HANDLE;
	if (!CommandLists.ResolveAsync(CommandList, NativeCommandBuffer)
		|| NativeCommandBuffer == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI", "SubmitAsyncCompute rejected invalid or non-async command list {}/{}",
			CommandList.Index, CommandList.Generation);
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
	const std::size_t   Index = static_cast<std::size_t>(Epoch % KAsyncComputeFenceRing);

	if (AsyncFenceEpochs[Index] != 0 && AsyncFences[Index] != VK_NULL_HANDLE)
	{
		(void)vkWaitForFences(Device, 1, &AsyncFences[Index], VK_TRUE, UINT64_MAX);
	}
	if (AsyncFences[Index] == VK_NULL_HANDLE || vkResetFences(Device, 1, &AsyncFences[Index]) != VK_SUCCESS)
	{
		if (!RecreateAsyncFenceSignalled(Index))
		{
			return false;
		}
	}

	VkSubmitInfo SubmitInfo{};
	SubmitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	SubmitInfo.commandBufferCount = 1;
	SubmitInfo.pCommandBuffers    = &NativeCommandBuffer;

	const VkResult Result = vkQueueSubmit(Queue, 1, &SubmitInfo, AsyncFences[Index]);
	if (Result != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI", "async-compute vkQueueSubmit failed: {}", static_cast<int>(Result));
		(void)RecreateAsyncFenceSignalled(Index);
		AsyncFenceEpochs[Index] = 0;
		return false;
	}

	AsyncFenceEpochs[Index] = Epoch;
	CurrentAsyncEpoch.store(Epoch, std::memory_order_release);
	AsyncSubmitCount.fetch_add(1, std::memory_order_relaxed);
	bAsyncPoolDirty = true;
	OutAsyncEpoch   = Epoch;
	PollAsyncCompletionsOnServer();
	return true;
}

bool FVulkanRHIModule::SubmitAsyncCompute(FRHICommandListHandle CommandList,
	std::uint64_t& OutAsyncEpoch)
{
	OutAsyncEpoch = 0;
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return false;
	}
	return Server.Invoke([this, CommandList, &OutAsyncEpoch]() -> bool
	{
		return SubmitAsyncComputeOnServer(CommandList, OutAsyncEpoch);
	});
}

bool FVulkanRHIModule::IsAsyncComputeComplete(std::uint64_t AsyncEpoch)
{
	if (AsyncEpoch == 0)
	{
		return true;
	}
	if (AsyncEpoch > CurrentAsyncEpoch.load(std::memory_order_acquire))
	{
		return false;
	}
	if (AsyncEpoch <= CompletedAsyncEpoch.load(std::memory_order_acquire))
	{
		return true;
	}
	if (!IsAcceptingCalls())
	{
		return false;
	}

	bool bComplete = false;
	Server.Invoke([this, AsyncEpoch, &bComplete]()
	{
		PollAsyncCompletionsOnServer();
		bComplete = AsyncEpoch <= CompletedAsyncEpoch.load(std::memory_order_acquire);
	});
	return bComplete;
}

IRHICommandList* FVulkanRHIModule::AcquireAsyncComputeCommandList(std::size_t Slot)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return nullptr;
	}
	if (Slot >= FramesInFlight)
	{
		MAHO_LOG_ERROR("RHI", "AcquireAsyncComputeCommandList rejected slot {} (K = {})", Slot,
			FramesInFlight);
		return nullptr;
	}

	return Server.Invoke([this]() -> IRHICommandList*
	{
		if (!Context.IsInitialized())
		{
			return nullptr;
		}
		if (bAsyncPoolDirty && IsAsyncComputeIdleOnServer())
		{
			CommandLists.ResetAsyncPool();
			bAsyncPoolDirty = false;
		}
		return CommandLists.AcquireAsync();
	});
}

IRHICommandList* FVulkanRHIModule::AcquireAsyncComputeCommandListForWorker(std::size_t Slot,
	std::size_t ParallelWorkerSlot)
{
	if (!bInitialized.load(std::memory_order_acquire) || bStopping.load(std::memory_order_acquire))
	{
		return nullptr;
	}
	return CommandLists.AcquireAsyncForWorker(Slot, ParallelWorkerSlot);
}

// ── Transient aliasing heaps ───────────────────────────────────────────────────────────────

FRHIMemoryRequirements FVulkanRHIModule::GetTextureMemoryRequirements(const FRHITextureDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return {};
	}
	return Server.Invoke([this, &Desc]() { return Resources.GetTextureMemoryRequirements(Desc); });
}

FRHIMemoryRequirements FVulkanRHIModule::GetBufferMemoryRequirements(const FRHIBufferDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return {};
	}
	return Server.Invoke([this, &Desc]() { return Resources.GetBufferMemoryRequirements(Desc); });
}

FRHIAliasingHeapHandle FVulkanRHIModule::CreateAliasingHeap(std::uint64_t SizeBytes,
	std::uint32_t MemoryTypeBits)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return {};
	}
	return Server.Invoke([this, SizeBytes, MemoryTypeBits]()
	{
		return Resources.CreateAliasingHeap(SizeBytes, MemoryTypeBits);
	});
}

std::uint32_t FVulkanRHIModule::GetAliasingHeapMemoryTypeMask(
	FRHIAliasingHeapHandle Heap) const noexcept
{
	if (!Heap.IsValid() || !bInitialized.load(std::memory_order_acquire))
	{
		return 0u;
	}
	return Resources.GetAliasingHeapMemoryTypeMask(Heap);
}

void FVulkanRHIModule::DestroyAliasingHeap(FRHIAliasingHeapHandle Heap)
{
	if (!Heap.IsValid() || !bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return;
	}
	Server.Invoke([this, Heap]() { (void)Resources.DestroyAliasingHeap(Heap); });
}

FRHITextureHandle FVulkanRHIModule::CreateAliasedTexture(FRHIAliasingHeapHandle Heap,
	std::uint64_t HeapOffset, const FRHITextureDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return {};
	}
	return Server.Invoke([this, Heap, HeapOffset, &Desc]()
	{
		return Resources.CreateAliasedTexture(Heap, HeapOffset, Desc);
	});
}

FRHIBufferHandle FVulkanRHIModule::CreateAliasedBuffer(FRHIAliasingHeapHandle Heap,
	std::uint64_t HeapOffset, const FRHIBufferDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return {};
	}
	return Server.Invoke([this, Heap, HeapOffset, &Desc]()
	{
		return Resources.CreateAliasedBuffer(Heap, HeapOffset, Desc);
	});
}

bool FVulkanRHIModule::SubmitGraphBatches(std::size_t Slot,
	std::span<const FRHISubmitBatch> Batches, FRHITextureHandle PresentSrcTexture)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return false;
	}
	return Server.Invoke([this, Slot, Batches, PresentSrcTexture]() -> bool
	{
		return SubmitGraphBatchesOnServer(Slot, Batches, PresentSrcTexture);
	});
}

// ── Persistent pipeline cache ──────────────────────────────────────────────────────────────

bool FVulkanRHIModule::LoadPipelineCacheBytes(std::span<const std::byte> CacheBytes)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return false;
	}
	return Server.Invoke([this, CacheBytes]() -> bool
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
	return Server.Invoke([this, &OutCacheBytes]() -> bool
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
	Server.Invoke([this, &OutStats]() { Resources.GetPipelineCacheStats(OutStats); });
}

// ── Shutdown / WaitIdle / Resize ───────────────────────────────────────────────────────────

void FVulkanRHIModule::ShutdownOnServer()
{
	++SurfaceWatchEpoch;
	if (!Context.IsInitialized())
	{
		ActiveSurface.Reset();
		ActiveSurfaceGeneration = 0;
		LastObservedRevision    = 0;
		bHasPresentationSurface.store(false, std::memory_order_release);
		bInitialized.store(false, std::memory_order_release);
		ResetFrameEpochs();
		return;
	}

	Context.WaitDeviceIdle();
	PublishAllEpochsComplete();

	ClearAllAcquiredSwapchainsOnServer();
	InvalidateSwapchainFramebuffersOnServer();
	DestroyAsyncComputeObjects();
	CommandLists.Shutdown();
	Resources.Shutdown();
	Swapchain.Shutdown();
	DestroyFrameSyncObjects();
	Context.Shutdown();

	// Release the window surface lease ONLY after every Vulkan swapchain & VkSurfaceKHR is destroyed.
	ActiveSurface.Reset();
	ActiveSurfaceGeneration = 0;
	LastObservedRevision    = 0;
	bHasPresentationSurface.store(false, std::memory_order_release);

	PublishSwapchainState();
	bInitialized.store(false, std::memory_order_release);
	bHeadless.store(true, std::memory_order_release);
	ResetFrameEpochs();
}

void FVulkanRHIModule::ShutdownDevice()
{
	if (!Server.IsRunning())
	{
		return;
	}
	try
	{
		Server.Invoke([this]() { ShutdownOnServer(); });
	}
	catch (...)
	{
	}
}

void FVulkanRHIModule::WaitIdle()
{
	if (!Server.IsRunning())
	{
		return;
	}
	try
	{
		Server.Invoke([this]()
		{
			Context.WaitDeviceIdle();
			PublishAllEpochsComplete();
			PollAsyncCompletionsOnServer();
			CompletedAsyncEpoch.store(CurrentAsyncEpoch.load(std::memory_order_acquire),
				std::memory_order_release);
		});
	}
	catch (...)
	{
	}
}

bool FVulkanRHIModule::Resize(std::uint32_t Width, std::uint32_t Height)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return false;
	}

	return Server.Invoke([this, Width, Height]() -> bool
	{
		if (!Context.IsInitialized())
		{
			return false;
		}
		if (bHeadless.load(std::memory_order_acquire) || !ActiveSurface)
		{
			return true;
		}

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
		if (!State.CanPresent())
		{
			Context.WaitDeviceIdle();
			ClearAllAcquiredSwapchainsOnServer();
			InvalidateSwapchainFramebuffersOnServer();
			const bool bOk = Swapchain.Recreate(0, 0, VSync);
			PublishSwapchainState();
			return bOk;
		}

		if (Width != 0 && Height != 0 && Swapchain.IsValid()
			&& Swapchain.GetExtent().width == Width && Swapchain.GetExtent().height == Height
			&& Swapchain.GetVSync() == VSync)
		{
			bResizeRequested.store(false, std::memory_order_release);
			PendingWidth.store(0, std::memory_order_release);
			PendingHeight.store(0, std::memory_order_release);
			return true;
		}

		PendingWidth.store(Width, std::memory_order_release);
		PendingHeight.store(Height, std::memory_order_release);

		Context.WaitDeviceIdle();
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
	return Server.Invoke([this, &Desc]() { return Resources.CreateBuffer(Desc); });
}

void FVulkanRHIModule::DestroyBuffer(FRHIBufferHandle Buffer)
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return;
	}
	try
	{
		Server.Invoke([this, Buffer]() { (void)Resources.DestroyBuffer(Buffer); });
	}
	catch (...)
	{
	}
}

bool FVulkanRHIModule::UploadBuffer(FRHIBufferHandle Buffer, std::span<const std::byte> Data,
	std::uint64_t DstOffset)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return false;
	}
	return Server.Invoke([this, Buffer, Data, DstOffset]()
	{
		return Resources.UploadBuffer(Buffer, Data, DstOffset);
	});
}

FRHITextureHandle FVulkanRHIModule::CreateTexture(const FRHITextureDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return {};
	}
	return Server.Invoke([this, &Desc]() { return Resources.CreateTexture(Desc); });
}

void FVulkanRHIModule::DestroyTexture(FRHITextureHandle Texture)
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return;
	}
	try
	{
		Server.Invoke([this, Texture]() { (void)Resources.DestroyTexture(Texture); });
	}
	catch (...)
	{
	}
}

bool FVulkanRHIModule::UploadTexture(FRHITextureHandle Texture, std::span<const std::byte> PixelData,
	const FRHITextureCopyRegion& Region, ERHITextureState FinalState)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return false;
	}
	return Server.Invoke([this, Texture, PixelData, &Region, FinalState]()
	{
		return Resources.UploadTexture(Texture, PixelData, Region, FinalState);
	});
}

FRHIPipelineHandle FVulkanRHIModule::CreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return {};
	}
	return Server.Invoke([this, &Desc]() { return Resources.CreateGraphicsPipeline(Desc); });
}

void FVulkanRHIModule::DestroyPipeline(FRHIPipelineHandle Pipeline)
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return;
	}
	try
	{
		Server.Invoke([this, Pipeline]() { (void)Resources.DestroyPipeline(Pipeline); });
	}
	catch (...)
	{
	}
}

bool FVulkanRHIModule::GenerateTextureMipmaps(FRHITextureHandle Texture,
	ERHITextureState CurrentState, ERHITextureState FinalState)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return false;
	}
	return Server.Invoke([this, Texture, CurrentState, FinalState]()
	{
		return Resources.GenerateTextureMipmaps(Texture, CurrentState, FinalState);
	});
}

std::uint32_t FVulkanRHIModule::RegisterBindlessTexture(FRHITextureHandle Texture,
	ERHISamplerType Sampler)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls()
		|| !Context.Capabilities().bBindless)
	{
		return KInvalidBindlessIndex;
	}
	return Server.Invoke([this, Texture, Sampler]()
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
		Server.Invoke([this, BindlessIndex]() { Resources.UnregisterBindlessTexture(BindlessIndex); });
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
	return Server.Invoke([this, &Desc]() { return Resources.CreateComputePipeline(Desc); });
}

void FVulkanRHIModule::DestroyComputePipeline(FRHIComputePipelineHandle Pipeline)
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return;
	}
	try
	{
		Server.Invoke([this, Pipeline]() { (void)Resources.DestroyComputePipeline(Pipeline); });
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
	return Server.Invoke([this, Buffer, OutData, SrcOffset]()
	{
		return Resources.ReadbackBuffer(Buffer, OutData, SrcOffset);
	});
}

bool FVulkanRHIModule::ReadbackTexture(FRHITextureHandle Texture, std::uint32_t& OutWidth,
	std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8, ERHITextureState CurrentState)
{
	OutWidth  = 0;
	OutHeight = 0;
	OutRgba8.clear();

	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return false;
	}
	return Server.Invoke([this, Texture, &OutWidth, &OutHeight, &OutRgba8, CurrentState]()
	{
		return Resources.ReadbackTexture(Texture, OutWidth, OutHeight, OutRgba8, CurrentState);
	});
}

// ── Frame protocol ─────────────────────────────────────────────────────────────────────────

void FVulkanRHIModule::BeginFrameSlot(std::size_t Slot)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return;
	}

	Server.Invoke([this, Slot]()
	{
		if (!Context.IsInitialized() || Slot >= InFlightFences.size())
		{
			return;
		}

		const VkDevice Device = Context.GetDevice();
		if (InFlightFences[Slot] != VK_NULL_HANDLE)
		{
			(void)vkWaitForFences(Device, 1, &InFlightFences[Slot], VK_TRUE, UINT64_MAX);
		}
		if (Slot < KMaxFramesInFlight && GraphTimelineSemaphore != VK_NULL_HANDLE
			&& SlotAsyncTimelineValue[Slot] > 0 && Context.DynamicFunctions().WaitSemaphores != nullptr)
		{
			VkSemaphoreWaitInfo WaitInfo{};
			WaitInfo.sType          = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
			WaitInfo.semaphoreCount = 1;
			WaitInfo.pSemaphores    = &GraphTimelineSemaphore;
			WaitInfo.pValues        = &SlotAsyncTimelineValue[Slot];
			(void)Context.DynamicFunctions().WaitSemaphores(Device, &WaitInfo, UINT64_MAX);
			SlotAsyncTimelineValue[Slot] = 0;
		}

		ClearAcquiredSwapchainOnServer(Slot);
		PublishSlotCompletion(Slot);

		const std::uint32_t UsedQueries =
			(SlotQueryHighWater != nullptr && Slot < FramesInFlight)
			? SlotQueryHighWater[Slot].exchange(0, std::memory_order_acq_rel)
			: 0u;
		CaptureTimestamps(Slot, UsedQueries);

		Resources.SetActiveSlot(Slot);
		Resources.FlushDeferredDeletes(Slot);
		CommandLists.BeginFrameSlot(Slot);
		PollAsyncCompletionsOnServer();

		if (Slot < PresentCommandPools.size() && PresentCommandPools[Slot] != VK_NULL_HANDLE)
		{
			(void)vkResetCommandPool(Device, PresentCommandPools[Slot], 0);
		}

		// Observe surface revocation / visibility / size changes promptly at slot admission.
		if (ActiveSurface)
		{
			(void)SyncPresentationSurfaceOnServer(ReadVSyncRequest(), true);
		}
	});
}

IRHICommandList* FVulkanRHIModule::AcquireCommandList(std::size_t Slot,
	std::size_t ParallelWorkerSlot)
{
	if (!bInitialized.load(std::memory_order_acquire) || bStopping.load(std::memory_order_acquire))
	{
		return nullptr;
	}
	return CommandLists.Acquire(Slot, ParallelWorkerSlot);
}

FRHITextureHandle FVulkanRHIModule::AcquireSwapchainTextureOnServer(std::size_t Slot)
{
	if (!Context.IsInitialized() || Slot >= ImageAvailableSemaphores.size()
		|| Slot >= AcquiredSwapchainSlots.size())
	{
		return {};
	}
	if (AcquiredSwapchainSlots[Slot].bAcquired && AcquiredSwapchainSlots[Slot].Handle.IsValid())
	{
		return AcquiredSwapchainSlots[Slot].Handle;
	}

	if (bHeadless.load(std::memory_order_acquire) || !ActiveSurface
		|| Context.GetSurface() == VK_NULL_HANDLE)
	{
		return {};
	}

	const int VSync = ReadVSyncRequest();
	(void)SyncPresentationSurfaceOnServer(VSync, true);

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
			Context.WaitDeviceIdle();
			ClearAllAcquiredSwapchainsOnServer();
			InvalidateSwapchainFramebuffersOnServer();
			(void)Swapchain.Recreate(0, 0, VSync);
			PublishSwapchainState();
		}
		return {};
	}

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
		Context.WaitDeviceIdle();
		ClearAllAcquiredSwapchainsOnServer();
		InvalidateSwapchainFramebuffersOnServer();
		std::uint32_t RequestedWidth  = PendingWidth.exchange(0);
		std::uint32_t RequestedHeight = PendingHeight.exchange(0);
		if (RequestedWidth == 0 || RequestedHeight == 0)
		{
			RequestedWidth  = Window.Width;
			RequestedHeight = Window.Height;
		}
		const bool bRebuilt = Swapchain.Recreate(RequestedWidth, RequestedHeight, VSync);
		bResizeRequested.store(!bRebuilt, std::memory_order_release);
		PublishSwapchainState();
	}

	if (!Swapchain.IsValid())
	{
		return {};
	}

	HAL::FNativeWindow NativeCheck{};
	if (!ActiveSurface.TryGetNative(NativeCheck))
	{
		const HAL::FWindowSurfaceState After = ActiveSurface.GetState();
		if (After.Revoking || After.Lost)
		{
			DetachSurfaceOnServer();
		}
		return {};
	}

	std::uint32_t  ImageIndex    = 0;
	const VkResult AcquireResult = Swapchain.Acquire(ImageAvailableSemaphores[Slot], ImageIndex);
	if (AcquireResult == VK_ERROR_SURFACE_LOST_KHR)
	{
		DetachSurfaceOnServer();
		return {};
	}
	if (AcquireResult == VK_ERROR_OUT_OF_DATE_KHR)
	{
		Context.WaitDeviceIdle();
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
		MAHO_LOG_ERROR("RHI", "AcquireSwapchainTexture vkAcquireNextImageKHR failed: {}",
			static_cast<int>(AcquireResult));
		return {};
	}
	if (AcquireResult == VK_SUBOPTIMAL_KHR)
	{
		bResizeRequested.store(true, std::memory_order_release);
	}

	const FRHITextureHandle Handle = Resources.RegisterExternalSwapchainTexture(
		Swapchain.GetImage(ImageIndex), Swapchain.GetImageView(ImageIndex),
		Swapchain.GetFormat(), Swapchain.GetExtent().width, Swapchain.GetExtent().height);
	if (!Handle.IsValid())
	{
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
	return Server.Invoke([this, Slot]() -> FRHITextureHandle
	{
		return AcquireSwapchainTextureOnServer(Slot);
	});
}

void FVulkanRHIModule::ReleaseSwapchainTexture(std::size_t Slot)
{
	if (!bInitialized.load(std::memory_order_acquire) || !Server.IsRunning())
	{
		return;
	}
	try
	{
		Server.Invoke([this, Slot]()
		{
			if (Slot >= AcquiredSwapchainSlots.size() || !AcquiredSwapchainSlots[Slot].bAcquired)
			{
				return;
			}
			// An acquired swapchain image whose semaphore was signalled by vkAcquireNextImageKHR
			// must be consumed/presented or the swapchain recreated so the image & semaphore do not leak.
			const std::uint32_t ImageIndex = AcquiredSwapchainSlots[Slot].ImageIndex;
			ClearAcquiredSwapchainOnServer(Slot);
			if (Swapchain.IsValid() && Slot < PresentCommandBuffers.size()
				&& PresentCommandBuffers[Slot] != VK_NULL_HANDLE)
			{
				RecordDirectSwapchainPresentBarrier(Slot, ImageIndex);
				const VkPipelineStageFlags WaitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
				VkSemaphore WaitSem   = ImageAvailableSemaphores[Slot];
				VkSemaphore SignalSem = Swapchain.GetRenderFinishedSemaphore(ImageIndex);
				VkSubmitInfo SubmitInfo{};
				SubmitInfo.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
				SubmitInfo.waitSemaphoreCount   = 1;
				SubmitInfo.pWaitSemaphores      = &WaitSem;
				SubmitInfo.pWaitDstStageMask    = &WaitStage;
				SubmitInfo.commandBufferCount   = 1;
				SubmitInfo.pCommandBuffers      = &PresentCommandBuffers[Slot];
				SubmitInfo.signalSemaphoreCount = 1;
				SubmitInfo.pSignalSemaphores    = &SignalSem;
				(void)vkResetFences(Context.GetDevice(), 1, &InFlightFences[Slot]);
				if (vkQueueSubmit(Context.GetGraphicsQueue(), 1, &SubmitInfo, InFlightFences[Slot]) == VK_SUCCESS)
				{
					AdvanceSubmittedEpoch(Slot);
					(void)Swapchain.Present(Context.GetGraphicsQueue(), ImageIndex);
				}
				else
				{
					(void)RecreateFenceSignalled(Slot);
				}
			}
		});
	}
	catch (...)
	{
	}
}

bool FVulkanRHIModule::SubmitFrameAndPresent(std::size_t Slot,
	std::span<const FRHICommandListHandle> CommandListsToSubmit, FRHITextureHandle PresentSrcTexture)
{
	if (!bInitialized.load(std::memory_order_acquire) || !IsAcceptingCalls())
	{
		return false;
	}

	return Server.Invoke([this, Slot, CommandListsToSubmit, PresentSrcTexture]() -> bool
	{
		return SubmitOnServer(Slot, CommandListsToSubmit, PresentSrcTexture);
	});
}

bool FVulkanRHIModule::SubmitWithoutPresent(std::size_t Slot,
	const std::vector<VkCommandBuffer>& CommandBuffers)
{
	if (Slot >= InFlightFences.size() || InFlightFences[Slot] == VK_NULL_HANDLE)
	{
		return false;
	}

	const VkDevice Device = Context.GetDevice();

	VkSubmitInfo SubmitInfo{};
	SubmitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	SubmitInfo.commandBufferCount = static_cast<std::uint32_t>(CommandBuffers.size());
	SubmitInfo.pCommandBuffers    = CommandBuffers.empty() ? nullptr : CommandBuffers.data();

	(void)vkResetFences(Device, 1, &InFlightFences[Slot]);
	const VkResult Result = vkQueueSubmit(Context.GetGraphicsQueue(), 1, &SubmitInfo,
		InFlightFences[Slot]);
	if (Result != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI", "off-screen vkQueueSubmit failed: {}", static_cast<int>(Result));
		(void)RecreateFenceSignalled(Slot);
		return false;
	}
	AdvanceSubmittedEpoch(Slot);
	return true;
}

void FVulkanRHIModule::RecordPresentBlit(std::size_t Slot, std::uint32_t ImageIndex,
	FRHITextureHandle PresentSrcTexture)
{
	if (Slot >= PresentCommandBuffers.size() || PresentCommandBuffers[Slot] == VK_NULL_HANDLE)
	{
		return;
	}

	const VkCommandBuffer CommandBuffer = PresentCommandBuffers[Slot];

	VkCommandBufferBeginInfo BeginInfo{};
	BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if (vkBeginCommandBuffer(CommandBuffer, &BeginInfo) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI", "present command buffer begin failed");
		return;
	}

	const VkImage                  SwapchainImage = Swapchain.GetImage(ImageIndex);
	const FVulkanDynamicFunctions* DynFns         = &Context.DynamicFunctions();
	FVulkanTexture                 PresentTexture;
	const bool                     bBlit = PresentSrcTexture.IsValid()
		&& Resources.GetTexture(PresentSrcTexture, PresentTexture)
		&& PresentTexture.Width > 0 && PresentTexture.Height > 0;

	if (bBlit)
	{
		RecordImageBarrier(CommandBuffer, SwapchainImage, VK_IMAGE_ASPECT_COLOR_BIT,
			ERHITextureState::Undefined, ERHITextureState::TransferDst, 0, VK_REMAINING_MIP_LEVELS,
			0, VK_REMAINING_ARRAY_LAYERS, false, DynFns);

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
	else
	{
		RecordImageBarrier(CommandBuffer, SwapchainImage, VK_IMAGE_ASPECT_COLOR_BIT,
			ERHITextureState::Undefined, ERHITextureState::Present, 0, VK_REMAINING_MIP_LEVELS,
			0, VK_REMAINING_ARRAY_LAYERS, false, DynFns);
	}

	if (vkEndCommandBuffer(CommandBuffer) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI", "present command buffer end failed");
	}
}

void FVulkanRHIModule::RecordDirectSwapchainPresentBarrier(std::size_t Slot, std::uint32_t ImageIndex)
{
	if (Slot >= PresentCommandBuffers.size() || PresentCommandBuffers[Slot] == VK_NULL_HANDLE)
	{
		return;
	}

	const VkCommandBuffer CommandBuffer = PresentCommandBuffers[Slot];
	VkCommandBufferBeginInfo BeginInfo{};
	BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if (vkBeginCommandBuffer(CommandBuffer, &BeginInfo) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI", "direct swapchain present command buffer begin failed");
		return;
	}

	const VkImage SwapchainImage = Swapchain.GetImage(ImageIndex);
	if (SwapchainImage != VK_NULL_HANDLE)
	{
		RecordImageBarrier(CommandBuffer, SwapchainImage, VK_IMAGE_ASPECT_COLOR_BIT,
			ERHITextureState::Undefined, ERHITextureState::Present, 0, VK_REMAINING_MIP_LEVELS,
			0, VK_REMAINING_ARRAY_LAYERS, false, &Context.DynamicFunctions());
	}

	if (vkEndCommandBuffer(CommandBuffer) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI", "direct swapchain present command buffer end failed");
	}
}

bool FVulkanRHIModule::SubmitOnServer(std::size_t Slot,
	std::span<const FRHICommandListHandle> CommandListHandles, FRHITextureHandle PresentSrcTexture)
{
	if (!Context.IsInitialized() || Slot >= InFlightFences.size())
	{
		return false;
	}

	std::vector<VkCommandBuffer> CommandBuffers;
	CommandBuffers.reserve(CommandListHandles.size() + 1);
	for (const FRHICommandListHandle Handle : CommandListHandles)
	{
		VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
		if (!CommandLists.Resolve(Handle, Slot, CommandBuffer))
		{
			MAHO_LOG_ERROR("RHI",
				"SubmitFrameAndPresent rejected a stale command list (index={} gen={}) slot={}",
				Handle.Index, Handle.Generation, Slot);
			return false;
		}
		CommandBuffers.push_back(CommandBuffer);
	}

	// Direct-swapchain presentation path: caller already acquired the backbuffer via
	// `AcquireSwapchainTexture(Slot)`, rendered directly to it, and transitioned it to `Present`.
	const bool bDirectSwapchain = (Slot < AcquiredSwapchainSlots.size())
		&& AcquiredSwapchainSlots[Slot].bAcquired;
	if (bDirectSwapchain)
	{
		const std::uint32_t DirectImageIndex = AcquiredSwapchainSlots[Slot].ImageIndex;
		ClearAcquiredSwapchainOnServer(Slot);

		if (!Swapchain.IsValid())
		{
			return SubmitWithoutPresent(Slot, CommandBuffers);
		}

		const VkDevice Device = Context.GetDevice();
		const VkQueue  Queue  = Context.GetGraphicsQueue();

		const VkPipelineStageFlags WaitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		VkSemaphore WaitSemaphore   = ImageAvailableSemaphores[Slot];
		VkSemaphore SignalSemaphore = Swapchain.GetRenderFinishedSemaphore(DirectImageIndex);

		VkSubmitInfo SubmitInfo{};
		SubmitInfo.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		SubmitInfo.waitSemaphoreCount   = 1;
		SubmitInfo.pWaitSemaphores      = &WaitSemaphore;
		SubmitInfo.pWaitDstStageMask    = &WaitStage;
		SubmitInfo.commandBufferCount   = static_cast<std::uint32_t>(CommandBuffers.size());
		SubmitInfo.pCommandBuffers      = CommandBuffers.empty() ? nullptr : CommandBuffers.data();
		SubmitInfo.signalSemaphoreCount = 1;
		SubmitInfo.pSignalSemaphores    = &SignalSemaphore;

		(void)vkResetFences(Device, 1, &InFlightFences[Slot]);
		const VkResult SubmitResult = vkQueueSubmit(Queue, 1, &SubmitInfo, InFlightFences[Slot]);
		if (SubmitResult != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI", "direct swapchain vkQueueSubmit failed: {}", static_cast<int>(SubmitResult));
			(void)RecreateFenceSignalled(Slot);
			return false;
		}
		AdvanceSubmittedEpoch(Slot);

		const VkResult PresentResult = Swapchain.Present(Queue, DirectImageIndex);
		if (PresentResult == VK_ERROR_SURFACE_LOST_KHR)
		{
			MAHO_LOG_WARN("RHI", "vkQueuePresentKHR reported VK_ERROR_SURFACE_LOST_KHR; detaching");
			DetachSurfaceOnServer();
		}
		else if (PresentResult == VK_ERROR_OUT_OF_DATE_KHR || PresentResult == VK_SUBOPTIMAL_KHR)
		{
			bResizeRequested.store(true, std::memory_order_release);
		}
		else if (PresentResult != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI", "vkQueuePresentKHR failed: {}", static_cast<int>(PresentResult));
		}
		return true;
	}

	const int VSync = ReadVSyncRequest();
	if (ActiveSurface)
	{
		(void)SyncPresentationSurfaceOnServer(VSync, true);
	}

	const bool bWantPresent = PresentSrcTexture.IsValid()
		&& !bHeadless.load(std::memory_order_acquire)
		&& static_cast<bool>(ActiveSurface)
		&& Context.GetSurface() != VK_NULL_HANDLE;

	if (!bWantPresent)
	{
		return SubmitWithoutPresent(Slot, CommandBuffers);
	}

	const HAL::FWindowSurfaceState SurfaceState = ActiveSurface.GetState();
	if (SurfaceState.Revoking || SurfaceState.Lost)
	{
		DetachSurfaceOnServer();
		return SubmitWithoutPresent(Slot, CommandBuffers);
	}
	if (!SurfaceState.CanPresent())
	{
		if (Swapchain.IsValid())
		{
			Context.WaitDeviceIdle();
			ClearAllAcquiredSwapchainsOnServer();
			InvalidateSwapchainFramebuffersOnServer();
			(void)Swapchain.Recreate(0, 0, VSync);
			PublishSwapchainState();
		}
		return SubmitWithoutPresent(Slot, CommandBuffers);
	}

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
		Context.WaitDeviceIdle();
		ClearAllAcquiredSwapchainsOnServer();
		InvalidateSwapchainFramebuffersOnServer();
		std::uint32_t RequestedWidth  = PendingWidth.exchange(0);
		std::uint32_t RequestedHeight = PendingHeight.exchange(0);
		if (RequestedWidth == 0 || RequestedHeight == 0)
		{
			RequestedWidth  = Window.Width;
			RequestedHeight = Window.Height;
		}
		const bool bRebuilt = Swapchain.Recreate(RequestedWidth, RequestedHeight, VSync);
		bResizeRequested.store(!bRebuilt, std::memory_order_release);
		PublishSwapchainState();
	}

	if (!Swapchain.IsValid())
	{
		return SubmitWithoutPresent(Slot, CommandBuffers);
	}

	// Re-verify native presentation permission immediately before WSI acquire.
	HAL::FNativeWindow NativeCheck{};
	if (!ActiveSurface.TryGetNative(NativeCheck))
	{
		const HAL::FWindowSurfaceState After = ActiveSurface.GetState();
		if (After.Revoking || After.Lost)
		{
			DetachSurfaceOnServer();
		}
		return SubmitWithoutPresent(Slot, CommandBuffers);
	}

	const VkDevice Device = Context.GetDevice();
	const VkQueue  Queue  = Context.GetGraphicsQueue();

	std::uint32_t  ImageIndex    = 0;
	const VkResult AcquireResult = Swapchain.Acquire(ImageAvailableSemaphores[Slot], ImageIndex);

	if (AcquireResult == VK_ERROR_SURFACE_LOST_KHR)
	{
		MAHO_LOG_WARN("RHI", "vkAcquireNextImageKHR reported VK_ERROR_SURFACE_LOST_KHR; detaching");
		DetachSurfaceOnServer();
		return SubmitWithoutPresent(Slot, CommandBuffers);
	}
	if (AcquireResult == VK_ERROR_OUT_OF_DATE_KHR)
	{
		Context.WaitDeviceIdle();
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
		return SubmitWithoutPresent(Slot, CommandBuffers);
	}
	if (AcquireResult != VK_SUCCESS && AcquireResult != VK_SUBOPTIMAL_KHR)
	{
		MAHO_LOG_ERROR("RHI", "vkAcquireNextImageKHR failed: {}", static_cast<int>(AcquireResult));
		return SubmitWithoutPresent(Slot, CommandBuffers);
	}
	if (AcquireResult == VK_SUBOPTIMAL_KHR)
	{
		bResizeRequested.store(true, std::memory_order_release);
	}

	RecordPresentBlit(Slot, ImageIndex, PresentSrcTexture);
	if (Slot < PresentCommandBuffers.size() && PresentCommandBuffers[Slot] != VK_NULL_HANDLE)
	{
		CommandBuffers.push_back(PresentCommandBuffers[Slot]);
	}

	const VkPipelineStageFlags WaitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
		| VK_PIPELINE_STAGE_TRANSFER_BIT;

	VkSemaphore WaitSemaphore   = ImageAvailableSemaphores[Slot];
	VkSemaphore SignalSemaphore = Swapchain.GetRenderFinishedSemaphore(ImageIndex);

	VkSubmitInfo SubmitInfo{};
	SubmitInfo.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	SubmitInfo.waitSemaphoreCount   = 1;
	SubmitInfo.pWaitSemaphores      = &WaitSemaphore;
	SubmitInfo.pWaitDstStageMask    = &WaitStage;
	SubmitInfo.commandBufferCount   = static_cast<std::uint32_t>(CommandBuffers.size());
	SubmitInfo.pCommandBuffers      = CommandBuffers.data();
	SubmitInfo.signalSemaphoreCount = 1;
	SubmitInfo.pSignalSemaphores    = &SignalSemaphore;

	(void)vkResetFences(Device, 1, &InFlightFences[Slot]);
	const VkResult SubmitResult = vkQueueSubmit(Queue, 1, &SubmitInfo, InFlightFences[Slot]);
	if (SubmitResult != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI", "vkQueueSubmit failed: {}", static_cast<int>(SubmitResult));
		(void)RecreateFenceSignalled(Slot);
		return false;
	}

	AdvanceSubmittedEpoch(Slot);

	const VkResult PresentResult = Swapchain.Present(Queue, ImageIndex);
	if (PresentResult == VK_ERROR_SURFACE_LOST_KHR)
	{
		MAHO_LOG_WARN("RHI", "vkQueuePresentKHR reported VK_ERROR_SURFACE_LOST_KHR; detaching");
		DetachSurfaceOnServer();
	}
	else if (PresentResult == VK_ERROR_OUT_OF_DATE_KHR || PresentResult == VK_SUBOPTIMAL_KHR)
	{
		bResizeRequested.store(true, std::memory_order_release);
	}
	else if (PresentResult != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI", "vkQueuePresentKHR failed: {}", static_cast<int>(PresentResult));
	}
	return true;
}

bool FVulkanRHIModule::SubmitGraphBatchesOnServer(std::size_t Slot,
	std::span<const FRHISubmitBatch> Batches, FRHITextureHandle PresentSrcTexture)
{
	if (!Context.IsInitialized() || Slot >= InFlightFences.size())
	{
		return false;
	}

	// Fast path: empty or single graphics-only batch delegates directly to `SubmitOnServer`.
	if (Batches.empty())
	{
		return SubmitOnServer(Slot, {}, PresentSrcTexture);
	}
	bool bHasAsyncBatch = false;
	for (const FRHISubmitBatch& Batch : Batches)
	{
		if (Batch.Queue == ERHIQueueType::AsyncCompute)
		{
			bHasAsyncBatch = true;
			break;
		}
	}
	if (!bHasAsyncBatch)
	{
		std::vector<FRHICommandListHandle> Flat;
		for (const FRHISubmitBatch& Batch : Batches)
		{
			Flat.insert(Flat.end(), Batch.CommandLists.begin(), Batch.CommandLists.end());
		}
		return SubmitOnServer(Slot, Flat, PresentSrcTexture);
	}

	const VkDevice Device = Context.GetDevice();
	if (GraphTimelineSemaphore == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI", "SubmitGraphBatches requires timelineSemaphore support");
		return false;
	}

	// Resolve every batch's command buffers up front so a stale handle aborts before any queue submit.
	std::vector<std::vector<VkCommandBuffer>> ResolvedCmds(Batches.size());
	std::uint32_t LastGraphicsBatchIndex = UINT32_MAX;
	for (std::size_t Index = 0; Index < Batches.size(); ++Index)
	{
		const FRHISubmitBatch& Batch = Batches[Index];
		ResolvedCmds[Index].reserve(Batch.CommandLists.size());
		for (const FRHICommandListHandle Handle : Batch.CommandLists)
		{
			VkCommandBuffer Cmd = VK_NULL_HANDLE;
			const bool bOk = (Batch.Queue == ERHIQueueType::AsyncCompute)
				? CommandLists.ResolveAsync(Handle, Cmd)
				: CommandLists.Resolve(Handle, Slot, Cmd);
			if (!bOk || Cmd == VK_NULL_HANDLE)
			{
				MAHO_LOG_ERROR("RHI", "SubmitGraphBatches rejected stale command list {}/{} in batch {}",
					Handle.Index, Handle.Generation, Index);
				return false;
			}
			ResolvedCmds[Index].push_back(Cmd);
		}
		if (Batch.Queue == ERHIQueueType::Graphics)
		{
			LastGraphicsBatchIndex = static_cast<std::uint32_t>(Index);
		}
	}

	// Assign monotonic timeline signal values to each batch.
	std::vector<std::uint64_t> BatchSignalValues(Batches.size(), 0);
	std::uint64_t              MaxAsyncSignal = 0;
	for (std::size_t Index = 0; Index < Batches.size(); ++Index)
	{
		BatchSignalValues[Index] = ++GraphTimelineCounter;
		if (Batches[Index].Queue == ERHIQueueType::AsyncCompute)
		{
			MaxAsyncSignal = BatchSignalValues[Index];
		}
	}

	const auto SubmitOneBatch2 = [&](VkQueue Queue, std::span<const VkCommandBuffer> Cmds,
		std::span<const VkSemaphoreSubmitInfo> Waits, std::span<const VkSemaphoreSubmitInfo> Signals,
		VkFence Fence) -> bool
	{
		const FVulkanDynamicFunctions& DynFns = Context.DynamicFunctions();
		if (DynFns.bUseSync2 && DynFns.QueueSubmit2 != nullptr)
		{
			std::vector<VkCommandBufferSubmitInfo> CmdInfos;
			CmdInfos.reserve(Cmds.size());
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
			if (Res != VK_SUCCESS)
			{
				MAHO_LOG_ERROR("RHI", "vkQueueSubmit2 failed: {}", static_cast<int>(Res));
				return false;
			}
			return true;
		}

		// Legacy Vulkan 1.1/1.2 vkQueueSubmit + VkTimelineSemaphoreSubmitInfo fallback.
		std::vector<VkSemaphore>          WaitSems;
		std::vector<VkPipelineStageFlags> WaitStages;
		std::vector<std::uint64_t>        WaitValues;
		WaitSems.reserve(Waits.size());
		WaitStages.reserve(Waits.size());
		WaitValues.reserve(Waits.size());
		for (const VkSemaphoreSubmitInfo& W : Waits)
		{
			WaitSems.push_back(W.semaphore);
			WaitStages.push_back(ToLegacyPipelineStages(W.stageMask));
			WaitValues.push_back(W.value);
		}

		std::vector<VkSemaphore>   SignalSems;
		std::vector<std::uint64_t> SignalValues;
		SignalSems.reserve(Signals.size());
		SignalValues.reserve(Signals.size());
		for (const VkSemaphoreSubmitInfo& S : Signals)
		{
			SignalSems.push_back(S.semaphore);
			SignalValues.push_back(S.value);
		}

		VkTimelineSemaphoreSubmitInfo TimelineInfo{};
		TimelineInfo.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
		TimelineInfo.waitSemaphoreValueCount   = static_cast<std::uint32_t>(WaitValues.size());
		TimelineInfo.pWaitSemaphoreValues      = WaitValues.empty() ? nullptr : WaitValues.data();
		TimelineInfo.signalSemaphoreValueCount = static_cast<std::uint32_t>(SignalValues.size());
		TimelineInfo.pSignalSemaphoreValues    = SignalValues.empty() ? nullptr : SignalValues.data();

		VkSubmitInfo LegacySubmit{};
		LegacySubmit.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		LegacySubmit.pNext                = &TimelineInfo;
		LegacySubmit.waitSemaphoreCount   = static_cast<std::uint32_t>(WaitSems.size());
		LegacySubmit.pWaitSemaphores      = WaitSems.empty() ? nullptr : WaitSems.data();
		LegacySubmit.pWaitDstStageMask    = WaitStages.empty() ? nullptr : WaitStages.data();
		LegacySubmit.commandBufferCount   = static_cast<std::uint32_t>(Cmds.size());
		LegacySubmit.pCommandBuffers      = Cmds.empty() ? nullptr : Cmds.data();
		LegacySubmit.signalSemaphoreCount = static_cast<std::uint32_t>(SignalSems.size());
		LegacySubmit.pSignalSemaphores    = SignalSems.empty() ? nullptr : SignalSems.data();

		const VkResult Res = vkQueueSubmit(Queue, 1, &LegacySubmit, Fence);
		if (Res != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI", "legacy timeline vkQueueSubmit failed: {}", static_cast<int>(Res));
			return false;
		}
		return true;
	};

	const auto CollectTimelineWaits = [&](std::size_t BatchIndex,
		std::vector<VkSemaphoreSubmitInfo>& OutWaits)
	{
		const FRHISubmitBatch& Batch = Batches[BatchIndex];
		for (std::uint32_t W = 0; W < Batch.WaitBatchCount && W < Batch.WaitBatchIndices.size(); ++W)
		{
			const std::uint32_t Dep = Batch.WaitBatchIndices[W];
			if (Dep < BatchIndex && BatchSignalValues[Dep] > 0)
			{
				VkSemaphoreSubmitInfo Wait{};
				Wait.sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
				Wait.semaphore = GraphTimelineSemaphore;
				Wait.value     = BatchSignalValues[Dep];
				Wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
				OutWaits.push_back(Wait);
			}
		}
	};

	// Determine whether we are presenting on this submit (either direct swapchain or blit).
	const bool bDirectSwapchain = (Slot < AcquiredSwapchainSlots.size())
		&& AcquiredSwapchainSlots[Slot].bAcquired;
	std::uint32_t PresentImageIndex = 0;
	bool          bDoPresent        = false;
	if (bDirectSwapchain)
	{
		PresentImageIndex = AcquiredSwapchainSlots[Slot].ImageIndex;
		ClearAcquiredSwapchainOnServer(Slot);
		bDoPresent = Swapchain.IsValid();
	}
	else
	{
		const int VSync = ReadVSyncRequest();
		if (ActiveSurface)
		{
			(void)SyncPresentationSurfaceOnServer(VSync, true);
		}
		bDoPresent = PresentSrcTexture.IsValid()
			&& !bHeadless.load(std::memory_order_acquire)
			&& static_cast<bool>(ActiveSurface)
			&& Context.GetSurface() != VK_NULL_HANDLE;

		if (bDoPresent)
		{
			const HAL::FWindowSurfaceState SurfaceState = ActiveSurface.GetState();
			if (SurfaceState.Revoking || SurfaceState.Lost)
			{
				DetachSurfaceOnServer();
				bDoPresent = false;
			}
			else if (!SurfaceState.CanPresent() || !Swapchain.IsValid())
			{
				bDoPresent = false;
			}
			else
			{
				const VkResult AcquireRes = Swapchain.Acquire(ImageAvailableSemaphores[Slot], PresentImageIndex);
				if (AcquireRes != VK_SUCCESS && AcquireRes != VK_SUBOPTIMAL_KHR)
				{
					bDoPresent = false;
				}
			}
		}
	}

	// Submit all batches; the final Graphics batch (or a synthetic tail submit if all batches were
	// AsyncCompute) carries the slot fence and optional present blit.
	bool bSlotFenceSubmitted = false;
	for (std::size_t Index = 0; Index < Batches.size(); ++Index)
	{
		const FRHISubmitBatch& Batch       = Batches[Index];
		const bool             bIsLastGfx  = (Index == LastGraphicsBatchIndex);
		const VkQueue          TargetQueue = (Batch.Queue == ERHIQueueType::AsyncCompute)
			? Context.GetComputeQueue()
			: Context.GetGraphicsQueue();

		std::vector<VkSemaphoreSubmitInfo> Waits;
		CollectTimelineWaits(Index, Waits);

		std::vector<VkSemaphoreSubmitInfo> Signals;
		VkSemaphoreSubmitInfo TimelineSig{};
		TimelineSig.sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
		TimelineSig.semaphore = GraphTimelineSemaphore;
		TimelineSig.value     = BatchSignalValues[Index];
		TimelineSig.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
		Signals.push_back(TimelineSig);

		std::vector<VkCommandBuffer> Cmds = ResolvedCmds[Index];
		VkFence                      Fence = VK_NULL_HANDLE;

		if (bIsLastGfx)
		{
			if (bDoPresent)
			{
				if (!bDirectSwapchain)
				{
					RecordPresentBlit(Slot, PresentImageIndex, PresentSrcTexture);
					if (Slot < PresentCommandBuffers.size() && PresentCommandBuffers[Slot] != VK_NULL_HANDLE)
					{
						Cmds.push_back(PresentCommandBuffers[Slot]);
					}
				}
				VkSemaphoreSubmitInfo ImgWait{};
				ImgWait.sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
				ImgWait.semaphore = ImageAvailableSemaphores[Slot];
				ImgWait.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT
					| VK_PIPELINE_STAGE_2_TRANSFER_BIT;
				Waits.push_back(ImgWait);

				VkSemaphoreSubmitInfo PresentSig{};
				PresentSig.sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
				PresentSig.semaphore = Swapchain.GetRenderFinishedSemaphore(PresentImageIndex);
				PresentSig.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
				Signals.push_back(PresentSig);
			}
			(void)vkResetFences(Device, 1, &InFlightFences[Slot]);
			Fence               = InFlightFences[Slot];
			bSlotFenceSubmitted = true;
		}

		if (!SubmitOneBatch2(TargetQueue, Cmds, Waits, Signals, Fence))
		{
			if (bSlotFenceSubmitted)
			{
				(void)RecreateFenceSignalled(Slot);
			}
			return false;
		}
		if (Batch.Queue == ERHIQueueType::AsyncCompute)
		{
			// Only mark the standalone async pool dirty if any handle in this batch came from it
			// (sentinel 0xFF). Per-slot worker async handles (0x80..0x8F) are reset in BeginFrameSlot.
			for (const FRHICommandListHandle Handle : Batch.CommandLists)
			{
				if (((Handle.Index >> 24) & 0xFFu) == 0xFFu)
				{
					bAsyncPoolDirty = true;
					break;
				}
			}
		}
	}

	if (!bSlotFenceSubmitted)
	{
		// All batches ran on AsyncCompute; submit a zero-cmd Graphics fence signal waiting on the
		// latest async timeline value so `BeginFrameSlot` and `IsSlotComplete` observe completion cleanly.
		std::vector<VkSemaphoreSubmitInfo> Waits;
		if (MaxAsyncSignal > 0)
		{
			VkSemaphoreSubmitInfo Wait{};
			Wait.sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
			Wait.semaphore = GraphTimelineSemaphore;
			Wait.value     = MaxAsyncSignal;
			Wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
			Waits.push_back(Wait);
		}
		std::vector<VkSemaphoreSubmitInfo> Signals;
		std::vector<VkCommandBuffer>       TailCmds;
		if (bDoPresent)
		{
			if (!bDirectSwapchain)
			{
				RecordPresentBlit(Slot, PresentImageIndex, PresentSrcTexture);
			}
			else
			{
				RecordDirectSwapchainPresentBarrier(Slot, PresentImageIndex);
			}
			if (Slot < PresentCommandBuffers.size() && PresentCommandBuffers[Slot] != VK_NULL_HANDLE)
			{
				TailCmds.push_back(PresentCommandBuffers[Slot]);
			}
			VkSemaphoreSubmitInfo ImgWait{};
			ImgWait.sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
			ImgWait.semaphore = ImageAvailableSemaphores[Slot];
			ImgWait.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT
				| VK_PIPELINE_STAGE_2_TRANSFER_BIT;
			Waits.push_back(ImgWait);

			VkSemaphoreSubmitInfo PresentSig{};
			PresentSig.sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
			PresentSig.semaphore = Swapchain.GetRenderFinishedSemaphore(PresentImageIndex);
			PresentSig.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
			Signals.push_back(PresentSig);
		}
		(void)vkResetFences(Device, 1, &InFlightFences[Slot]);
		if (!SubmitOneBatch2(Context.GetGraphicsQueue(), TailCmds, Waits, Signals, InFlightFences[Slot]))
		{
			(void)RecreateFenceSignalled(Slot);
			return false;
		}
	}

	if (Slot < KMaxFramesInFlight)
	{
		SlotAsyncTimelineValue[Slot] = MaxAsyncSignal;
	}
	AdvanceSubmittedEpoch(Slot);

	if (bDoPresent)
	{
		const VkResult PresentResult = Swapchain.Present(Context.GetGraphicsQueue(), PresentImageIndex);
		if (PresentResult == VK_ERROR_SURFACE_LOST_KHR)
		{
			DetachSurfaceOnServer();
		}
		else if (PresentResult == VK_ERROR_OUT_OF_DATE_KHR || PresentResult == VK_SUBOPTIMAL_KHR)
		{
			bResizeRequested.store(true, std::memory_order_release);
		}
	}
	return true;
}

// ── Published read-only state ──────────────────────────────────────────────────────────────

void FVulkanRHIModule::PublishSwapchainState()
{
	if (bHeadless.load(std::memory_order_acquire) || !Swapchain.IsValid())
	{
		CachedSwapchainFormat.store(static_cast<int>(ERHIFormat::Unknown), std::memory_order_release);
		CachedSwapchainWidth.store(0, std::memory_order_release);
		CachedSwapchainHeight.store(0, std::memory_order_release);
		CachedSwapchainTransform.store(static_cast<int>(ERHISurfaceTransform::Identity),
			std::memory_order_release);
		return;
	}

	CachedSwapchainFormat.store(static_cast<int>(FromVkFormat(Swapchain.GetFormat())),
		std::memory_order_release);
	CachedSwapchainWidth.store(Swapchain.GetExtent().width, std::memory_order_release);
	CachedSwapchainHeight.store(Swapchain.GetExtent().height, std::memory_order_release);
	CachedSwapchainTransform.store(static_cast<int>(Swapchain.GetPreTransform()),
		std::memory_order_release);
}

ERHIFormat FVulkanRHIModule::GetSwapchainFormat() const noexcept
{
	return static_cast<ERHIFormat>(CachedSwapchainFormat.load(std::memory_order_acquire));
}

FRHIExtent2D FVulkanRHIModule::GetSwapchainExtent() const noexcept
{
	return FRHIExtent2D{
		CachedSwapchainWidth.load(std::memory_order_acquire),
		CachedSwapchainHeight.load(std::memory_order_acquire),
	};
}

ERHISurfaceTransform FVulkanRHIModule::GetSwapchainTransform() const noexcept
{
	return static_cast<ERHISurfaceTransform>(CachedSwapchainTransform.load(std::memory_order_acquire));
}

FRHINativeVulkanHandles FVulkanRHIModule::GetNativeVulkanHandles() const noexcept
{
	FRHINativeVulkanHandles Handles{};
	Handles.Instance                 = static_cast<void*>(Context.GetInstance());
	Handles.PhysicalDevice           = static_cast<void*>(Context.GetPhysicalDevice());
	Handles.Device                   = static_cast<void*>(Context.GetDevice());
	Handles.GraphicsQueue            = static_cast<void*>(Context.GetGraphicsQueue());
	Handles.GraphicsQueueFamilyIndex = Context.GetGraphicsFamily();
	Handles.ApiVersion               = Context.GetApiVersion();
	return Handles;
}

} // namespace

} // namespace Maho::RHI

// Window is NOT a required dependency of RHI so pure off-screen / headless hosts can omit Window.
// Windowed apps that install both plugins still shut down consumers cleanly before Window stops,
// and RHI releases its FWindowSurface lease asynchronously on Revoking / RequestStop.
static constexpr const char* KRHIDependencies[] = { "Config", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::RHI::FVulkanRHIModule, "RHI", KRHIDependencies)
