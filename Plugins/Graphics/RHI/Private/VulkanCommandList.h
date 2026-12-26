// Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Lock-free parallel command recording: one `VkCommandPool` + transient `VkDescriptorPool` per
///        `(Slot, ParallelWorkerSlot)` bucket, and the `IRHICommandList` that records into it.
/// @note PRIVATE to `RHI.dll`. A bucket is touched by exactly one worker thread at a time, so the whole
///       recording hot path takes no lock at all; the only synchronization is the per-slot GPU fence
///       that `BeginFrameSlot` waits on before resetting the pools.
/// @note `BeginRendering` / `EndRendering` automatically use Vulkan 1.3 Core or KHR Dynamic Rendering
///       when available, and transparently fall back to cached `VkRenderPass` + `VkFramebuffer` objects
///       on Vulkan 1.1 mobile devices (or when `r.RHI.ForceRenderPassFallback=1`).
#pragma once

#include "VulkanResources.h"
#include "VulkanTypes.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace Maho::RHI
{

class FVulkanContext;

/// @brief Per `(slot, worker)` recording bucket. `DescriptorPool` grows by retiring a full pool and
///        opening a new one; every pool is reset (or destroyed) once per slot cycle.
struct FWorkerCommandBucket
{
	VkCommandPool                 CommandPool      = VK_NULL_HANDLE;
	VkDescriptorPool              DescriptorPool   = VK_NULL_HANDLE;
	std::vector<VkDescriptorPool> RetiredPools;
	std::size_t                   NextFreeIndex    = 0;
	/// @brief The TIMESTAMP query pool of this bucket's ring slot (shared by the slot's workers).
	///
	/// It lives here rather than in the command list because the list is reused across ring cycles: the
	/// pool is a property of the SLOT, the list only records into it.
	VkQueryPool                   TimestampQueryPool = VK_NULL_HANDLE;
	/// @brief The slot's "highest query index written this round + 1" counter (shared by the slot).
	///
	/// `vkGetQueryPoolResults` may only be called on queries that were RESET (validation
	/// `VUID-vkGetQueryPoolResults-None-09401`), so the readback is narrowed to exactly the range the
	/// previous round actually wrote instead of blindly sweeping the whole pool on the very first frame.
	std::atomic<std::uint32_t>*   TimestampHighWater = nullptr;
	/// @brief Lists recorded from this bucket; owned here so a pool and its lists die together.
	std::vector<std::unique_ptr<class FVulkanCommandList>> Lists;
};

// Capture the lifetime token in the same lookup that produces the native object.
// The common working set stays inline. A list reuses any spill capacity.
struct FRecordedResources
{
	explicit FRecordedResources(FVulkanResourceManager& In) noexcept : Owner(In) {}

	FVulkanResourceManager& Owner;
	mutable std::array<FResourcePin, 16> Inline{};
	mutable std::size_t Count = 0;
	mutable std::vector<FResourcePin> Spill;

	bool Retain(const FResourcePin& Pin) const noexcept
	{
		for (auto I = Count; I != 0; --I)
		{
			if (Inline[I - 1] == Pin) { return true; }
		}
		if (Count != Inline.size()) { Inline[Count++] = Pin; return true; }
		if (!Spill.empty() && Spill.back() == Pin) { return true; }
		try { Spill.push_back(Pin); }
		catch (...) { return false; }
		return true;
	}

	void Release() noexcept
	{
		while (Count) { Inline[--Count].reset(); }
		Spill.clear();
	}

	bool GetBuffer(FRHIBufferHandle H, FVulkanBuffer& Out) const
	{
		return Owner.GetBuffer(H, Out) && Retain(Out.Lifetime);
	}
	bool GetTexture(FRHITextureHandle H, FVulkanTexture& Out) const
	{
		return Owner.GetTexture(H, Out) && Retain(Out.Lifetime);
	}
	bool GetPipeline(FRHIPipelineHandle H, FVulkanPipeline& Out) const
	{
		return Owner.GetPipeline(H, Out) && Retain(Out.Lifetime);
	}
	bool GetComputePipeline(FRHIComputePipelineHandle H, FVulkanPipeline& Out) const
	{
		return Owner.GetComputePipeline(H, Out) && Retain(Out.Lifetime);
	}
};

class FVulkanCommandList final : public IRHICommandList
{
public:
	FVulkanCommandList(FVulkanContext& InContext, FVulkanResourceManager& InResources,
		FWorkerCommandBucket& InBucket,
		VkCommandBuffer InCommandBuffer, FRHICommandListHandle InHandle,
		bool bInComputeOnlyQueue = false, std::atomic<bool>* InFailedStandalone = nullptr);
	~FVulkanCommandList() override = default;

	FVulkanCommandList(const FVulkanCommandList&)            = delete;
	FVulkanCommandList& operator=(const FVulkanCommandList&) = delete;

	[[nodiscard]] FRHICommandListHandle GetHandle() const noexcept override { return Handle; }
	[[nodiscard]] ERHIRecordingError GetRecordingError() const noexcept override { return RecordingError; }
	[[nodiscard]] bool IsExecutable() const noexcept override
	{
		return bEnded && !bConsumed && RecordingError == ERHIRecordingError::None;
	}

	/// @brief Re-stamps the handle with the CURRENT slot generation.
	/// @note A list object is reused every ring cycle (its `VkCommandBuffer` is reset, not recreated), so
	///       the generation it was born with is stale from the second cycle on. Re-stamping here is what
	///       makes `FRHICommandListHandle` genuinely generation-checked instead of accidentally frozen.
	void RefreshGeneration(std::uint32_t Generation) noexcept
	{
		Handle.Generation = Generation;
		bConsumed = false;
		RecordingError = ERHIRecordingError::None;
		bEnded = bRecording = bRendering = bHasBoundPipeline = bIndexBound = false;
	}

	void Begin() override;
	void End() override;

	void TransitionTexture(FRHITextureHandle Texture, ERHITextureState OldState,
		ERHITextureState NewState) override;

	void BeginRendering(const FRHIRenderingInfo& Info) override;
	void EndRendering() override;

	void SetViewport(float X, float Y, float Width, float Height,
		float MinDepth = 0.0f, float MaxDepth = 1.0f) override;
	void SetScissor(std::int32_t X, std::int32_t Y, std::uint32_t Width,
		std::uint32_t Height) override;
	void SetStencilReference(std::uint32_t Reference) override;

	void BindPipeline(FRHIPipelineHandle Pipeline) override;
	void BindVertexBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer,
		std::uint64_t Offset = 0) override;
	void BindIndexBuffer(FRHIBufferHandle Buffer, std::uint64_t Offset = 0,
		bool bIndex32 = true) override;
	void BindUniformBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer, std::uint64_t Offset = 0,
		std::uint64_t Range = 0) override;
	void BindSampledTexture(std::uint32_t Binding, FRHITextureHandle Texture,
		ERHISamplerType Sampler = ERHISamplerType::LinearRepeat) override;

	void PushConstants(FRHIPipelineHandle Pipeline, std::uint32_t Offset, std::uint32_t SizeBytes,
		const void* Data) override;

	void Draw(std::uint32_t VertexCount, std::uint32_t InstanceCount = 1,
		std::uint32_t FirstVertex = 0, std::uint32_t FirstInstance = 0) override;
	void DrawIndexed(std::uint32_t IndexCount, std::uint32_t InstanceCount = 1,
		std::uint32_t FirstIndex = 0, std::int32_t VertexOffset = 0,
		std::uint32_t FirstInstance = 0) override;
	void DrawIndexedIndirect(FRHIBufferHandle ArgBuffer, std::uint64_t Offset,
		std::uint32_t DrawCount, std::uint32_t Stride = sizeof(FRHIDrawIndexedIndirectCommand)) override;
	void DrawIndexedIndirectCount(FRHIBufferHandle ArgBuffer, std::uint64_t Offset,
		FRHIBufferHandle CountBuffer, std::uint64_t CountOffset, std::uint32_t MaxDrawCount,
		std::uint32_t Stride = sizeof(FRHIDrawIndexedIndirectCommand)) override;

	// ── Compute / explicit barriers / timestamps (B4) ──────────────────────────────────────

	void BindComputePipeline(FRHIComputePipelineHandle Pipeline) override;
	void BindStorageBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer, std::uint64_t Offset = 0,
		std::uint64_t Range = 0) override;
	void BindStorageTexture(std::uint32_t Binding, FRHITextureHandle Texture) override;
	void BindStorageTextureMip(std::uint32_t Binding, FRHITextureHandle Texture,
		std::uint32_t MipLevel) override;
	void PushComputeConstants(FRHIComputePipelineHandle Pipeline, std::uint32_t Offset,
		std::uint32_t SizeBytes, const void* Data) override;
	void Dispatch(std::uint32_t GroupCountX, std::uint32_t GroupCountY = 1,
		std::uint32_t GroupCountZ = 1) override;
	void DispatchIndirect(FRHIBufferHandle ArgBuffer, std::uint64_t Offset = 0) override;

	void MemoryAliasingBarrier() override;
	void BufferBarrier(FRHIBufferHandle Buffer, ERHIBufferState OldState,
		ERHIBufferState NewState) override;
	void CopyBuffer(FRHIBufferHandle Src, FRHIBufferHandle Dst, std::uint64_t SizeBytes,
		std::uint64_t SrcOffset = 0, std::uint64_t DstOffset = 0) override;
	void FillBuffer(FRHIBufferHandle Dst, std::uint64_t Offset, std::uint64_t SizeBytes,
		std::uint32_t Data) override;

	void GenerateMipmaps(FRHITextureHandle Texture,
		ERHITextureState CurrentState = ERHITextureState::TransferDst,
		ERHITextureState FinalState   = ERHITextureState::ShaderRead) override;
	void BlitTexture(FRHITextureHandle Src, FRHITextureHandle Dst, bool bLinearFilter = true) override;

	/// @brief Frame-recorded `vkCmdCopyBufferToImage` (async partial texture upload, zero WaitIdle).
	///
	/// The destination must already be in `TRANSFER_DST_OPTIMAL` (the caller owns the barrier pair) and
	/// the call must be outside a render pass. `Region.Extent == {0,0,0}` resolves to the whole mip of
	/// `Region.MipLevel`. Nothing here submits, waits or touches the RHI's blocking-upload counter.
	void CopyBufferToTexture(FRHIBufferHandle Src, FRHITextureHandle Dst,
		const FRHITextureCopyRegion& Region = {}, std::uint64_t SrcBufferOffset = 0) override;

	/// @brief Frame-recorded `vkCmdCopyImageToBuffer` (async texture readback, zero WaitIdle, zero stall).
	///
	/// The mirror of `CopyBufferToTexture`: the source must already be in `TRANSFER_SRC_OPTIMAL` (the caller
	/// owns the barrier pair), the call must be outside a render pass and `Region.Extent == {0,0,0}` resolves
	/// to the whole mip of `Region.MipLevel`. Nothing here submits, waits or touches the RHI's blocking
	/// readback counter, which is exactly what the async capture paths assert.
	void CopyTextureToBuffer(FRHITextureHandle Src, FRHIBufferHandle Dst,
		const FRHITextureCopyRegion& Region = {}, std::uint64_t DstBufferOffset = 0) override;

	void ResetTimestampQueries(std::uint32_t First, std::uint32_t Count) override;
	void WriteTimestamp(std::uint32_t QueryIndex, bool bBottomOfPipe) override;

