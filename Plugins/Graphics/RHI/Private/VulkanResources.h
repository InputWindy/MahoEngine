// Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Generation-checked handle pools, Set 0 layout cache, fence-based deferred destruction and
///        buffer/texture/pipeline creation for `RHI.dll` (`FVulkanResourceManager`).
/// @note PRIVATE to `RHI.dll`. Nothing here crosses the DLL boundary: the upper layer only ever holds
///       an 8-byte `{Index, Generation}` value handle, so no module can `delete` another module's GPU
///       object.
/// @note Removal immediately invalidates the public handle. The native resource remains owned
///       until recording references are gone and the relevant graphics and async work has completed.
#pragma once

#if defined(_MSC_VER)
#	pragma warning(push, 0)
#endif
#include <vma/vk_mem_alloc.h>
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

#include "VulkanTypes.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace Maho::RHI
{

class FVulkanContext;

/// @brief Hard ceiling for one texture's mip chain (`CreateTexture` rejects larger requests).
///
/// A fixed ceiling is what lets the per-mip storage views live in a value type: the array is part of the
/// texture entry instead of a heap allocation, so a `GetTexture` copy stays a plain memcpy of PODs plus
/// one refcount bump.
inline constexpr std::uint32_t KMaxTextureMipLevels = 16;

/// @brief Single-LEVEL views of a STORAGE texture that owns more than one mip.
///
/// Vulkan forbids a `VK_DESCRIPTOR_TYPE_STORAGE_IMAGE` descriptor from pointing at a view whose
/// `levelCount > 1`, so a mip-chain that a compute shader writes level by level (downsample / upsample /
/// blur) must bind a `levelCount == 1` view per level. The full-mip `FVulkanTexture::View` stays what a
/// SAMPLED binding uses; this side table is only for storage bindings.
struct FVulkanStorageMipViews
{
	std::array<VkImageView, KMaxTextureMipLevels> Views{};
	std::uint32_t                                 Count = 0;
};

/// @brief Per-(Mip, Layer) 2D attachment views for rendering directly into a specific mip or array slice / cube face.
struct FVulkanAttachmentSubViews
{
	std::uint32_t            MipLevels   = 1;
	std::uint32_t            ArrayLayers = 1;
	/// @brief Flattened `[Mip * ArrayLayers + Layer]` single-mip, single-layer 2D attachment views.
	std::vector<VkImageView> Views;

	[[nodiscard]] VkImageView Get(std::uint32_t Mip, std::uint32_t Layer) const noexcept
	{
		if (Mip >= MipLevels || Layer >= ArrayLayers)
		{
			return VK_NULL_HANDLE;
		}
		const std::size_t Index = static_cast<std::size_t>(Mip) * ArrayLayers + Layer;
		return (Index < Views.size()) ? Views[Index] : VK_NULL_HANDLE;
	}
};

// The last token releases no Vulkan objects itself. Only the RHI server can destroy
// a retired entry once command recordings and any placed children have let go.
struct FResourceLifetime {};
using FResourcePin = std::shared_ptr<FResourceLifetime>;

/// @brief A VMA-backed transient aliasing memory heap (placed buffers & images bind to offsets inside it).
struct FVulkanAliasingHeap
{
	FResourcePin Lifetime;
	VmaAllocation Allocation     = VK_NULL_HANDLE;
	VkDeviceMemory Memory        = VK_NULL_HANDLE;
	VkDeviceSize  BaseOffset     = 0;
	std::uint64_t SizeBytes      = 0;
	std::uint32_t MemoryTypeBits = 0;
	/// @brief Actual single-bit mask (`1u << Info.memoryType`) chosen by VMA for this heap.
	std::uint32_t ActualMemoryTypeMask = 0;
};

/// @brief A live `VkBuffer` plus the data every recording thread needs (a value copy is enough).
struct FVulkanBuffer
{
	FResourcePin Lifetime;
	FResourcePin HeapLifetime;
	VkBuffer          Buffer     = VK_NULL_HANDLE;
	VmaAllocation     Allocation = VK_NULL_HANDLE; ///< `VK_NULL_HANDLE` for placed/aliased buffers
	void*             MappedData = nullptr;
	std::uint64_t     Size       = 0;
	ERHIBufferUsage   Usage      = ERHIBufferUsage::None;
	ERHIMemoryUsage   Memory     = ERHIMemoryUsage::GpuOnly;
	bool              bAliased   = false;

	/// @brief `vkGetBufferDeviceAddress` result captured at creation (`0` when BDA is unavailable).
	///
	/// Resolved ONCE, because an address never changes for a buffer's lifetime; a per-call query would put a
	/// driver call on the hot path of every GPU-driven pass.
	std::uint64_t     DeviceAddress = 0;
};

struct FVulkanTexture
{
	FResourcePin Lifetime;
	FResourcePin HeapLifetime;
	VkImage           Image      = VK_NULL_HANDLE;
	VkImageView       View       = VK_NULL_HANDLE;
	/// @brief Depth-only sampled view for combined depth-stencil formats (sampling D24S8 in shaders requires
	///        `VK_IMAGE_ASPECT_DEPTH_BIT` only; `View` retains both aspects for attachment rendering).
	VkImageView       SampledView = VK_NULL_HANDLE;
	VmaAllocation     Allocation  = VK_NULL_HANDLE; ///< `VK_NULL_HANDLE` for placed/aliased textures
	std::uint32_t     Width       = 0;
	std::uint32_t     Height      = 0;
	std::uint32_t     MipLevels   = 1;
	ERHIFormat        Format      = ERHIFormat::Unknown;
	VkFormat          VkFormat    = VK_FORMAT_UNDEFINED;
	VkImageAspectFlags Aspect     = VK_IMAGE_ASPECT_COLOR_BIT;
	ERHITextureUsage  Usage       = ERHITextureUsage::None;
	ERHISampleCount   SampleCount = ERHISampleCount::Count1;
	bool              bAliased    = false;
	/// @brief True for non-owning swapchain backbuffer wrappers (owned by `FVulkanSwapchain`, never destroyed here).
	bool              bExternalSwapchain = false;

	/// @brief Depth of a 3D image (`1` for every 2D / 2DArray / cube texture).
	std::uint32_t     Depth       = 1;
	/// @brief `VkImageCreateInfo::arrayLayers` (`1`, `6` for cube, or `Desc.ArrayLayers` for 2DArray).
	std::uint32_t     ArrayLayers = 1;
	/// @brief The dimension the image was created with (`CreateTexture` validates against it).
	ERHITextureDimension Dimension = ERHITextureDimension::Texture2D;

	/// @brief Per-level storage views, allocated ONLY for `Storage && (MipLevels > 1 || Cube)`.
	std::shared_ptr<FVulkanStorageMipViews> StorageMipViews;

	/// @brief Per-(Mip, Layer) 2D attachment views, allocated for attachments with `MipLevels > 1 || ArrayLayers > 1`.
	std::shared_ptr<FVulkanAttachmentSubViews> AttachmentSubViews;

	/// @brief The image view a SAMPLED binding must use (depth-only view for D24S8, `View` otherwise).
	[[nodiscard]] VkImageView GetSampledView() const noexcept
	{
		return (SampledView != VK_NULL_HANDLE) ? SampledView : View;
	}

	/// @brief The image view an attachment binding at `(MipLevel, ArrayLayer)` must use.
	[[nodiscard]] VkImageView GetAttachmentView(std::uint32_t MipLevel, std::uint32_t ArrayLayer) const noexcept
	{
		if (AttachmentSubViews)
		{
			return AttachmentSubViews->Get(MipLevel, ArrayLayer);
		}
		return (MipLevel == 0 && ArrayLayer == 0) ? View : VK_NULL_HANDLE;
	}

	/// @brief The image view a STORAGE binding at `MipLevel` must use (`VK_NULL_HANDLE` when invalid).
	[[nodiscard]] VkImageView GetStorageView(std::uint32_t MipLevel) const noexcept
	{
		if (StorageMipViews && MipLevel < StorageMipViews->Count)
		{
			return StorageMipViews->Views[MipLevel];
		}
		return (MipLevel == 0) ? View : VK_NULL_HANDLE;
	}
};

struct FVulkanPipeline
{
	FResourcePin Lifetime;
	VkPipeline       Pipeline            = VK_NULL_HANDLE;
	VkPipelineLayout Layout              = VK_NULL_HANDLE;
	/// @brief The Set 0 layout the pipeline was created with (bound by every Set 0 flush).
	VkDescriptorSetLayout SetLayout      = VK_NULL_HANDLE;
	std::uint32_t    UniformBindingCount = 0;
	std::uint32_t    SampledTextureBindingCount = 0;
	std::uint32_t    StorageBufferBindingCount  = 0;
	std::uint32_t    StorageImageBindingCount   = 0;
	std::uint32_t    PushConstantBytes   = 0;
	/// @brief `true` when the pipeline layout includes Set 1 (the global Bindless texture table).
	bool             bUseBindlessSet1    = false;	/// @brief `true` for a compute pipeline (`VK_PIPELINE_BIND_POINT_COMPUTE`).
	bool             bCompute            = false;
};

/// @brief Slot pool keyed by a value handle. Readers take a shared lock only long enough to copy the
///        entry out, so parallel command recording never blocks another recorder.
template <typename TEntry, typename TTag>
class TVulkanHandlePool
{
public:
	using FHandle = TRHIHandle<TTag>;

	[[nodiscard]] FHandle Add(TEntry Entry)
	{
		Entry.Lifetime = std::make_shared<FResourceLifetime>();
		std::unique_lock Lock(Mutex);

		std::uint32_t Index = 0;
		if (!FreeIndices.empty())
		{
			Index = FreeIndices.back();
			FreeIndices.pop_back();
			Slots[Index].Entry = std::move(Entry);
		}
		else
		{
			Index = static_cast<std::uint32_t>(Slots.size());
			// A later Remove cannot fail while returning this index.
			if (FreeIndices.capacity() <= Slots.size())
			{
				FreeIndices.reserve((std::max)(std::size_t{16}, Slots.size() * 2));
			}
			Slots.emplace_back();
			Slots.back().Entry = std::move(Entry);
		}

		FSlot& Slot = Slots[Index];
		// Share a generation across distinct indices, advancing only when one
		// from that batch is reused. The sequence survives device recreation.
		if (Slot.Generation == Generation) { AdvanceGeneration(); }
		Slot.Generation = Generation;
		return FHandle{ Index, Slot.Generation };
	}

	[[nodiscard]] bool Get(FHandle Handle, TEntry& Out) const
	{
		std::shared_lock Lock(Mutex);
		if (Handle.Index >= Slots.size())
		{
			return false;
		}
		const FSlot& Slot = Slots[Handle.Index];
		if (!Slot.Entry.Lifetime || Slot.Generation != Handle.Generation)
		{
			return false;
		}
		Out = Slot.Entry;
		return true;
	}

	/// @brief Invalidates the slot and hands the entry back for deferred destruction.
	[[nodiscard]] bool Remove(FHandle Handle, TEntry& Out, [[maybe_unused]] bool External = false)
	{
		std::unique_lock Lock(Mutex);
		if (Handle.Index >= Slots.size())
		{
			return false;
		}
		FSlot& Slot = Slots[Handle.Index];
		if (!Slot.Entry.Lifetime || Slot.Generation != Handle.Generation)
		{
			return false;
		}

		if constexpr (std::is_same_v<TEntry, FVulkanTexture>)
		{
			if (Slot.Entry.bExternalSwapchain != External) { return false; }
		}
		FreeIndices.push_back(Handle.Index);
		Out = std::move(Slot.Entry);
		Slot.Entry = {};
		return true;
	}

	[[nodiscard]] std::size_t LiveCount() const
	{
		std::shared_lock Lock(Mutex);
		return Slots.size() - FreeIndices.size();
	}

	template <typename TFn>
	void ForEachLive(TFn&& Fn) const
	{
		std::shared_lock Lock(Mutex);
		for (const FSlot& Slot : Slots)
		{
			if (Slot.Entry.Lifetime) { Fn(Slot.Entry); }
		}
	}

	/// @brief Detaches EVERY still-live entry (and clears the pool), handing ownership to the caller.
	///
	/// This is the shutdown-side leak reclaimer: an upper layer that forgot to destroy a resource must
	/// not turn into a VMA "all allocation must be freed before the allocator" assert. The caller frees
	/// the entries through its normal deferred-release path, so the exact same `vkDestroy*` sequence
	/// runs — only the trigger differs (a warning instead of a normal destroy call).
	[[nodiscard]] std::vector<TEntry> DrainAll()
	{
		std::unique_lock Lock(Mutex);

		std::vector<TEntry> Drained;
		Drained.reserve(Slots.size() - FreeIndices.size());
		for (FSlot& Slot : Slots)
		{
			if (Slot.Entry.Lifetime) { Drained.push_back(std::move(Slot.Entry)); }
		}
		AdvanceGeneration();
		Slots.clear();
		FreeIndices.clear();
		return Drained;
	}

	void Clear()
	{
		std::unique_lock Lock(Mutex);
		AdvanceGeneration();
		Slots.clear();
		FreeIndices.clear();
	}

private:
	void AdvanceGeneration() noexcept
	{
		if (++Generation == 0) { ++Generation; }
	}
	std::uint32_t Generation = 1;
	struct FSlot
	{
		TEntry        Entry{};
		std::uint32_t Generation = 0;
	};

	mutable std::shared_mutex   Mutex;
	std::vector<FSlot>          Slots;
	std::vector<std::uint32_t>  FreeIndices;
};

/// @brief Canonical render-pass signature used by the Vulkan 1.1 `VkRenderPass` fallback cache.
struct FVulkanRenderPassKey
{
	std::uint32_t                                      ColorCount   = 0;
	std::array<VkFormat, KMaxColorAttachments>         ColorFormats{};
	std::array<VkAttachmentLoadOp, KMaxColorAttachments>  ColorLoadOps{};
	std::array<VkAttachmentStoreOp, KMaxColorAttachments> ColorStoreOps{};
	std::array<std::uint8_t, KMaxColorAttachments>     ColorHasResolve{};
	VkFormat                                           DepthFormat    = VK_FORMAT_UNDEFINED;
	VkAttachmentLoadOp                                 DepthLoadOp    = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	VkAttachmentStoreOp                                DepthStoreOp   = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	VkAttachmentLoadOp                                 StencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	VkAttachmentStoreOp                                StencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	VkSampleCountFlagBits                              Samples        = VK_SAMPLE_COUNT_1_BIT;
	bool                                               bDepthReadOnly = false;
	bool                                               bHasStencil    = false;

	[[nodiscard]] bool operator==(const FVulkanRenderPassKey&) const noexcept = default;
};

struct FVulkanRenderPassKeyHash
{
	[[nodiscard]] std::size_t operator()(const FVulkanRenderPassKey& K) const noexcept
	{
		std::size_t H = 14695981039346656037ull;
		const auto Mix = [&H](std::uint64_t V) noexcept
		{
			H ^= static_cast<std::size_t>(V);
			H *= 1099511628211ull;
		};
		Mix(K.ColorCount);
		for (std::uint32_t I = 0; I < K.ColorCount; ++I)
		{
			Mix(static_cast<std::uint64_t>(K.ColorFormats[I]));
			Mix(static_cast<std::uint64_t>(K.ColorLoadOps[I]));
			Mix(static_cast<std::uint64_t>(K.ColorStoreOps[I]));
			Mix(static_cast<std::uint64_t>(K.ColorHasResolve[I]));
		}
		Mix(static_cast<std::uint64_t>(K.DepthFormat));
		Mix(static_cast<std::uint64_t>(K.DepthLoadOp));
		Mix(static_cast<std::uint64_t>(K.DepthStoreOp));
		Mix(static_cast<std::uint64_t>(K.StencilLoadOp));
		Mix(static_cast<std::uint64_t>(K.StencilStoreOp));
		Mix(static_cast<std::uint64_t>(K.Samples));
		Mix(static_cast<std::uint64_t>(K.bDepthReadOnly ? 1u : 0u));
		Mix(static_cast<std::uint64_t>(K.bHasStencil ? 1u : 0u));
		return H;
	}
};

/// @brief Canonical framebuffer signature keyed on render pass + ordered attachment image views + extent.
struct FVulkanFramebufferKey
{
	VkRenderPass                                            RenderPass = VK_NULL_HANDLE;
	std::uint32_t                                           Width      = 0;
	std::uint32_t                                           Height     = 0;
	std::uint32_t                                           ViewCount  = 0;
	std::array<VkImageView, KMaxColorAttachments * 2 + 1>   Views{};

	[[nodiscard]] bool operator==(const FVulkanFramebufferKey&) const noexcept = default;
};

struct FVulkanFramebufferKeyHash
{
	[[nodiscard]] std::size_t operator()(const FVulkanFramebufferKey& K) const noexcept
	{
		std::size_t H = 14695981039346656037ull;
		const auto Mix = [&H](std::uint64_t V) noexcept
		{
			H ^= static_cast<std::size_t>(V);
			H *= 1099511628211ull;
		};
		Mix(reinterpret_cast<std::uintptr_t>(K.RenderPass));
		Mix(K.Width);
		Mix(K.Height);
		Mix(K.ViewCount);
		for (std::uint32_t I = 0; I < K.ViewCount; ++I)
		{
			Mix(reinterpret_cast<std::uintptr_t>(K.Views[I]));
		}
		return H;
	}
};

class FVulkanResourceManager
{
public:
	FVulkanResourceManager() = default;
	~FVulkanResourceManager();

	FVulkanResourceManager(const FVulkanResourceManager&)            = delete;
	FVulkanResourceManager& operator=(const FVulkanResourceManager&) = delete;

	void Initialize(FVulkanContext& InContext, std::size_t FramesInFlight);
	/// @brief Frees every deferred object. The caller must have made the device idle first.
	void Shutdown();

	// ── Resources ─────────────────────────────────────────────────────────────────────────

	[[nodiscard]] FRHIBufferHandle   CreateBuffer(const FRHIBufferDesc& Desc);
	[[nodiscard]] bool               DestroyBuffer(FRHIBufferHandle Handle);
	/// @brief `vkGetBufferDeviceAddress` of a live buffer (`0` when BDA is off or the handle is stale).
	[[nodiscard]] std::uint64_t      GetBufferDeviceAddress(FRHIBufferHandle Handle) const noexcept;
	[[nodiscard]] bool               UploadBuffer(FRHIBufferHandle Handle, std::span<const std::byte> Data,
		std::uint64_t DestinationOffset);

	[[nodiscard]] FRHITextureHandle  CreateTexture(const FRHITextureDesc& Desc);
	[[nodiscard]] bool               DestroyTexture(FRHITextureHandle Handle);
	/// @brief Registers a non-owning borrowed handle for an acquired swapchain image (direct swapchain render).
	[[nodiscard]] FRHITextureHandle  RegisterExternalSwapchainTexture(VkImage Image, VkImageView View,
		VkFormat Format, std::uint32_t Width, std::uint32_t Height);
	/// @brief Immediately removes a borrowed swapchain handle without destroying its Vulkan image/view.
	void                             UnregisterExternalSwapchainTexture(FRHITextureHandle Handle);
	/// @brief Invalidates cached framebuffers referencing `View` (called before a swapchain or texture view dies).
	void                             InvalidateFramebuffersForView(VkImageView View);

	// ── Vulkan 1.1 VkRenderPass / VkFramebuffer transparent fallback cache ──────────────────

	[[nodiscard]] VkRenderPass       GetOrCreateRenderPass(const FVulkanRenderPassKey& Key) const;
	[[nodiscard]] VkFramebuffer      GetOrCreateFramebuffer(const FVulkanFramebufferKey& Key) const;
	[[nodiscard]] bool               UploadTexture(FRHITextureHandle Handle,
		std::span<const std::byte> PixelData, const FRHITextureCopyRegion& Region,
		ERHITextureState FinalState);

	/// @brief One-shot, blocking mip-chain generation (`IRHI::GenerateTextureMipmaps`).
	///
	/// Records the SAME per-level barrier + blit sequence `IRHICommandList::GenerateMipmaps` records
	/// (`RecordMipmapChain`), but into a transient upload command buffer that is submitted on the shared
	/// upload fence — so an init-time upload / bake can build mips without owning a command list.
	[[nodiscard]] bool GenerateTextureMipmaps(FRHITextureHandle Handle,
		ERHITextureState CurrentState, ERHITextureState FinalState);

	[[nodiscard]] FRHIPipelineHandle CreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc);
	[[nodiscard]] bool               DestroyPipeline(FRHIPipelineHandle Handle);

	[[nodiscard]] FRHIComputePipelineHandle CreateComputePipeline(
		const FRHIComputePipelineDesc& Desc);
	[[nodiscard]] bool DestroyComputePipeline(FRHIComputePipelineHandle Handle);

	// ── Intra-frame transient aliasing heaps (VMA-backed placed resources) ─────────────────

	[[nodiscard]] FRHIMemoryRequirements GetTextureMemoryRequirements(const FRHITextureDesc& Desc);
	[[nodiscard]] FRHIMemoryRequirements GetBufferMemoryRequirements(const FRHIBufferDesc& Desc);
	[[nodiscard]] FRHIAliasingHeapHandle CreateAliasingHeap(std::uint64_t SizeBytes,
		std::uint32_t MemoryTypeBits);
	[[nodiscard]] std::uint32_t          GetAliasingHeapMemoryTypeMask(
		FRHIAliasingHeapHandle Heap) const noexcept;
	[[nodiscard]] bool                   DestroyAliasingHeap(FRHIAliasingHeapHandle Handle);
	[[nodiscard]] FRHITextureHandle      CreateAliasedTexture(FRHIAliasingHeapHandle Heap,
		std::uint64_t HeapOffset, const FRHITextureDesc& Desc);
	[[nodiscard]] FRHIBufferHandle       CreateAliasedBuffer(FRHIAliasingHeapHandle Heap,
		std::uint64_t HeapOffset, const FRHIBufferDesc& Desc);

	/// @brief Copies `OutData.size()` bytes out of `Handle` (`GpuToCpu` = invalidate + memcpy).
	[[nodiscard]] bool ReadbackBuffer(FRHIBufferHandle Handle, std::span<std::byte> OutData,
		std::uint64_t SourceOffset);

	/// @brief Copies mip 0 of `Handle` back as tightly packed RGBA8 (the AI / agent capture path).
	///
	/// Runs entirely on the caller's (RHI) thread: device idle, transient `GpuToCpu` staging buffer,
	/// `CurrentState -> TransferSrc -> copy -> CurrentState`, fence wait, then a `BGRA -> RGBA` swap for
	/// the two B8G8R8A8 formats. The texture is left EXACTLY in `CurrentState`, so the render graph's own
	/// layout tracking is never disturbed by a capture.
	[[nodiscard]] bool ReadbackTexture(FRHITextureHandle Handle, std::uint32_t& OutWidth,
		std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8, ERHITextureState CurrentState);

	// ── Persistent pipeline cache (Wave 2C / W2C.3) ───────────────────────────────────────
	//
	// The DEVICE owns the `VkPipelineCache` (created in `FVulkanContext::CreatePipelineCache`); this
	// class owns everything AROUND it: the two `vkCreate*Pipelines` calls that pass it, the hit / creation
	// counters, and the `header + payload` container the upper layer persists. Splitting it that way is
	// what keeps the cache alive across a `Resources.Shutdown()` (it is a device child, not a resource).

	/// @brief Validates a `header + payload` container and merges its payload into the live cache.
	///
	/// Every rejection reason is enumerated in `IRHI::LoadPipelineCacheBytes`; this is its implementation
	/// (the module only marshals it onto the RHI thread).
	[[nodiscard]] bool LoadPipelineCacheBytes(std::span<const std::byte> CacheBytes);

	/// @brief Serializes the live cache into a validated `header + payload` container.
	[[nodiscard]] bool SavePipelineCacheBytes(std::vector<std::byte>& OutCacheBytes) const;

	/// @brief Fills the counter / size / identity snapshot (`IRHI::GetPipelineCacheStats`).
	void GetPipelineCacheStats(FRHIPipelineCacheStats& OutStats) const;

	// ── Lookup used by the recording path (value copies, no lock held by the caller) ───────

	[[nodiscard]] bool GetBuffer(FRHIBufferHandle Handle, FVulkanBuffer& Out) const;
	[[nodiscard]] bool GetTexture(FRHITextureHandle Handle, FVulkanTexture& Out) const;
	[[nodiscard]] bool GetPipeline(FRHIPipelineHandle Handle, FVulkanPipeline& Out) const;
	[[nodiscard]] bool GetComputePipeline(FRHIComputePipelineHandle Handle,
		FVulkanPipeline& Out) const;

	/// @brief Set 0 layout for the `(U, S, SB, SI)` tuple, created on FIRST use and then shared.
	///
	/// The tuple is the pipeline's declaration of its own Set 0 shape; the four counts each fill one
	/// fixed group of the binding table (0..3 UBO, 4..11 sampled, 12..19 SSBO, 20..23 storage image), so a
	/// compute pipeline and a graphics pipeline that need the same subset share ONE layout object.
	/// @note Called on the RHI thread at pipeline-creation time only (the recording path uses the layout
	///       the pipeline already carries), so the map's lock is never on a hot recording path.
	[[nodiscard]] VkDescriptorSetLayout GetSetLayout(std::uint32_t UniformBindingCount,
		std::uint32_t SampledTextureBindingCount, std::uint32_t StorageBufferBindingCount,
		std::uint32_t StorageImageBindingCount) const;

	/// @brief One of the six built-in shared samplers (`VK_NULL_HANDLE` before `Initialize`).
	[[nodiscard]] VkSampler GetSampler(ERHISamplerType Type) const;

	// ── Global Bindless texture table (Set 1, HighEnd only) ───────────────────────────────

	[[nodiscard]] std::uint32_t         RegisterBindlessTexture(FRHITextureHandle Handle, ERHISamplerType Sampler);
	void                                UnregisterBindlessTexture(std::uint32_t BindlessIndex);
	[[nodiscard]] VkDescriptorSetLayout GetBindlessSetLayout() const noexcept { return BindlessSetLayout; }
	[[nodiscard]] VkDescriptorSet       GetBindlessDescriptorSet() const noexcept { return BindlessDescriptorSet; }

	// ── Deferred destruction ─────────────────────────────────────────────────────────────

	void SetSubmittedEpochs(std::uint64_t Frame, std::uint64_t Async) noexcept
	{
		SubmittedFrame = Frame;
		SubmittedAsync = Async;
	}
	void FlushDeferredDeletes(std::uint64_t CompletedFrame, std::uint64_t CompletedAsync);
	void FlushAllDeferredDeletes();

	[[nodiscard]] std::size_t GetPendingDeleteCount() const;

	/// @brief BLOCKING one-shot uploads performed so far (staging copy + fence wait).
	///
	/// A `CpuToGpu` (persistently mapped) write is a plain `memcpy` and is NOT counted; only the staging path
	/// is, because only it waits for the device. This is the machine-checkable half of the GPU-driven
	/// "steady state never synchronizes" gate — a regression asserts the counter does not move across a
	/// frame window instead of trusting a profiler screenshot.
	[[nodiscard]] std::uint64_t BlockingUploadCount() const noexcept
	{
		return BlockingUploadCounter.load(std::memory_order_relaxed);
	}

	/// @brief BLOCKING device readbacks performed so far (`ReadbackBuffer` / `ReadbackTexture`).
	[[nodiscard]] std::uint64_t BlockingReadbackCount() const noexcept
	{
		return BlockingReadbackCounter.load(std::memory_order_relaxed);
	}

	void GetResourceInspectStats(FRHIResourceInspectStats& OutStats) const;

private:
	enum class EDeferredType : std::uint8_t
	{
		Buffer = 0,
		Texture,
		Pipeline,
		ComputePipeline,
		AliasingHeap,
	};

	struct FDeferredDelete
	{
		std::uint64_t       Frame = 0;
		std::uint64_t       Async = 0;
		EDeferredType       Type = EDeferredType::Buffer;
		FVulkanBuffer       Buffer{};
		FVulkanTexture      Texture{};
		FVulkanPipeline     Pipeline{};
		FVulkanAliasingHeap AliasingHeap{};

		bool Pinned() const noexcept
		{
			switch (Type)
			{
			case EDeferredType::Buffer: return Buffer.Lifetime.use_count() > 1;
			case EDeferredType::Texture: return Texture.Lifetime.use_count() > 1;
			case EDeferredType::AliasingHeap: return AliasingHeap.Lifetime.use_count() > 1;
			default: return Pipeline.Lifetime.use_count() > 1;
			}
		}
	};

	// Native creation precedes publication. Roll back if either the lifetime
	// token or a handle-pool allocation cannot be obtained.
	template<class TEntry, class TTag>
	TRHIHandle<TTag> Publish(TVulkanHandlePool<TEntry, TTag>& Pool, TEntry& Entry, EDeferredType Type)
	{
		try { return Pool.Add(Entry); }
		catch (...)
		{
			FDeferredDelete Failed{};
			Failed.Type = Type;
			if constexpr (std::is_same_v<TEntry, FVulkanTexture>)
			{
				if (Entry.bExternalSwapchain) { return {}; }
				Failed.Texture = std::move(Entry);
			}
			else if constexpr (std::is_same_v<TEntry, FVulkanBuffer>) { Failed.Buffer = std::move(Entry); }
			else if constexpr (std::is_same_v<TEntry, FVulkanPipeline>) { Failed.Pipeline = std::move(Entry); }
			else { Failed.AliasingHeap = std::move(Entry); }
			ReleaseDeferred(Failed);
			return {};
		}
	}
	bool ReserveRetirement() noexcept;
	void PushDeferred(FDeferredDelete&& Entry);
	void ReleaseDeferred(FDeferredDelete& Entry);
	/// @brief `vkGetPipelineCacheData` size in bytes (`0` when there is no cache / the query failed).
	///
	/// The ONE sampling point the hit heuristic uses: called immediately before and after a PSO
	/// creation, so "the payload did not grow" means the driver already had that pipeline resident.
	[[nodiscard]] std::uint64_t QueryPipelineCacheBytes() const noexcept;
	/// @brief Publishes the "a PSO was created through the cache" counters (`Before` = payload bytes).
	void NotePipelineCreated(std::uint64_t CacheBytesBefore) noexcept;

	/// @brief Use both queue families for buffers and images that can also be accessed on compute.
	/// Attachment-only images stay exclusive. Additional sampling, storage or transfer use
	/// can cross families even when the image is also a colour or depth attachment.
	/// @return 0 for exclusive sharing or 2 for distinct graphics and compute families.
	[[nodiscard]] std::uint32_t GetSharedQueueFamilies(std::array<std::uint32_t, 2>& OutFamilies,
		bool bComputeCapableUse) const noexcept;

	[[nodiscard]] bool CreateSamplers();
	[[nodiscard]] bool CreateUploadPool();
	[[nodiscard]] bool CreateBindlessTable();
	void               DestroyBindlessTable();
	[[nodiscard]] bool CopyThroughStaging(FVulkanBuffer& Destination, std::span<const std::byte> Data,
		std::uint64_t DestinationOffset);
	/// @brief Reads `OutData.size()` bytes out of a `GpuOnly` buffer through a staging copy + fence wait.
	[[nodiscard]] bool CopyBackThroughStaging(const FVulkanBuffer& Source,
		std::span<std::byte> OutData, std::uint64_t SourceOffset);
	/// @brief Records `Undefined -> TransferDst -> copy -> FinalState` for one image and submits it.
	/// @param Region The region with its `Extent` ALREADY resolved (the caller expands `{0,0,0}`).
	[[nodiscard]] bool CopyThroughStagingToImage(const FVulkanTexture& Destination,
		std::span<const std::byte> PixelData, const FRHITextureCopyRegion& Region,
		ERHITextureState FinalState);

	FVulkanContext*         Context          = nullptr;
	VkDevice                Device           = VK_NULL_HANDLE;
	VmaAllocator            Allocator        = VK_NULL_HANDLE;

	/// @brief Set 0 layouts, keyed by the packed `(U, S, SB, SI)` tuple and created on first use.
	///
	/// The packing is `U | S << 8 | SB << 16 | SI << 24` (each count is clamped to its `KMax*` ceiling,
	/// i.e. <= 4, so the four fields provably never overlap). A hash map instead of a fixed table is
	/// what lets the compute path declare `(0, 0, 2, 1)` — a shape the original 5x5 uniform/sampled grid
	/// simply had no cell for — without pre-creating the 5^4 = 625 combinations nobody uses.
	mutable std::mutex                                          SetLayoutMutex;
	mutable std::unordered_map<std::uint64_t, VkDescriptorSetLayout> SetLayouts;

	mutable std::mutex RenderPassCacheMutex;
	mutable std::unordered_map<FVulkanRenderPassKey, VkRenderPass, FVulkanRenderPassKeyHash> RenderPassCache;

	mutable std::mutex FramebufferCacheMutex;
	mutable std::unordered_map<FVulkanFramebufferKey, VkFramebuffer, FVulkanFramebufferKeyHash> FramebufferCache;

	/// @brief The built-in samplers, in `ERHISamplerType` order (the two anisotropic states included).
	std::array<VkSampler, 6> Samplers{};

	// Global Set 1 Bindless sampled-texture table (created only when `Caps.bBindless` is true).
	VkDescriptorSetLayout       BindlessSetLayout     = VK_NULL_HANDLE;
	VkDescriptorPool            BindlessDescriptorPool = VK_NULL_HANDLE;
	VkDescriptorSet             BindlessDescriptorSet = VK_NULL_HANDLE;
	mutable std::mutex          BindlessMutex;
	std::vector<bool>           BindlessOccupied;
	std::vector<std::uint32_t>  BindlessFreeList;
	std::uint32_t               BindlessNextSlot      = 0;

	// A bindless index carries no generation. Do not overwrite it until all
	// queues that could have consumed its old descriptor have completed.
	struct FRetiredDescriptor
	{
		std::uint32_t Index;
		std::uint64_t Frame;
		std::uint64_t Async;
	};
	std::vector<FResourcePin> BindlessPins;
	std::vector<FRetiredDescriptor> RetiredDescriptors;

	VkCommandPool UploadCommandPool = VK_NULL_HANDLE;
	VkFence       UploadFence       = VK_NULL_HANDLE;
	// A failed wait cannot prove retirement. The command pool and this staging allocation
	// survive until the module has drained the device or confirmed device loss.
	VkBuffer      PendingStaging = VK_NULL_HANDLE;
	VmaAllocation PendingAllocation = VK_NULL_HANDLE;
	bool SubmitTransfer(const VkSubmitInfo& Submit, VkBuffer Staging, VmaAllocation Allocation, bool Readback = false);

	/// @brief The two blocking-operation counters (see the accessors above).
	std::atomic<std::uint64_t> BlockingUploadCounter{ 0 };
	std::atomic<std::uint64_t> BlockingReadbackCounter{ 0 };

	/// @brief Pipeline-cache observables (Wave 2C / W2C.3), written on the RHI thread only.
	///
	/// Atomics rather than plain integers because `GetPipelineCacheStats` may be read from any thread
	/// (a stats HUD thread, an automated regression) while the RHI thread is creating PSOs.
	std::atomic<std::uint32_t> CachedPipelineCounter{ 0 };
	std::atomic<std::uint32_t> CacheHitCounter{ 0 };
	std::atomic<std::uint32_t> CacheLoadedPayloadBytes{ 0 };
	std::atomic<std::uint32_t> CacheRejectedLoadCounter{ 0 };
	std::atomic<bool>          bCacheLoadedFromBytes{ false };

	TVulkanHandlePool<FVulkanBuffer, FRHIBufferTag>             Buffers;
	TVulkanHandlePool<FVulkanTexture, FRHITextureTag>           Textures;
	TVulkanHandlePool<FVulkanPipeline, FRHIPipelineTag>         Pipelines;
	/// @brief Compute pipelines live in their OWN pool so the two handle types can never be confused.
	TVulkanHandlePool<FVulkanPipeline, FRHIComputePipelineTag>  ComputePipelines;
	TVulkanHandlePool<FVulkanAliasingHeap, FRHIAliasingHeapTag> AliasingHeaps;

	mutable std::mutex                    DeferredMutex;
	std::vector<FDeferredDelete> Pending;
	std::size_t Quarantined = 0;
	std::uint64_t SubmittedFrame = 0;
	std::uint64_t SubmittedAsync = 0;
	std::uint64_t FinishedFrame = 0;
	std::uint64_t FinishedAsync = 0;
};

} // namespace Maho::RHI