private:
	void Fail(ERHIRecordingError Error = ERHIRecordingError::InvalidArgument) noexcept
	{
		if (RecordingError == ERHIRecordingError::None) RecordingError = Error;
	}
	[[nodiscard]] bool CanRecord() noexcept
	{
		if (!bRecording) Fail(ERHIRecordingError::InvalidState);
		return RecordingError == ERHIRecordingError::None;
	}
	[[nodiscard]] bool PrepareDrawOrDispatch(VkPipelineBindPoint Point, bool bIndexed = false);

	struct FPendingUniform
	{
		FVulkanBuffer Buffer{};
		std::uint64_t Offset = 0;
		std::uint64_t Range  = 0;
		bool          bBound = false;
	};

	/// @brief One deferred combined-image-sampler binding of Set 0.
	struct FPendingSampledTexture
	{
		FVulkanTexture Texture{};
		VkSampler      Sampler = VK_NULL_HANDLE;
		bool           bBound  = false;
	};

	/// @brief One deferred STORAGE_BUFFER binding of Set 0 (slots 0..7 -> bindings 12..19).
	struct FPendingStorageBuffer
	{
		FVulkanBuffer Buffer{};
		std::uint64_t Offset = 0;
		std::uint64_t Range  = 0;
		bool          bBound = false;
	};

	/// @brief One deferred STORAGE_IMAGE binding of Set 0 (slots 0..3 -> bindings 20..23).
	struct FPendingStorageImage
	{
		FVulkanTexture Texture{};
		/// @brief Which mip level's single-level view this binding points at (`0` for the plain call).
		std::uint32_t  MipLevel = 0;
		bool           bBound   = false;
	};

	[[nodiscard]] bool ResolveTexture(FRHITextureHandle Texture, FVulkanTexture& Out) const;
	/// @brief Writes every bound uniform + sampled texture + SSBO + storage image into one transient
	///        Set 0 and binds it on the CURRENT bind point (graphics or compute).
	void               FlushPendingDescriptors();
	void               ResetPendingBindings() noexcept;
	[[nodiscard]] bool EnsureDescriptorPool();

	FVulkanContext&         Context;
	FRecordedResources      Resources;
	FWorkerCommandBucket&   Bucket;

	VkCommandBuffer       CommandBuffer     = VK_NULL_HANDLE;
	FRHICommandListHandle Handle{};
	ERHIRecordingError    RecordingError    = ERHIRecordingError::None;
	friend class FCommandListSubmission;
	friend class FVulkanCommandListManager;
	void ReleaseReferences() noexcept
	{
		Resources.Release();
		ResetPendingBindings();
		BoundPipeline = {};
	}
	// A failed End requests automatic recycling. A valid unsubmitted list
	// remains available until explicitly discarded or accepted by the queue.
	void FinalizeFailure() noexcept
	{
		if (FailedStandalone && !bConsumed)
		{
			ReleaseReferences();
			bFailedStandalone.store(true, std::memory_order_release);
			FailedStandalone->store(true, std::memory_order_release);
		}
	}
	std::atomic<bool>* const FailedStandalone;
	std::atomic<bool> bFailedStandalone{false};
	FVulkanCommandList*    NextReserved      = nullptr;
	bool                  bConsumed         = false;
	bool                  bEnded            = false;
	bool                  bIndexBound       = false;
	bool                  bRecording        = false;
	bool                  bRendering        = false;
	bool                  bComputeOnlyQueue = false;

	FVulkanPipeline BoundPipeline{};
	bool            bHasBoundPipeline = false;
	/// @brief The bind point `BoundPipeline` was bound with (`GRAPHICS` until a dispatch binds one).
	VkPipelineBindPoint BoundBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;

	std::array<FPendingUniform, KMaxUniformBindings>               PendingUniforms{};
	std::array<FPendingSampledTexture, KMaxSampledTextureBindings> PendingSampledTextures{};
	std::array<FPendingStorageBuffer, KMaxStorageBufferBindings>   PendingStorageBuffers{};
	std::array<FPendingStorageImage, KMaxStorageImageBindings>     PendingStorageImages{};
	bool                                                          bDescriptorsDirty = false;
};

/// Server-thread preflight for one submission, shared by all its queue batches.
/// The lists themselves hold the temporary links. No per-submit allocation or quadratic scan.
/// Preflight failures (including allocation exceptions) undo every reservation.
class FCommandListSubmission final
{
public:
	FCommandListSubmission() = default;
	FCommandListSubmission(const FCommandListSubmission&) = delete;
	FCommandListSubmission& operator=(const FCommandListSubmission&) = delete;
	~FCommandListSubmission() noexcept;

	[[nodiscard]] VkCommandBuffer Reserve(FVulkanCommandList& List) noexcept;
	void Commit() noexcept { bCommitted = true; }

private:
	FVulkanCommandList* Head = nullptr;
	bool bCommitted = false;
};

class FVulkanCommandListManager
{
public:
	FVulkanCommandListManager() = default;
	~FVulkanCommandListManager();

	FVulkanCommandListManager(const FVulkanCommandListManager&)            = delete;
	FVulkanCommandListManager& operator=(const FVulkanCommandListManager&) = delete;

	void Initialize(FVulkanContext& InContext, FVulkanResourceManager& InResources,
		std::size_t FramesInFlight, std::size_t ParallelWorkerSlots);
	/// @brief Destroys every pool. The caller must have made the device idle first.
	void Shutdown();

	/// @brief Waits nothing (the module already waited the slot fence), resets every worker bucket.
	[[nodiscard]] VkResult BeginFrameSlot(std::size_t Slot);

	/// @brief Hands out the bucket-local list for `(Slot, ParallelWorkerSlot)`; allocation only grows.
	[[nodiscard]] IRHICommandList* Acquire(std::size_t Slot, std::size_t ParallelWorkerSlot);

	/// @brief Installs the per-slot TIMESTAMP query pools into every worker bucket of that slot.
	///
	/// Called by the module right after the pools exist (they are created with the frame sync objects,
	/// i.e. after this manager is initialized), so a command list never has to look a slot up: the pool
	/// it must write into is handed to it through the bucket it already records from.
	void SetTimestampPools(std::span<const VkQueryPool> Pools);

	/// @brief Installs the per-slot "highest query written" counters (one atomic per ring slot).
	void SetTimestampHighWater(std::span<std::atomic<std::uint32_t>*> Counters);

	/// @brief Resolves a value handle back to its `VkCommandBuffer` (O(1), generation checked).
	[[nodiscard]] bool Resolve(FRHICommandListHandle Handle, std::size_t Slot,
		VkCommandBuffer& OutCommandBuffer, FCommandListSubmission& Submission) const;

	/// @brief Independent lists are allocated lazily. Frame worker pools are
	///        only needed when the device can execute async compute batches.
	[[nodiscard]] bool InitializeAsync();
	void               ShutdownAsync();

	/// @brief Hands out the next standalone async list (`SubmitAsyncCompute` path).
	[[nodiscard]] IRHICommandList* AcquireAsync();

	/// @brief Lock-free per-`(Slot, ParallelWorkerSlot)` async list for parallel RDG recording.
	[[nodiscard]] IRHICommandList* AcquireAsyncForWorker(std::size_t Slot,
		std::size_t ParallelWorkerSlot);

	/// @brief Server only. Discard never touches a reserved or submitted recording.
	[[nodiscard]] bool DiscardAsync(FRHICommandListHandle Handle) noexcept;
	void CompleteAsync(FRHICommandListHandle Handle) noexcept;
	void ReleaseSlotReferences(std::size_t Slot) noexcept;

	/// @brief Resolves an async handle (either per-slot async or standalone `0xFF` sentinel) to its
	///        command buffer.
	[[nodiscard]] bool ResolveAsync(FRHICommandListHandle Handle,
		VkCommandBuffer& OutCommandBuffer, FCommandListSubmission& Submission,
		std::size_t ExpectedSlot = SIZE_MAX) const;

	[[nodiscard]] std::uint32_t GetSlotGeneration(std::size_t Slot) const noexcept
	{
		return Slot < SlotGenerations.size() ? SlotGenerations[Slot] : 0u;
	}
	[[nodiscard]] std::size_t GetFramesInFlight() const noexcept { return FramesInFlight; }
	[[nodiscard]] std::size_t GetWorkerSlotCount() const noexcept { return WorkerSlots; }

private:
	FVulkanContext*         Context         = nullptr;
	FVulkanResourceManager* Resources       = nullptr;

	std::size_t FramesInFlight = 0;
	std::size_t WorkerSlots    = 0;

	/// Flat `[Slot * WorkerSlots + Worker]`; sized once so bucket addresses never move.
	std::vector<FWorkerCommandBucket> Buckets;
	std::vector<std::uint32_t>        SlotGenerations;

	/// @brief Optional compute buckets covered by the final frame fence.
	std::vector<FWorkerCommandBucket> AsyncSlotBuckets;
	std::vector<std::uint32_t>        AsyncSlotGenerations;

	// One pool per concurrently outstanding standalone list. A completed
	// submission can recycle independently of every other live recording.
	std::vector<std::unique_ptr<FWorkerCommandBucket>> Standalone;
	std::vector<std::uint32_t> FreeStandalone;
	std::atomic<bool> FailedStandalone{false};
	std::uint32_t Generation = 0;
	std::uint32_t NextGeneration() noexcept
	{
		if (++Generation == 0) { ++Generation; }
		return Generation;
	}
};

} // namespace Maho::RHI
