// Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Resource creation, Set 0 descriptor-set layout cache, and the two-cycle deferred-destruction
///        ring that keeps the GPU from ever touching a freed `VkBuffer` / `VkImage` / `VkPipeline`.

#include "VulkanResources.h"

#include "VulkanContext.h"

#include <Core/Diagnostics/Fatal.h>
#include <Log/ILog.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace Maho::RHI
{

namespace
{

[[nodiscard]] bool IsValidSampleCount(ERHISampleCount Samples, const FRHICapabilities& Caps)
{
	const auto Count = static_cast<std::uint32_t>(Samples);
	return std::has_single_bit(Count) && (Caps.SupportedSampleCountsMask & Count) != 0;
}

[[nodiscard]] bool IsValidBuffer(const FRHIBufferDesc& Desc)
{
	constexpr auto UsageMask = (static_cast<std::uint32_t>(ERHIBufferUsage::Indirect) << 1) - 1;
	return Desc.SizeBytes && Desc.Usage != ERHIBufferUsage::None && Desc.Memory <= ERHIMemoryUsage::GpuToCpu
		&& (static_cast<std::uint32_t>(Desc.Usage) & ~UsageMask) == 0;
}

// Probe and actual allocation must agree. Reject a bad descriptor before a driver call
// instead of deriving a different size, usage or memory requirement from it.
[[nodiscard]] bool IsValidTexture(const FRHITextureDesc& Desc, const FRHICapabilities& Caps)
{
	constexpr auto UsageMask = (static_cast<std::uint32_t>(ERHITextureUsage::Transient) << 1) - 1;
	const bool Depth = IsDepthFormat(Desc.Format);
	const bool ColorAttachment = HasFlag(Desc.Usage, ERHITextureUsage::ColorAttachment);
	const bool DepthAttachment = HasFlag(Desc.Usage, ERHITextureUsage::DepthStencilAttachment);
	const bool Storage = HasFlag(Desc.Usage, ERHITextureUsage::Storage);
	if (!Desc.Width || !Desc.Height || !Desc.Depth || !Desc.ArrayLayers || !Desc.MipLevels
		|| Desc.Dimension > ERHITextureDimension::Texture2DArray
		|| Desc.MipLevels > KMaxTextureMipLevels
		|| Desc.MipLevels > static_cast<std::uint32_t>(std::bit_width((std::max)({ Desc.Width, Desc.Height, Desc.Depth })))
		|| Desc.Usage == ERHITextureUsage::None || (static_cast<std::uint32_t>(Desc.Usage) & ~UsageMask)
		|| ToVkFormat(Desc.Format) == VK_FORMAT_UNDEFINED
		|| (Depth && (ColorAttachment || Storage)) || (!Depth && DepthAttachment)
		|| (HasFlag(Desc.Usage, ERHITextureUsage::Transient)
			&& !(ToVkImageUsage(Desc.Usage) & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT))
		|| !IsValidSampleCount(Desc.SampleCount, Caps))
	{
		return false;
	}
	const bool Cube = Desc.Dimension == ERHITextureDimension::TextureCube;
	const bool Volume = Desc.Dimension == ERHITextureDimension::Texture3D;
	if ((!Volume && Desc.Depth != 1) || (Cube && Desc.Width != Desc.Height)
		|| (!Volume && (Desc.Width > Caps.MaxTextureDimension2D || Desc.Height > Caps.MaxTextureDimension2D))
		|| (Desc.Dimension != ERHITextureDimension::Texture2DArray && Desc.ArrayLayers != 1
			&& !(Cube && Desc.ArrayLayers == 6))
		|| (Desc.SampleCount != ERHISampleCount::Count1 && (Volume || Cube || Desc.MipLevels != 1 || Storage)))
	{
		return false;
	}
	if (!IsBlockCompressedFormat(Desc.Format)) return true;
	return !ColorAttachment && !DepthAttachment && !Storage && Desc.SampleCount == ERHISampleCount::Count1
		&& ((IsBCCompressedFormat(Desc.Format) && Caps.bTextureCompressionBC)
			|| (IsETC2CompressedFormat(Desc.Format) && Caps.bTextureCompressionETC2)
			|| (IsASTCCompressedFormat(Desc.Format) && Caps.bTextureCompressionASTC));
}

[[nodiscard]] bool IsSupportedShader(FRHIShaderBytecode Shader)
{
	// The compiler owns semantic validation. Check the wire format, alignment and
	// binary header before passing the original immutable storage to the driver.
	if (Shader.Format != ERHIShaderFormat::SpirV || Shader.Bytes.size() < 5 * sizeof(std::uint32_t)
		|| !Shader.HasValidStorage())
	{
		return false;
	}
	std::array<std::uint32_t, 5> Header{};
	std::memcpy(Header.data(), Shader.Bytes.data(), sizeof(Header));
	return Header[0] == 0x07230203u && Header[3] != 0 && Header[4] == 0;
}

[[nodiscard]] bool IsValidVertexInput(const FRHIGraphicsPipelineDesc& Desc, const VkPhysicalDeviceLimits& Limits)
{
	if (Desc.VertexBindings.size() > Limits.maxVertexInputBindings ||
		Desc.VertexAttributes.size() > Limits.maxVertexInputAttributes) return false;
	for (const auto& Binding : Desc.VertexBindings)
	{
		if (Binding.Binding >= Limits.maxVertexInputBindings || Binding.Stride > Limits.maxVertexInputBindingStride)
			return false;
		for (const auto& Previous : Desc.VertexBindings)
		{
			if (&Previous == &Binding) break;
			if (Previous.Binding == Binding.Binding) return false;
		}
	}
	for (const auto& Attr : Desc.VertexAttributes)
	{
		if (Attr.Location >= Limits.maxVertexInputAttributes || Attr.Offset > Limits.maxVertexInputAttributeOffset
			|| Attr.Format > ERHIVertexFormat::Half2) return false;
		if (std::none_of(Desc.VertexBindings.begin(), Desc.VertexBindings.end(),
			[&](const auto& Binding) { return Binding.Binding == Attr.Binding; })) return false;
		for (const auto& Previous : Desc.VertexAttributes)
		{
			if (&Previous == &Attr) break;
			if (Previous.Location == Attr.Location) return false;
		}
	}
	return true;
}

[[nodiscard]] bool IsValidLayout(const auto& Desc, const FRHICapabilities& Caps)
{
	return Desc.UniformBindingCount <= KMaxUniformBindings
		&& Desc.SampledTextureBindingCount <= KMaxSampledTextureBindings
		&& Desc.StorageBufferBindingCount <= KMaxStorageBufferBindings
		&& Desc.StorageImageBindingCount <= KMaxStorageImageBindings
		&& (Desc.PushConstantBytes % 4u) == 0 && Desc.PushConstantBytes <= Caps.MaxPushConstantBytes
		&& (!Desc.bUseBindlessSet1 || Caps.bBindless);
}

[[nodiscard]] VmaAllocationCreateInfo MakeHostVisibleAllocation(bool bSequential)
{
	VmaAllocationCreateInfo CreateInfo{};
	CreateInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
	CreateInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT
		| (bSequential ? VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT
					   : VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT);
	return CreateInfo;
}

[[nodiscard]] VmaAllocationCreateInfo MakeDeviceLocalAllocation()
{
	VmaAllocationCreateInfo CreateInfo{};
	CreateInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	return CreateInfo;
}

/// @brief The four formats `ReadbackTexture` may copy out as tightly packed RGBA8 rows.
///
/// An EXPLICIT list, never `GetFormatBytesPerPixel(...) == 4`: `R32_SFloat`, `R16G16_SFloat` and
/// `R32_UInt` are all 4 bytes per pixel, and letting one of them through would hand a caller an
/// image-shaped blob of float / integer bits instead of rejecting the capture.
[[nodiscard]] bool IsCapturableRgba8Format(ERHIFormat Format) noexcept
{
	switch (Format)
	{
	case ERHIFormat::R8G8B8A8_UNorm:
	case ERHIFormat::R8G8B8A8_SRGB:
	case ERHIFormat::B8G8R8A8_UNorm:
	case ERHIFormat::B8G8R8A8_SRGB:
		return true;
	default:
		break;
	}
	return false;
}

} // namespace

/// @brief Bytes per pixel of the color formats a CPU-side pixel copy can address (`0` == this format
///        cannot be uploaded from / copied to host pixel data at all, e.g. a depth format).
///
/// Defined OUTSIDE the anonymous namespace (declared in `VulkanTypes.h`) because the recording path
/// sizes a `CopyBufferToTexture`'s transfer and enforces the texel-block alignment of its source offset
/// with the very same table: one answer for both the blocking one-shot upload and the frame-recorded
/// copy, so the two can never disagree about a format's texel size.
///
/// @note The two integer formats are deliberately NOT part of `IsCapturableRgba8Format` above: a
///       `R32_UInt` page table copied out as "RGBA8" would hand a caller four meaningless bytes per entry.
[[nodiscard]] std::uint32_t GetFormatBytesPerPixel(ERHIFormat Format) noexcept
{
	switch (Format)
	{
	case ERHIFormat::R8G8B8A8_UNorm:
	case ERHIFormat::R8G8B8A8_SRGB:
	case ERHIFormat::B8G8R8A8_UNorm:
	case ERHIFormat::B8G8R8A8_SRGB:
		return 4;
	case ERHIFormat::R16G16B16A16_SFloat:
		return 8;
	case ERHIFormat::R8_UNorm:
		return 1;
	case ERHIFormat::R16_SFloat:
		return 2;
	case ERHIFormat::R32_SFloat:
		return 4;
	case ERHIFormat::R16G16_SFloat:
		return 4;
	case ERHIFormat::R32_UInt:
		return 4; // VT page table entry / packed index
	case ERHIFormat::R32G32_UInt:
		return 8; // visibility buffer {InstanceId, PackedTri}
	case ERHIFormat::D32_SFloat:
	case ERHIFormat::D24_UNorm_S8_UInt:
	case ERHIFormat::Unknown:
		break;
	}
	return 0;
}

FVulkanResourceManager::~FVulkanResourceManager()
{
	Shutdown();
}

void FVulkanResourceManager::Initialize(FVulkanContext& InContext, std::size_t FramesInFlight)
{
	Shutdown();

	Context         = &InContext;
	Device          = InContext.GetDevice();
	Allocator       = InContext.GetAllocator();

	const std::size_t Slots = (std::max)(std::size_t{ 1 }, FramesInFlight);
	Pending.assign(Slots, {});
	Quarantine.assign(Slots, {});
	ActiveSlot = 0;

	// The Set 0 layouts are created LAZILY (on the first pipeline that declares a shape), so there is
	// nothing to pre-create here; the samplers and the one-shot upload machinery still are.
	if (!CreateSamplers())
	{
		MAHO_LOG_ERROR("RHI.Resources", "the four built-in samplers could not be created");
	}
	if (!CreateUploadPool())
	{
		MAHO_LOG_ERROR("RHI.Resources", "upload command pool creation failed");
	}
	if (Context->Capabilities().bBindless && !CreateBindlessTable())
	{
		MAHO_LOG_ERROR("RHI.Resources", "global Set 1 bindless table creation failed");
	}
}

VkDescriptorSetLayout FVulkanResourceManager::GetSetLayout(std::uint32_t UniformBindingCount,
	std::uint32_t SampledTextureBindingCount, std::uint32_t StorageBufferBindingCount,
	std::uint32_t StorageImageBindingCount) const
{
	if (UniformBindingCount > KMaxUniformBindings || SampledTextureBindingCount > KMaxSampledTextureBindings
		|| StorageBufferBindingCount > KMaxStorageBufferBindings || StorageImageBindingCount > KMaxStorageImageBindings)
		return VK_NULL_HANDLE;
	const std::uint32_t Uniforms = UniformBindingCount;
	const std::uint32_t Sampled  = SampledTextureBindingCount;
	const std::uint32_t Storage  = StorageBufferBindingCount;
	const std::uint32_t Images   = StorageImageBindingCount;

	const std::uint64_t Key = static_cast<std::uint64_t>(Uniforms)
		| (static_cast<std::uint64_t>(Sampled) << 8)
		| (static_cast<std::uint64_t>(Storage) << 16)
		| (static_cast<std::uint64_t>(Images) << 24);

	{
		const std::lock_guard Lock(SetLayoutMutex);
		if (const auto Existing = SetLayouts.find(Key); Existing != SetLayouts.end())
		{
			return Existing->second;
		}
	}

	// Build it OUTSIDE the lock (a `vkCreateDescriptorSetLayout` is not re-entrant work we want to
	// serialise), then insert-if-absent so two threads racing on the same shape still end up sharing
	// exactly one object: the loser destroys what it built.
	std::vector<VkDescriptorSetLayoutBinding> Bindings;
	Bindings.reserve(KSet0BindingCount);

	// Set 0 is ONE table with four fixed groups; the stage mask names every bind point that may touch
	// it, so the very same layout is legal on a graphics pipeline, a compute pipeline, or both.
	const VkShaderStageFlags StageFlags =
		VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

	for (std::uint32_t Binding = 0; Binding < Uniforms; ++Binding)
	{
		VkDescriptorSetLayoutBinding Entry{};
		Entry.binding         = Binding;
		Entry.descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		Entry.descriptorCount = 1;
		Entry.stageFlags      = StageFlags;
		Bindings.push_back(Entry);
	}
	for (std::uint32_t Slot = 0; Slot < Sampled; ++Slot)
	{
		VkDescriptorSetLayoutBinding Entry{};
		Entry.binding         = KMaxUniformBindings + Slot;
		Entry.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		Entry.descriptorCount = 1;
		Entry.stageFlags      = StageFlags;
		Bindings.push_back(Entry);
	}
	for (std::uint32_t Slot = 0; Slot < Storage; ++Slot)
	{
		VkDescriptorSetLayoutBinding Entry{};
		Entry.binding         = KStorageBufferBindingBase + Slot;
		Entry.descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		Entry.descriptorCount = 1;
		Entry.stageFlags      = StageFlags;
		Bindings.push_back(Entry);
	}
	for (std::uint32_t Slot = 0; Slot < Images; ++Slot)
	{
		VkDescriptorSetLayoutBinding Entry{};
		Entry.binding         = KStorageImageBindingBase + Slot;
		Entry.descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		Entry.descriptorCount = 1;
		Entry.stageFlags      = StageFlags;
		Bindings.push_back(Entry);
	}

	VkDescriptorSetLayoutCreateInfo CreateInfo{};
	CreateInfo.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	CreateInfo.bindingCount = static_cast<std::uint32_t>(Bindings.size());
	CreateInfo.pBindings    = Bindings.empty() ? nullptr : Bindings.data();

	VkDescriptorSetLayout Layout = VK_NULL_HANDLE;
	if (vkCreateDescriptorSetLayout(Device, &CreateInfo, nullptr, &Layout) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"vkCreateDescriptorSetLayout(u={}, s={}, sb={}, si={}) failed", Uniforms, Sampled, Storage,
			Images);
		return VK_NULL_HANDLE;
	}

	const std::lock_guard Lock(SetLayoutMutex);
	const auto [It, bInserted] = SetLayouts.emplace(Key, Layout);
	if (!bInserted)
	{
		vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
		return It->second;
	}
	MAHO_LOG_INFO("RHI.Resources", "Set 0 layout created for (u={}, s={}, sb={}, si={}) — {} cached",
		Uniforms, Sampled, Storage, Images, SetLayouts.size());
	return Layout;
}

std::uint32_t FVulkanResourceManager::GetSharedQueueFamilies(
	std::array<std::uint32_t, 2>& OutFamilies, bool bComputeCapableUse) const noexcept
{
	OutFamilies = { UINT32_MAX, UINT32_MAX };
	if (Context == nullptr || !bComputeCapableUse || !Context->HasDedicatedComputeQueue())
	{
		return 0;
	}

	const std::uint32_t GraphicsFamily = Context->GetGraphicsFamily();
	const std::uint32_t ComputeFamily  = Context->GetComputeFamily();
	if (GraphicsFamily == UINT32_MAX || ComputeFamily == UINT32_MAX
		|| GraphicsFamily == ComputeFamily)
	{
		return 0;
	}

	OutFamilies[0] = GraphicsFamily;
	OutFamilies[1] = ComputeFamily;
	return 2;
}

bool FVulkanResourceManager::CreateSamplers()
{
	struct FSamplerState
	{
		VkFilter             Filter;
		VkSamplerAddressMode AddressMode;
		/// @brief `true` requires anisotropic filtering support.
		bool                 bAnisotropic;
	};
	const std::array<FSamplerState, 6> States = {
		FSamplerState{ VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT, false },        // LinearRepeat
		FSamplerState{ VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, false }, // LinearClamp
		FSamplerState{ VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_REPEAT, false },       // NearestRepeat
		FSamplerState{ VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, false },// NearestClamp
		FSamplerState{ VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT, true },         // LinearRepeatAniso
		FSamplerState{ VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, true },  // LinearClampAniso
	};

	// Anisotropy is a device FEATURE that `CreateLogicalDevice` requests only when the probe proved it,
	// so the two anisotropic states degrade to their isotropic twins on hardware without it instead of
	// creating an invalid sampler (which is a validation error, not a soft failure).
	const bool  bCanAnisotropize = (Context != nullptr) && Context->Support().bSamplerAnisotropy;
	const float MaxAnisotropy    = bCanAnisotropize
		? (std::min)(8.0f, Context->Support().MaxSamplerAnisotropy)
		: 1.0f;

	for (std::size_t Index = 0; Index < States.size(); ++Index)
	{
		const bool bAniso = States[Index].bAnisotropic;
		if (bAniso && !bCanAnisotropize) continue;

		VkSamplerCreateInfo CreateInfo{};
		CreateInfo.sType                   = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
		CreateInfo.magFilter               = States[Index].Filter;
		CreateInfo.minFilter               = States[Index].Filter;
		CreateInfo.mipmapMode              = (States[Index].Filter == VK_FILTER_LINEAR)
			? VK_SAMPLER_MIPMAP_MODE_LINEAR
			: VK_SAMPLER_MIPMAP_MODE_NEAREST;
		CreateInfo.addressModeU            = States[Index].AddressMode;
		CreateInfo.addressModeV            = States[Index].AddressMode;
		CreateInfo.addressModeW            = States[Index].AddressMode;
		CreateInfo.mipLodBias              = 0.0f;
		CreateInfo.anisotropyEnable        = bAniso ? VK_TRUE : VK_FALSE;
		CreateInfo.maxAnisotropy           = bAniso ? MaxAnisotropy : 1.0f;
		CreateInfo.compareEnable           = VK_FALSE;
		CreateInfo.compareOp               = VK_COMPARE_OP_ALWAYS;
		CreateInfo.minLod                  = 0.0f;
		CreateInfo.maxLod                  = VK_LOD_CLAMP_NONE;
		CreateInfo.borderColor             = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
		CreateInfo.unnormalizedCoordinates = VK_FALSE;

		if (vkCreateSampler(Device, &CreateInfo, nullptr, &Samplers[Index]) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.Resources", "vkCreateSampler failed for built-in sampler {}",
				static_cast<int>(Index));
			return false;
		}
	}

	MAHO_LOG_INFO("RHI.Resources", "{} built-in samplers ready (anisotropic filtering {})",
		bCanAnisotropize ? States.size() : States.size() - 2, bCanAnisotropize ? "ON" : "unavailable");
	return true;
}

bool FVulkanResourceManager::CreateUploadPool()
{
	VkCommandPoolCreateInfo PoolInfo{};
	PoolInfo.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	PoolInfo.flags            = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT
		| VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	PoolInfo.queueFamilyIndex = Context->GetGraphicsFamily();
	if (vkCreateCommandPool(Device, &PoolInfo, nullptr, &UploadCommandPool) != VK_SUCCESS)
	{
		UploadCommandPool = VK_NULL_HANDLE;
		return false;
	}

	VkFenceCreateInfo FenceInfo{};
	FenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	if (vkCreateFence(Device, &FenceInfo, nullptr, &UploadFence) != VK_SUCCESS)
	{
		UploadFence = VK_NULL_HANDLE;
		return false;
	}
	return true;
}

bool FVulkanResourceManager::CreateBindlessTable()
{
	if (Device == VK_NULL_HANDLE || Context == nullptr || !Context->Capabilities().bBindless)
	{
		return false;
	}

	VkDescriptorSetLayoutBinding Binding{};
	Binding.binding         = 0;
	Binding.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	Binding.descriptorCount = KMaxBindlessTextures;
	Binding.stageFlags      = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT
		| VK_SHADER_STAGE_COMPUTE_BIT;

	const VkDescriptorBindingFlags BindingFlags =
		VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;

	VkDescriptorSetLayoutBindingFlagsCreateInfo FlagsInfo{};
	FlagsInfo.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
	FlagsInfo.bindingCount  = 1;
	FlagsInfo.pBindingFlags = &BindingFlags;

	VkDescriptorSetLayoutCreateInfo LayoutInfo{};
	LayoutInfo.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	LayoutInfo.pNext        = &FlagsInfo;
	LayoutInfo.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
	LayoutInfo.bindingCount = 1;
	LayoutInfo.pBindings    = &Binding;

	if (vkCreateDescriptorSetLayout(Device, &LayoutInfo, nullptr, &BindlessSetLayout) != VK_SUCCESS)
	{
		BindlessSetLayout = VK_NULL_HANDLE;
		return false;
	}

	VkDescriptorPoolSize PoolSize{};
	PoolSize.type            = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	PoolSize.descriptorCount = KMaxBindlessTextures;

	VkDescriptorPoolCreateInfo PoolInfo{};
	PoolInfo.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	PoolInfo.flags         = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
	PoolInfo.maxSets       = 1;
	PoolInfo.poolSizeCount = 1;
	PoolInfo.pPoolSizes    = &PoolSize;

	if (vkCreateDescriptorPool(Device, &PoolInfo, nullptr, &BindlessDescriptorPool) != VK_SUCCESS)
	{
		DestroyBindlessTable();
		return false;
	}

	VkDescriptorSetAllocateInfo AllocInfo{};
	AllocInfo.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	AllocInfo.descriptorPool     = BindlessDescriptorPool;
	AllocInfo.descriptorSetCount = 1;
	AllocInfo.pSetLayouts        = &BindlessSetLayout;

	if (vkAllocateDescriptorSets(Device, &AllocInfo, &BindlessDescriptorSet) != VK_SUCCESS)
	{
		DestroyBindlessTable();
		return false;
	}

	{
		const std::lock_guard Lock(BindlessMutex);
		BindlessOccupied.assign(KMaxBindlessTextures, false);
		BindlessFreeList.clear();
		BindlessNextSlot = 0;
	}
	MAHO_LOG_INFO("RHI.Resources", "Set 1 global bindless texture table ready ({} slots)",
		KMaxBindlessTextures);
	return true;
}

void FVulkanResourceManager::DestroyBindlessTable()
{
	if (Device != VK_NULL_HANDLE)
	{
		if (BindlessDescriptorPool != VK_NULL_HANDLE)
		{
			vkDestroyDescriptorPool(Device, BindlessDescriptorPool, nullptr);
		}
		if (BindlessSetLayout != VK_NULL_HANDLE)
		{
			vkDestroyDescriptorSetLayout(Device, BindlessSetLayout, nullptr);
		}
	}
	BindlessDescriptorSet  = VK_NULL_HANDLE;
	BindlessDescriptorPool = VK_NULL_HANDLE;
	BindlessSetLayout      = VK_NULL_HANDLE;
	{
		const std::lock_guard Lock(BindlessMutex);
		BindlessOccupied.clear();
		BindlessFreeList.clear();
		BindlessNextSlot = 0;
	}
}

std::uint32_t FVulkanResourceManager::RegisterBindlessTexture(FRHITextureHandle Handle,
	ERHISamplerType Sampler)
{
	if (Device == VK_NULL_HANDLE || BindlessDescriptorSet == VK_NULL_HANDLE)
	{
		return KInvalidBindlessIndex;
	}

	FVulkanTexture Texture;
	if (!Textures.Get(Handle, Texture) || Texture.View == VK_NULL_HANDLE
		|| !HasFlag(Texture.Usage, ERHITextureUsage::Sampled))
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"RegisterBindlessTexture rejected stale or unsampleable handle ({}/{})", Handle.Index,
			Handle.Generation);
		return KInvalidBindlessIndex;
	}

	const VkSampler VkSamplerHandle = GetSampler(Sampler);
	if (VkSamplerHandle == VK_NULL_HANDLE)
	{
		return KInvalidBindlessIndex;
	}

	std::uint32_t SlotIndex = KInvalidBindlessIndex;
	{
		const std::lock_guard Lock(BindlessMutex);
		if (!BindlessFreeList.empty())
		{
			SlotIndex = BindlessFreeList.back();
			BindlessFreeList.pop_back();
		}
		else if (BindlessNextSlot < KMaxBindlessTextures)
		{
			SlotIndex = BindlessNextSlot++;
		}
		if (SlotIndex < BindlessOccupied.size())
		{
			BindlessOccupied[SlotIndex] = true;
		}
	}

	if (SlotIndex == KInvalidBindlessIndex)
	{
		MAHO_LOG_ERROR("RHI.Resources", "Set 1 bindless texture table exhausted ({} slots)",
			KMaxBindlessTextures);
		return KInvalidBindlessIndex;
	}

	VkDescriptorImageInfo ImageInfo{};
	ImageInfo.sampler     = VkSamplerHandle;
	ImageInfo.imageView   = Texture.GetSampledView();
	ImageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

	VkWriteDescriptorSet Write{};
	Write.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	Write.dstSet          = BindlessDescriptorSet;
	Write.dstBinding      = 0;
	Write.dstArrayElement = SlotIndex;
	Write.descriptorCount = 1;
	Write.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	Write.pImageInfo      = &ImageInfo;
	vkUpdateDescriptorSets(Device, 1, &Write, 0, nullptr);
	return SlotIndex;
}

void FVulkanResourceManager::UnregisterBindlessTexture(std::uint32_t BindlessIndex)
{
	if (BindlessDescriptorSet == VK_NULL_HANDLE || BindlessIndex >= KMaxBindlessTextures)
	{
		return;
	}
	// The slot is marked free IMMEDIATELY (a second `Unregister` of the same index is a no-op), but it goes
	// onto this frame's RETIRE list rather than straight onto the reusable free list: a frame still in
	// flight may be sampling through that descriptor, and writing a new view into it would make that draw
	// sample the wrong texture. `FlushDeferredDeletes` hands it back to `BindlessFreeList` only after the
	// two-cycle quarantine, i.e. once every ring slot has been fenced since the release.
	const std::lock_guard Lock(BindlessMutex);
	if (BindlessIndex >= BindlessOccupied.size() || !BindlessOccupied[BindlessIndex])
	{
		return;
	}
	BindlessOccupied[BindlessIndex] = false;

	const std::size_t SlotCount = (std::max)(std::size_t{ 1 }, Pending.size());
	if (PendingBindless.size() < SlotCount)
	{
		PendingBindless.resize(SlotCount);
	}
	// BOTH rings must exist before a retire is recorded: `FlushDeferredDeletes` only swaps a slot when
	// `QuarantineBindless.size() > Slot`, so an un-sized quarantine silently turns the whole mechanism into
	// a no-op and every released slot leaks for the lifetime of the process.
	if (QuarantineBindless.size() < SlotCount)
	{
		QuarantineBindless.resize(SlotCount);
	}
	const std::size_t Slot = (std::min)(ActiveSlot, SlotCount - 1u);
	PendingBindless[Slot].push_back(BindlessIndex);
}

void FVulkanResourceManager::Shutdown()
{
	FlushAllDeferredDeletes();

	// Leak reclaimer: whoever still holds a live handle at this point WILL stop holding it (the pool is
	// about to die), so the underlying `Vk*` objects are released here through the normal deferred
	// path — otherwise VMA's "all allocations freed before the allocator" assert fires in the last line
	// of `vmaDestroyAllocator` with no clue which resource leaked.
	std::size_t Leaked = 0;
	// A count alone cannot be acted on: name the first few survivors (dimension / format / usage / size), so
	// a leak report is a diagnosis instead of a hunt. The descriptor text is the same vocabulary
	// `CreateTexture` / `CreateBuffer` diagnostics use.
	std::string LeakDetail;
	const auto AppendLeak = [&LeakDetail](const char* ResourceType, unsigned long long A,
								  unsigned long long B, unsigned long long C, unsigned long long D)
	{
		if (LeakDetail.size() > 512u)
		{
			return;
		}
		char Text[160] = {};
		std::snprintf(Text, sizeof(Text), " [%s %llux%llu fmt=%llu usage=0x%llX]", ResourceType, A, B, C, D);
		LeakDetail += Text;
	};
	{
		std::vector<FVulkanBuffer> Entries = Buffers.DrainAll();
		for (FVulkanBuffer& Entry : Entries)
		{
			if (Entry.Buffer == VK_NULL_HANDLE)
			{
				continue;
			}
			++Leaked;
			AppendLeak("buf", static_cast<unsigned long long>(Entry.Size), 0ull, 0ull,
				static_cast<unsigned long long>(Entry.Usage));
			FDeferredDelete Delete{};
			Delete.Type   = EDeferredType::Buffer;
			Delete.Buffer = Entry;
			ReleaseDeferred(Delete);
		}
	}
	{
		std::vector<FVulkanTexture> Entries = Textures.DrainAll();
		for (FVulkanTexture& Entry : Entries)
		{
			if ((Entry.Image == VK_NULL_HANDLE && Entry.View == VK_NULL_HANDLE) || Entry.bExternalSwapchain)
			{
				continue;
			}
			++Leaked;
			AppendLeak("tex", static_cast<unsigned long long>(Entry.Width),
				static_cast<unsigned long long>(Entry.Height),
				static_cast<unsigned long long>(Entry.Format),
				static_cast<unsigned long long>(Entry.Usage));
			FDeferredDelete Delete{};
			Delete.Type    = EDeferredType::Texture;
			Delete.Texture = Entry;
			ReleaseDeferred(Delete);
		}
	}
	{
		std::vector<FVulkanPipeline> Entries = Pipelines.DrainAll();
		for (FVulkanPipeline& Entry : Entries)
		{
			if (Entry.Pipeline == VK_NULL_HANDLE && Entry.Layout == VK_NULL_HANDLE)
			{
				continue;
			}
			++Leaked;
			FDeferredDelete Delete{};
			Delete.Type     = EDeferredType::Pipeline;
			Delete.Pipeline = Entry;
			ReleaseDeferred(Delete);
		}
	}
	{
		std::vector<FVulkanPipeline> Entries = ComputePipelines.DrainAll();
		for (FVulkanPipeline& Entry : Entries)
		{
			if (Entry.Pipeline == VK_NULL_HANDLE && Entry.Layout == VK_NULL_HANDLE)
			{
				continue;
			}
			++Leaked;
			FDeferredDelete Delete{};
			Delete.Type     = EDeferredType::ComputePipeline;
			Delete.Pipeline = Entry;
			ReleaseDeferred(Delete);
		}
	}
	{
		std::vector<FVulkanAliasingHeap> Entries = AliasingHeaps.DrainAll();
		for (FVulkanAliasingHeap& Entry : Entries)
		{
			if (Entry.Allocation == VK_NULL_HANDLE)
			{
				continue;
			}
			++Leaked;
			FDeferredDelete Delete{};
			Delete.Type         = EDeferredType::AliasingHeap;
			Delete.AliasingHeap = Entry;
			ReleaseDeferred(Delete);
		}
	}
	if (Leaked > 0)
	{
		MAHO_LOG_WARN("RHI.Resources", "Shutdown reclaimed {} leaked GPU resource handle(s) still alive{}",
			Leaked, LeakDetail);
	}

	if (Device != VK_NULL_HANDLE)
	{
		DestroyBindlessTable();
		{
			const std::lock_guard Lock(FramebufferCacheMutex);
			for (const auto& [Key, FB] : FramebufferCache)
			{
				(void)Key;
				if (FB != VK_NULL_HANDLE)
				{
					vkDestroyFramebuffer(Device, FB, nullptr);
				}
			}
			FramebufferCache.clear();
		}
		{
			const std::lock_guard Lock(RenderPassCacheMutex);
			for (const auto& [Key, RP] : RenderPassCache)
			{
				(void)Key;
				if (RP != VK_NULL_HANDLE)
				{
					vkDestroyRenderPass(Device, RP, nullptr);
				}
			}
			RenderPassCache.clear();
		}
		{
			const std::lock_guard Lock(SetLayoutMutex);
			for (const auto& [Key, Layout] : SetLayouts)
			{
				(void)Key;
				if (Layout != VK_NULL_HANDLE)
				{
					vkDestroyDescriptorSetLayout(Device, Layout, nullptr);
				}
			}
			SetLayouts.clear();
		}
		for (VkSampler& Sampler : Samplers)
		{
			if (Sampler != VK_NULL_HANDLE)
			{
				vkDestroySampler(Device, Sampler, nullptr);
			}
			Sampler = VK_NULL_HANDLE;
		}
		if (PendingStaging != VK_NULL_HANDLE)
		{
			vmaDestroyBuffer(Allocator, PendingStaging, PendingAllocation);
			PendingStaging = VK_NULL_HANDLE;
			PendingAllocation = VK_NULL_HANDLE;
		}
		if (UploadFence != VK_NULL_HANDLE)
		{
			vkDestroyFence(Device, UploadFence, nullptr);
		}
		if (UploadCommandPool != VK_NULL_HANDLE)
		{
			vkDestroyCommandPool(Device, UploadCommandPool, nullptr);
		}
	}

	UploadFence       = VK_NULL_HANDLE;
	UploadCommandPool = VK_NULL_HANDLE;

	Pending.clear();
	Quarantine.clear();

	Context         = nullptr;
	Device          = VK_NULL_HANDLE;
	Allocator       = VK_NULL_HANDLE;
}

VkSampler FVulkanResourceManager::GetSampler(ERHISamplerType Type) const
{
	const std::size_t Index = static_cast<std::size_t>(Type);
	return Index < Samplers.size() ? Samplers[Index] : VK_NULL_HANDLE;
}

bool FVulkanResourceManager::GetBuffer(FRHIBufferHandle Handle, FVulkanBuffer& Out) const
{
	return Buffers.Get(Handle, Out);
}

bool FVulkanResourceManager::GetTexture(FRHITextureHandle Handle, FVulkanTexture& Out) const
{
	return Textures.Get(Handle, Out);
}

bool FVulkanResourceManager::GetPipeline(FRHIPipelineHandle Handle, FVulkanPipeline& Out) const
{
	return Pipelines.Get(Handle, Out);
}

FRHIBufferHandle FVulkanResourceManager::CreateBuffer(const FRHIBufferDesc& Desc)
{
	if (Device == VK_NULL_HANDLE || !IsValidBuffer(Desc))
	{
		MAHO_LOG_ERROR("RHI.Resources", "CreateBuffer rejected (device={}, size={})",
			Device != VK_NULL_HANDLE, Desc.SizeBytes);
		return {};
	}

	VkBufferCreateInfo BufferInfo{};
	BufferInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	BufferInfo.size        = Desc.SizeBytes;
	// BDA: every buffer created while the device enables `bufferDeviceAddress` advertises the address bit,
	// so a shader can address it through `buffer_reference` without spending a Set 0 descriptor slot. The
	// capability is read once here rather than at each call site.
	const bool bDeviceAddress = (Context != nullptr) && Context->Capabilities().bBufferDeviceAddress;
	BufferInfo.usage = ToVkBufferUsage(Desc.Usage);
	if (bDeviceAddress)
	{
		BufferInfo.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
	}
	BufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	// Wave 2C / W2C.3: a buffer the async-compute queue may write must be legal on BOTH families. Every
	// buffer usage bit is device-wide (Vulkan has no per-family buffer usage restriction), so declaring
	// {graphics, compute} CONCURRENT is always valid and removes the ownership-transfer bookkeeping.
	std::array<std::uint32_t, 2> SharedFamilies{};
	const std::uint32_t          SharedFamilyCount = GetSharedQueueFamilies(SharedFamilies, true);
	if (SharedFamilyCount > 1)
	{
		BufferInfo.sharingMode           = VK_SHARING_MODE_CONCURRENT;
		BufferInfo.queueFamilyIndexCount = SharedFamilyCount;
		BufferInfo.pQueueFamilyIndices   = SharedFamilies.data();
	}

	VmaAllocationCreateInfo AllocationInfo{};
	switch (Desc.Memory)
	{
	case ERHIMemoryUsage::CpuToGpu:
		AllocationInfo = MakeHostVisibleAllocation(true);
		break;
	case ERHIMemoryUsage::GpuToCpu:
		AllocationInfo = MakeHostVisibleAllocation(false);
		break;
	case ERHIMemoryUsage::GpuOnly:
	default:
		AllocationInfo = MakeDeviceLocalAllocation();
		break;
	}

	VkBuffer          Buffer          = VK_NULL_HANDLE;
	VmaAllocation     Allocation      = VK_NULL_HANDLE;
	VmaAllocationInfo AllocationDetails{};
	const VkResult Result = vmaCreateBuffer(Allocator, &BufferInfo, &AllocationInfo, &Buffer,
		&Allocation, &AllocationDetails);
	if (Result != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "vmaCreateBuffer(size={}) failed: {}", Desc.SizeBytes,
			static_cast<int>(Result));
		return {};
	}

	FVulkanBuffer Entry{};
	Entry.Buffer     = Buffer;
	Entry.Allocation = Allocation;
	Entry.MappedData = AllocationDetails.pMappedData;
	Entry.Size       = Desc.SizeBytes;
	Entry.Usage      = Desc.Usage;
	Entry.Memory     = Desc.Memory;
	if (bDeviceAddress)
	{
		VkBufferDeviceAddressInfo AddressInfo{};
		AddressInfo.sType  = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
		AddressInfo.buffer = Buffer;
		Entry.DeviceAddress = vkGetBufferDeviceAddress(Device, &AddressInfo);
	}
	return Buffers.Add(Entry);
}

std::uint64_t FVulkanResourceManager::GetBufferDeviceAddress(FRHIBufferHandle Handle) const noexcept
{
	FVulkanBuffer Entry;
	if (!Buffers.Get(Handle, Entry))
	{
		return 0;
	}
	return Entry.DeviceAddress;
}

bool FVulkanResourceManager::DestroyBuffer(FRHIBufferHandle Handle)
{
	FVulkanBuffer Entry;
	if (!Buffers.Remove(Handle, Entry))
	{
		MAHO_LOG_WARN("RHI.Resources", "DestroyBuffer ignored a stale handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}

	FDeferredDelete Delete{};
	Delete.Type   = EDeferredType::Buffer;
	Delete.Buffer = Entry;
	PushDeferred(std::move(Delete));
	return true;
}

bool FVulkanResourceManager::SubmitTransfer(const VkSubmitInfo& Submit, VkBuffer Staging,
	VmaAllocation Allocation)
{
	if (Context->GetFault() != ERHIDeviceFault::None || !UploadFence)
	{
		return false;
	}
	if (!Context->CheckExecution(vkResetFences(Device, 1, &UploadFence))
		|| !Context->CheckExecution(vkQueueSubmit(Context->GetGraphicsQueue(), 1, &Submit, UploadFence)))
	{
		return false;
	}
	if (!Context->CheckExecution(vkWaitForFences(Device, 1, &UploadFence, VK_TRUE, UINT64_MAX)))
	{
		PendingStaging = Staging;
		PendingAllocation = Allocation;
		return false;
	}
	return true;
}

bool FVulkanResourceManager::CopyThroughStaging(FVulkanBuffer& Destination,
	std::span<const std::byte> Data, std::uint64_t DestinationOffset)
{
	if (Data.empty() || Destination.Buffer == VK_NULL_HANDLE || UploadCommandPool == VK_NULL_HANDLE)
	{
		return false;
	}
	// G1 ("steady state never synchronizes"): this path stages through host-visible memory, submits and
	// WAITS a fence, so it is exactly the stall a per-frame writer must avoid. Counted here so a
	// regression can prove the counter does not move across a steady-state frame window.
	BlockingUploadCounter.fetch_add(1, std::memory_order_relaxed);
	if (DestinationOffset + Data.size() > Destination.Size)
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadBuffer overflow ({} + {} > {})",
			DestinationOffset, Data.size(), Destination.Size);
		return false;
	}

	VkBufferCreateInfo StagingInfo{};
	StagingInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	StagingInfo.size        = Data.size();
	StagingInfo.usage       = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
	StagingInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

	const VmaAllocationCreateInfo StagingAllocationInfo = MakeHostVisibleAllocation(true);
	VkBuffer                      Staging               = VK_NULL_HANDLE;
	VmaAllocation                 StagingAllocation     = VK_NULL_HANDLE;
	VmaAllocationInfo             StagingDetails{};
	if (vmaCreateBuffer(Allocator, &StagingInfo, &StagingAllocationInfo, &Staging,
			&StagingAllocation, &StagingDetails) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "staging buffer allocation ({}) failed", Data.size());
		return false;
	}

	bool bSucceeded = false;
	if (StagingDetails.pMappedData != nullptr)
	{
		std::memcpy(StagingDetails.pMappedData, Data.data(), Data.size());
		vmaFlushAllocation(Allocator, StagingAllocation, 0, Data.size());

		VkCommandBufferAllocateInfo CommandAllocateInfo{};
		CommandAllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		CommandAllocateInfo.commandPool        = UploadCommandPool;
		CommandAllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		CommandAllocateInfo.commandBufferCount = 1;

		VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
		if (vkAllocateCommandBuffers(Device, &CommandAllocateInfo, &CommandBuffer) == VK_SUCCESS)
		{
			VkCommandBufferBeginInfo BeginInfo{};
			BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
			BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

			if (vkBeginCommandBuffer(CommandBuffer, &BeginInfo) == VK_SUCCESS)
			{
				VkBufferCopy Region{};
				Region.srcOffset = 0;
				Region.dstOffset = DestinationOffset;
				Region.size      = Data.size();
				vkCmdCopyBuffer(CommandBuffer, Staging, Destination.Buffer, 1, &Region);

				if (vkEndCommandBuffer(CommandBuffer) == VK_SUCCESS)
				{

					VkSubmitInfo SubmitInfo{};
					SubmitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
					SubmitInfo.commandBufferCount = 1;
					SubmitInfo.pCommandBuffers    = &CommandBuffer;

					if (SubmitTransfer(SubmitInfo, Staging, StagingAllocation))
					{
						bSucceeded = true;
					}
				}
			}
			if (PendingStaging == Staging)
			{
				return false;
			}
			vkFreeCommandBuffers(Device, UploadCommandPool, 1, &CommandBuffer);
		}
	}

	vmaDestroyBuffer(Allocator, Staging, StagingAllocation);

	if (!bSucceeded)
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadBuffer staging copy failed");
	}
	return bSucceeded;
}

bool FVulkanResourceManager::UploadBuffer(FRHIBufferHandle Handle, std::span<const std::byte> Data,
	std::uint64_t DestinationOffset)
{
	FVulkanBuffer Entry;
	if (!Buffers.Get(Handle, Entry))
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadBuffer on an invalid buffer handle");
		return false;
	}
	if (Data.empty())
	{
		return true;
	}

	if (Entry.Memory == ERHIMemoryUsage::CpuToGpu)
	{
		if (Entry.MappedData == nullptr)
		{
			MAHO_LOG_ERROR("RHI.Resources", "UploadBuffer requires a persistently mapped allocation");
			return false;
		}
		if (DestinationOffset + Data.size() > Entry.Size)
		{
			MAHO_LOG_ERROR("RHI.Resources", "UploadBuffer overflow ({} + {} > {})",
				DestinationOffset, Data.size(), Entry.Size);
			return false;
		}
		auto* Destination = static_cast<std::byte*>(Entry.MappedData) + DestinationOffset;
		std::memcpy(Destination, Data.data(), Data.size());
		vmaFlushAllocation(Allocator, Entry.Allocation, DestinationOffset, Data.size());
		return true;
	}

	return CopyThroughStaging(Entry, Data, DestinationOffset);
}

bool FVulkanResourceManager::CopyBackThroughStaging(const FVulkanBuffer& Source,
	std::span<std::byte> OutData, std::uint64_t SourceOffset)
{
	if (OutData.empty() || Source.Buffer == VK_NULL_HANDLE || UploadCommandPool == VK_NULL_HANDLE)
	{
		return false;
	}
	// G1 companion: a staging readback waits for the device, so it must never happen in a steady-state
	// frame (statistics belong on a delayed counter history, not on a stall).
	BlockingReadbackCounter.fetch_add(1, std::memory_order_relaxed);

	VkBufferCreateInfo StagingInfo{};
	StagingInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	StagingInfo.size        = OutData.size();
	StagingInfo.usage       = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	StagingInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

	const VmaAllocationCreateInfo StagingAllocationInfo = MakeHostVisibleAllocation(false);
	VkBuffer                      Staging               = VK_NULL_HANDLE;
	VmaAllocation                 StagingAllocation     = VK_NULL_HANDLE;
	VmaAllocationInfo             StagingDetails{};
	if (vmaCreateBuffer(Allocator, &StagingInfo, &StagingAllocationInfo, &Staging, &StagingAllocation,
			&StagingDetails) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "readback staging allocation ({}) failed", OutData.size());
		return false;
	}

	bool bSucceeded = false;
	if (StagingDetails.pMappedData != nullptr)
	{
		VkCommandBufferAllocateInfo CommandAllocateInfo{};
		CommandAllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		CommandAllocateInfo.commandPool        = UploadCommandPool;
		CommandAllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		CommandAllocateInfo.commandBufferCount = 1;

		VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
		if (vkAllocateCommandBuffers(Device, &CommandAllocateInfo, &CommandBuffer) == VK_SUCCESS)
		{
			VkCommandBufferBeginInfo BeginInfo{};
			BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
			BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

			if (vkBeginCommandBuffer(CommandBuffer, &BeginInfo) == VK_SUCCESS)
			{
				VkBufferCopy Region{};
				Region.srcOffset = SourceOffset;
				Region.dstOffset = 0;
				Region.size      = OutData.size();
				vkCmdCopyBuffer(CommandBuffer, Source.Buffer, Staging, 1, &Region);

				if (vkEndCommandBuffer(CommandBuffer) == VK_SUCCESS)
				{

					VkSubmitInfo SubmitInfo{};
					SubmitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
					SubmitInfo.commandBufferCount = 1;
					SubmitInfo.pCommandBuffers    = &CommandBuffer;

					if (SubmitTransfer(SubmitInfo, Staging, StagingAllocation))
					{
						vmaInvalidateAllocation(Allocator, StagingAllocation, 0, OutData.size());
						std::memcpy(OutData.data(), StagingDetails.pMappedData, OutData.size());
						bSucceeded = true;
					}
				}
			}
			if (PendingStaging == Staging)
			{
				return false;
			}
			vkFreeCommandBuffers(Device, UploadCommandPool, 1, &CommandBuffer);
		}
	}

	vmaDestroyBuffer(Allocator, Staging, StagingAllocation);

	if (!bSucceeded)
	{
		MAHO_LOG_ERROR("RHI.Resources", "ReadbackBuffer staging copy failed");
	}
	return bSucceeded;
}

bool FVulkanResourceManager::ReadbackBuffer(FRHIBufferHandle Handle, std::span<std::byte> OutData,
	std::uint64_t SourceOffset)
{
	FVulkanBuffer Entry;
	if (!Buffers.Get(Handle, Entry))
	{
		MAHO_LOG_ERROR("RHI.Resources", "ReadbackBuffer on an invalid buffer handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}
	if (OutData.empty())
	{
		return true;
	}
	if (SourceOffset + OutData.size() > Entry.Size)
	{
		MAHO_LOG_ERROR("RHI.Resources", "ReadbackBuffer overflow ({} + {} > {})", SourceOffset,
			OutData.size(), Entry.Size);
		return false;
	}

	// A host-visible readback buffer (`GpuToCpu`, or a `CpuToGpu` ring) is persistently mapped: the only
	// thing needed is to make the GPU's writes visible to the CPU, i.e. invalidate the allocation range.
	if (Entry.MappedData != nullptr)
	{
		vmaInvalidateAllocation(Allocator, Entry.Allocation, SourceOffset, OutData.size());
		std::memcpy(OutData.data(), static_cast<const std::byte*>(Entry.MappedData) + SourceOffset,
			OutData.size());
		return true;
	}

	return CopyBackThroughStaging(Entry, OutData, SourceOffset);
}

bool FVulkanResourceManager::ReadbackTexture(FRHITextureHandle Handle, std::uint32_t& OutWidth,
	std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8, ERHITextureState CurrentState)
{
	OutWidth  = 0;
	OutHeight = 0;
	OutRgba8.clear();

	FVulkanTexture Entry;
	if (!Textures.Get(Handle, Entry))
	{
		MAHO_LOG_ERROR("RHI.Resources", "ReadbackTexture on an invalid texture handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}
	if (Entry.Image == VK_NULL_HANDLE || Entry.Width == 0 || Entry.Height == 0
		|| UploadCommandPool == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.Resources", "ReadbackTexture rejected an empty texture / missing pool");
		return false;
	}

	// Only the tightly packed 4-byte colour formats are capturable: the whole point of this call is an
	// RGBA8 image a human or a multimodal model can look at, and a depth / half-float / single-channel
	// image is not one. The check is an EXPLICIT format list (`R32_SFloat` and `R16G16_SFloat` are also
	// 4 bytes per pixel, so a bytes-per-pixel test would wrongly accept them).
	if (!IsCapturableRgba8Format(Entry.Format))
	{
		MAHO_LOG_ERROR("RHI.Resources", "ReadbackTexture rejected format {} (RGBA8 / BGRA8 only)",
			static_cast<int>(Entry.Format));
		return false;
	}
	if (!HasFlag(Entry.Usage, ERHITextureUsage::TransferSrc))
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"ReadbackTexture rejected a texture without ERHITextureUsage::TransferSrc");
		return false;
	}

	// This copy is submitted on graphics after its producer and waited by its own fence.
	// Standalone compute producers must have completed before a graphics readback.
	BlockingReadbackCounter.fetch_add(1, std::memory_order_relaxed);

	const std::uint64_t ByteCount =
		static_cast<std::uint64_t>(Entry.Width) * Entry.Height * 4ull;

	// A `GpuToCpu` staging buffer: transfer-destination only, persistently mapped, host-visible.
	VkBufferCreateInfo StagingInfo{};
	StagingInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	StagingInfo.size        = ByteCount;
	StagingInfo.usage       = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	StagingInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

	const VmaAllocationCreateInfo StagingAllocationInfo = MakeHostVisibleAllocation(false);
	VkBuffer                      Staging               = VK_NULL_HANDLE;
	VmaAllocation                 StagingAllocation     = VK_NULL_HANDLE;
	VmaAllocationInfo             StagingDetails{};
	if (vmaCreateBuffer(Allocator, &StagingInfo, &StagingAllocationInfo, &Staging, &StagingAllocation,
			&StagingDetails) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "texture readback staging allocation ({}) failed", ByteCount);
		return false;
	}

	bool bSucceeded = false;
	if (StagingDetails.pMappedData != nullptr)
	{
		VkCommandBufferAllocateInfo CommandAllocateInfo{};
		CommandAllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		CommandAllocateInfo.commandPool        = UploadCommandPool;
		CommandAllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		CommandAllocateInfo.commandBufferCount = 1;

		VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
		if (vkAllocateCommandBuffers(Device, &CommandAllocateInfo, &CommandBuffer) == VK_SUCCESS)
		{
			VkCommandBufferBeginInfo BeginInfo{};
			BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
			BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

			if (vkBeginCommandBuffer(CommandBuffer, &BeginInfo) == VK_SUCCESS)
			{
				// The caller told us the layout the image is in RIGHT NOW. A render target that was just
				// presented is already `TransferSrc`, so the first barrier is skipped in the common case —
				// and when it is not skipped, recording `Current -> TransferSrc` twice would be an
				// invalid (mismatched) transition.
				const FVulkanDynamicFunctions* DynFns = (Context != nullptr) ? &Context->DynamicFunctions() : nullptr;
				if (CurrentState != ERHITextureState::TransferSrc)
				{
					(void)RecordImageBarrier(CommandBuffer, Entry.Image, Entry.Aspect, CurrentState,
						ERHITextureState::TransferSrc, 0, VK_REMAINING_MIP_LEVELS, 0,
						VK_REMAINING_ARRAY_LAYERS, false, DynFns);
				}

				VkBufferImageCopy Copy{};
				Copy.bufferOffset                    = 0;
				Copy.bufferRowLength                 = 0; // 0 == tightly packed rows of `extent.width`
				Copy.bufferImageHeight               = 0; // 0 == tightly packed `extent.height`
				Copy.imageSubresource.aspectMask     = Entry.Aspect;
				Copy.imageSubresource.mipLevel       = 0;
				Copy.imageSubresource.baseArrayLayer = 0;
				Copy.imageSubresource.layerCount     = 1;
				Copy.imageOffset                     = VkOffset3D{ 0, 0, 0 };
				Copy.imageExtent                     = VkExtent3D{ Entry.Width, Entry.Height, 1 };
				vkCmdCopyImageToBuffer(CommandBuffer, Entry.Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
					Staging, 1, &Copy);

				// Restore the caller's layout: a capture must leave the render graph's state tracking
				// exactly as it found it, or the NEXT frame's own barrier would be a mismatched transition.
				if (CurrentState != ERHITextureState::TransferSrc)
				{
					(void)RecordImageBarrier(CommandBuffer, Entry.Image, Entry.Aspect,
						ERHITextureState::TransferSrc, CurrentState, 0, VK_REMAINING_MIP_LEVELS, 0,
						VK_REMAINING_ARRAY_LAYERS, false, DynFns);
				}

				if (vkEndCommandBuffer(CommandBuffer) == VK_SUCCESS)
				{

					VkSubmitInfo SubmitInfo{};
					SubmitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
					SubmitInfo.commandBufferCount = 1;
					SubmitInfo.pCommandBuffers    = &CommandBuffer;

					if (SubmitTransfer(SubmitInfo, Staging, StagingAllocation))
					{
						vmaInvalidateAllocation(Allocator, StagingAllocation, 0, ByteCount);

						OutRgba8.resize(static_cast<std::size_t>(ByteCount));
						std::memcpy(OutRgba8.data(), StagingDetails.pMappedData,
							static_cast<std::size_t>(ByteCount));

						// `BGRA -> RGBA`: the swapchain (and therefore a presented composite target) is
						// usually B8G8R8A8, and a PNG written straight out of it would have red and blue
						// exchanged. Rows are copied verbatim into `R8G8B8A8`, which needs no swap.
						if (Entry.Format == ERHIFormat::B8G8R8A8_UNorm
							|| Entry.Format == ERHIFormat::B8G8R8A8_SRGB)
						{
							for (std::size_t Offset = 0; Offset + 4u <= OutRgba8.size(); Offset += 4u)
							{
								const std::byte Blue  = OutRgba8[Offset + 0u];
								const std::byte Red   = OutRgba8[Offset + 2u];
								OutRgba8[Offset + 0u] = Red;
								OutRgba8[Offset + 2u] = Blue;
							}
						}

						OutWidth   = Entry.Width;
						OutHeight  = Entry.Height;
						bSucceeded = true;
					}
				}
			}
			if (PendingStaging == Staging)
			{
				return false;
			}
			vkFreeCommandBuffers(Device, UploadCommandPool, 1, &CommandBuffer);
		}
	}

	vmaDestroyBuffer(Allocator, Staging, StagingAllocation);

	if (!bSucceeded)
	{
		OutRgba8.clear();
		MAHO_LOG_ERROR("RHI.Resources", "ReadbackTexture staging copy failed ({}x{})", Entry.Width,
			Entry.Height);
	}
	return bSucceeded;
}

FRHITextureHandle FVulkanResourceManager::CreateTexture(const FRHITextureDesc& Desc)
{
	return CreateAliasedTexture({}, 0, Desc);
}

FRHIMemoryRequirements FVulkanResourceManager::GetTextureMemoryRequirements(const FRHITextureDesc& Desc)
{
	FRHIMemoryRequirements Out{};
	if (Device == VK_NULL_HANDLE || !Context || !IsValidTexture(Desc, Context->Capabilities()))
	{
		return Out;
	}

	const bool b3D      = Desc.Dimension == ERHITextureDimension::Texture3D;
	const bool bCube    = Desc.Dimension == ERHITextureDimension::TextureCube;
	const bool b2DArray = Desc.Dimension == ERHITextureDimension::Texture2DArray;
	const VkFormat Format = ToVkFormat(Desc.Format);
	if (Format == VK_FORMAT_UNDEFINED)
	{
		return Out;
	}

	const std::uint32_t ArrayLayers = bCube ? 6u
		: (b2DArray ? Desc.ArrayLayers : 1u);

	VkImageCreateInfo ImageInfo{};
	ImageInfo.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ImageInfo.imageType     = b3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
	ImageInfo.format        = Format;
	ImageInfo.extent        = VkExtent3D{ Desc.Width, Desc.Height, b3D ? Desc.Depth : 1u };
	ImageInfo.mipLevels     = Desc.MipLevels;
	ImageInfo.arrayLayers   = ArrayLayers;
	ImageInfo.samples       = ToVkSampleCount(Desc.SampleCount);
	ImageInfo.tiling        = VK_IMAGE_TILING_OPTIMAL;
	ImageInfo.usage         = ToVkImageUsage(Desc.Usage);
	ImageInfo.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
	std::array<std::uint32_t, 2> SharedFamilies{};
	const bool bComputeCapableUse = !HasFlag(Desc.Usage, ERHITextureUsage::ColorAttachment)
		&& !HasFlag(Desc.Usage, ERHITextureUsage::DepthStencilAttachment);
	const std::uint32_t SharedFamilyCount = GetSharedQueueFamilies(SharedFamilies, bComputeCapableUse);
	if (SharedFamilyCount > 1)
	{
		ImageInfo.sharingMode           = VK_SHARING_MODE_CONCURRENT;
		ImageInfo.queueFamilyIndexCount = SharedFamilyCount;
		ImageInfo.pQueueFamilyIndices   = SharedFamilies.data();
	}
	ImageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	ImageInfo.flags         = bCube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0u;

	VkImage Probe = VK_NULL_HANDLE;
	if (vkCreateImage(Device, &ImageInfo, nullptr, &Probe) != VK_SUCCESS)
	{
		return Out;
	}
	VkMemoryRequirements Reqs{};
	vkGetImageMemoryRequirements(Device, Probe, &Reqs);
	vkDestroyImage(Device, Probe, nullptr);

	Out.SizeBytes      = Reqs.size;
	Out.Alignment      = (std::max)(std::uint64_t{ 1 }, static_cast<std::uint64_t>(Reqs.alignment));
	Out.MemoryTypeBits = Reqs.memoryTypeBits;
	return Out;
}

FRHIMemoryRequirements FVulkanResourceManager::GetBufferMemoryRequirements(const FRHIBufferDesc& Desc)
{
	FRHIMemoryRequirements Out{};
	if (Device == VK_NULL_HANDLE || !IsValidBuffer(Desc))
	{
		return Out;
	}

	VkBufferCreateInfo BufferInfo{};
	BufferInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	BufferInfo.size        = Desc.SizeBytes;
	const bool bDeviceAddress = (Context != nullptr) && Context->Capabilities().bBufferDeviceAddress;
	BufferInfo.usage       = ToVkBufferUsage(Desc.Usage);
	if (bDeviceAddress)
	{
		BufferInfo.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
	}
	BufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	std::array<std::uint32_t, 2> SharedFamilies{};
	const std::uint32_t SharedFamilyCount = GetSharedQueueFamilies(SharedFamilies, true);
	if (SharedFamilyCount > 1)
	{
		BufferInfo.sharingMode           = VK_SHARING_MODE_CONCURRENT;
		BufferInfo.queueFamilyIndexCount = SharedFamilyCount;
		BufferInfo.pQueueFamilyIndices   = SharedFamilies.data();
	}

	VkBuffer Probe = VK_NULL_HANDLE;
	if (vkCreateBuffer(Device, &BufferInfo, nullptr, &Probe) != VK_SUCCESS)
	{
		return Out;
	}
	VkMemoryRequirements Reqs{};
	vkGetBufferMemoryRequirements(Device, Probe, &Reqs);
	vkDestroyBuffer(Device, Probe, nullptr);

	Out.SizeBytes      = Reqs.size;
	Out.Alignment      = (std::max)(std::uint64_t{ 1 }, static_cast<std::uint64_t>(Reqs.alignment));
	Out.MemoryTypeBits = Reqs.memoryTypeBits;
	return Out;
}

FRHIAliasingHeapHandle FVulkanResourceManager::CreateAliasingHeap(std::uint64_t SizeBytes,
	std::uint32_t MemoryTypeBits)
{
	if (Device == VK_NULL_HANDLE || Allocator == VK_NULL_HANDLE || SizeBytes == 0 || MemoryTypeBits == 0)
	{
		return {};
	}

	VkMemoryRequirements Reqs{};
	Reqs.size           = SizeBytes;
	Reqs.alignment      = 65536; // conservative 64 KiB heap alignment covers all GPU images/buffers
	Reqs.memoryTypeBits = MemoryTypeBits;

	// `vmaAllocateMemory` (raw heap allocation, without a VkBuffer/VkImage) does not accept
	// `VMA_MEMORY_USAGE_AUTO*`; use explicit `VMA_MEMORY_USAGE_UNKNOWN` + `DEVICE_LOCAL` flags.
	VmaAllocationCreateInfo AllocInfo{};
	AllocInfo.usage         = VMA_MEMORY_USAGE_UNKNOWN;
	AllocInfo.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
	AllocInfo.flags         = VMA_ALLOCATION_CREATE_CAN_ALIAS_BIT;

	VmaAllocation     Allocation = VK_NULL_HANDLE;
	VmaAllocationInfo Info{};
	VkResult          Result = vmaAllocateMemory(Allocator, &Reqs, &AllocInfo, &Allocation, &Info);
	if (Result != VK_SUCCESS)
	{
		// Fallback on integrated/software GPUs where a heap type may omit DEVICE_LOCAL
		AllocInfo.requiredFlags  = 0;
		AllocInfo.preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
		Result = vmaAllocateMemory(Allocator, &Reqs, &AllocInfo, &Allocation, &Info);
	}
	if (Result != VK_SUCCESS || Allocation == VK_NULL_HANDLE || Info.deviceMemory == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.Resources", "CreateAliasingHeap(size={}, typeBits=0x{:x}) failed: {}",
			SizeBytes, MemoryTypeBits, static_cast<int>(Result));
		return {};
	}

	FVulkanAliasingHeap Entry{};
	Entry.Allocation           = Allocation;
	Entry.Memory               = Info.deviceMemory;
	Entry.BaseOffset           = Info.offset;
	Entry.SizeBytes            = SizeBytes;
	Entry.MemoryTypeBits       = MemoryTypeBits;
	Entry.ActualMemoryTypeMask = (Info.memoryType < 32u) ? (1u << Info.memoryType) : 0u;
	return AliasingHeaps.Add(Entry);
}

std::uint32_t FVulkanResourceManager::GetAliasingHeapMemoryTypeMask(
	FRHIAliasingHeapHandle Heap) const noexcept
{
	FVulkanAliasingHeap Entry;
	if (!Heap.IsValid() || !AliasingHeaps.Get(Heap, Entry))
	{
		return 0u;
	}
	return Entry.ActualMemoryTypeMask;
}

bool FVulkanResourceManager::DestroyAliasingHeap(FRHIAliasingHeapHandle Handle)
{
	FVulkanAliasingHeap Entry;
	if (!AliasingHeaps.Remove(Handle, Entry))
	{
		return false;
	}
	FDeferredDelete Delete{};
	Delete.Type         = EDeferredType::AliasingHeap;
	Delete.AliasingHeap = Entry;
	PushDeferred(std::move(Delete));
	return true;
}

FRHIBufferHandle FVulkanResourceManager::CreateAliasedBuffer(FRHIAliasingHeapHandle Heap,
	std::uint64_t HeapOffset, const FRHIBufferDesc& Desc)
{
	if (!Heap.IsValid())
	{
		return CreateBuffer(Desc);
	}
	if (Device == VK_NULL_HANDLE || Allocator == VK_NULL_HANDLE || !IsValidBuffer(Desc)
		|| Desc.Memory != ERHIMemoryUsage::GpuOnly)
	{
		return {};
	}

	FVulkanAliasingHeap HeapEntry;
	if (!AliasingHeaps.Get(Heap, HeapEntry) || HeapEntry.Allocation == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.Resources", "CreateAliasedBuffer got stale aliasing heap ({}/{})",
			Heap.Index, Heap.Generation);
		return {};
	}

	VkBufferCreateInfo BufferInfo{};
	BufferInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	BufferInfo.size        = Desc.SizeBytes;
	const bool bDeviceAddress = (Context != nullptr) && Context->Capabilities().bBufferDeviceAddress;
	BufferInfo.usage       = ToVkBufferUsage(Desc.Usage);
	if (bDeviceAddress)
	{
		BufferInfo.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
	}
	BufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	std::array<std::uint32_t, 2> SharedFamilies{};
	const std::uint32_t SharedFamilyCount = GetSharedQueueFamilies(SharedFamilies, true);
	if (SharedFamilyCount > 1)
	{
		BufferInfo.sharingMode           = VK_SHARING_MODE_CONCURRENT;
		BufferInfo.queueFamilyIndexCount = SharedFamilyCount;
		BufferInfo.pQueueFamilyIndices   = SharedFamilies.data();
	}

	VkBuffer Buffer = VK_NULL_HANDLE;
	if (vkCreateBuffer(Device, &BufferInfo, nullptr, &Buffer) != VK_SUCCESS)
	{
		return {};
	}

	VkMemoryRequirements Reqs{};
	vkGetBufferMemoryRequirements(Device, Buffer, &Reqs);
	if (HeapOffset + Reqs.size > HeapEntry.SizeBytes
		|| (Reqs.alignment > 0 && (HeapOffset % Reqs.alignment) != 0))
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"CreateAliasedBuffer offset/size invalid (offset={}, req={}, align={}, heap={})",
			HeapOffset, Reqs.size, Reqs.alignment, HeapEntry.SizeBytes);
		vkDestroyBuffer(Device, Buffer, nullptr);
		return {};
	}

	const VkResult BindResult = vmaBindBufferMemory2(Allocator, HeapEntry.Allocation,
		static_cast<VkDeviceSize>(HeapOffset), Buffer, nullptr);
	if (BindResult != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "vmaBindBufferMemory2 failed: {}", static_cast<int>(BindResult));
		vkDestroyBuffer(Device, Buffer, nullptr);
		return {};
	}

	FVulkanBuffer Entry{};
	Entry.Buffer     = Buffer;
	Entry.Allocation = VK_NULL_HANDLE;
	Entry.MappedData = nullptr;
	Entry.Size       = Desc.SizeBytes;
	Entry.Usage      = Desc.Usage;
	Entry.Memory     = ERHIMemoryUsage::GpuOnly;
	Entry.bAliased   = true;
	if (bDeviceAddress)
	{
		VkBufferDeviceAddressInfo AddressInfo{};
		AddressInfo.sType  = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
		AddressInfo.buffer = Buffer;
		Entry.DeviceAddress = vkGetBufferDeviceAddress(Device, &AddressInfo);
	}
	return Buffers.Add(Entry);
}

FRHITextureHandle FVulkanResourceManager::CreateAliasedTexture(FRHIAliasingHeapHandle Heap,
	std::uint64_t HeapOffset, const FRHITextureDesc& Desc)
{
	if (Device == VK_NULL_HANDLE || !Context || !IsValidTexture(Desc, Context->Capabilities()))
	{
		MAHO_LOG_ERROR("RHI.Resources", "CreateTexture rejected unsupported or invalid descriptor ({}x{})", Desc.Width, Desc.Height);
		return {};
	}

	const bool b3D      = Desc.Dimension == ERHITextureDimension::Texture3D;
	const bool bCube    = Desc.Dimension == ERHITextureDimension::TextureCube;
	const bool b2DArray = Desc.Dimension == ERHITextureDimension::Texture2DArray;
	const std::uint32_t ArrayLayers = bCube ? 6u : (b2DArray ? Desc.ArrayLayers : 1u);
	const VkFormat Format = ToVkFormat(Desc.Format);

	VkImageCreateInfo ImageInfo{};
	ImageInfo.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ImageInfo.imageType     = b3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
	ImageInfo.format        = Format;
	ImageInfo.extent        = VkExtent3D{ Desc.Width, Desc.Height, b3D ? Desc.Depth : 1u };
	ImageInfo.mipLevels     = Desc.MipLevels;
	ImageInfo.arrayLayers   = ArrayLayers;
	ImageInfo.samples       = ToVkSampleCount(Desc.SampleCount);
	ImageInfo.tiling        = VK_IMAGE_TILING_OPTIMAL;
	ImageInfo.usage         = ToVkImageUsage(Desc.Usage);
	ImageInfo.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
	std::array<std::uint32_t, 2> SharedFamilies{};
	const bool bComputeCapableUse = !HasFlag(Desc.Usage, ERHITextureUsage::ColorAttachment)
		&& !HasFlag(Desc.Usage, ERHITextureUsage::DepthStencilAttachment);
	const std::uint32_t SharedFamilyCount = GetSharedQueueFamilies(SharedFamilies, bComputeCapableUse);
	if (SharedFamilyCount > 1)
	{
		ImageInfo.sharingMode           = VK_SHARING_MODE_CONCURRENT;
		ImageInfo.queueFamilyIndexCount = SharedFamilyCount;
		ImageInfo.pQueueFamilyIndices   = SharedFamilies.data();
	}
	ImageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	ImageInfo.flags         = bCube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0u;

	VkImage       Image      = VK_NULL_HANDLE;
	VmaAllocation Allocation = VK_NULL_HANDLE;
	bool          bAliased   = false;
	if (Heap.IsValid())
	{
		FVulkanAliasingHeap HeapEntry;
		if (!AliasingHeaps.Get(Heap, HeapEntry) || HeapEntry.Allocation == VK_NULL_HANDLE)
		{
			MAHO_LOG_ERROR("RHI.Resources", "CreateAliasedTexture got stale aliasing heap ({}/{})",
				Heap.Index, Heap.Generation);
			return {};
		}
		if (vkCreateImage(Device, &ImageInfo, nullptr, &Image) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.Resources", "vkCreateImage(aliased {}x{}) failed", Desc.Width, Desc.Height);
			return {};
		}
		VkMemoryRequirements Reqs{};
		vkGetImageMemoryRequirements(Device, Image, &Reqs);
		if (HeapOffset + Reqs.size > HeapEntry.SizeBytes
			|| (Reqs.alignment > 0 && (HeapOffset % Reqs.alignment) != 0))
		{
			MAHO_LOG_ERROR("RHI.Resources",
				"CreateAliasedTexture offset/size invalid (offset={}, req={}, align={}, heap={})",
				HeapOffset, Reqs.size, Reqs.alignment, HeapEntry.SizeBytes);
			vkDestroyImage(Device, Image, nullptr);
			return {};
		}
		const VkResult BindResult = vmaBindImageMemory2(Allocator, HeapEntry.Allocation,
			static_cast<VkDeviceSize>(HeapOffset), Image, nullptr);
		if (BindResult != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.Resources", "vmaBindImageMemory2 failed: {}", static_cast<int>(BindResult));
			vkDestroyImage(Device, Image, nullptr);
			return {};
		}
		bAliased = true;
	}
	else
	{
		VmaAllocationCreateInfo AllocationInfo = MakeDeviceLocalAllocation();
		const bool bWantLazilyAllocated = ((ImageInfo.usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) != 0)
			&& (Context != nullptr) && Context->Capabilities().bSupportsLazilyAllocatedMemory;
		VkResult Result = VK_ERROR_INITIALIZATION_FAILED;
		if (bWantLazilyAllocated)
		{
			VmaAllocationCreateInfo LazyInfo{};
			LazyInfo.usage          = VMA_MEMORY_USAGE_GPU_LAZILY_ALLOCATED;
			LazyInfo.preferredFlags = VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
			Result = vmaCreateImage(Allocator, &ImageInfo, &LazyInfo, &Image, &Allocation, nullptr);
		}
		if (Result != VK_SUCCESS)
		{
			Result = vmaCreateImage(Allocator, &ImageInfo, &AllocationInfo, &Image, &Allocation, nullptr);
		}
		if (Result != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.Resources", "vmaCreateImage({}x{}, format={}) failed: {}",
				Desc.Width, Desc.Height, static_cast<int>(Format), static_cast<int>(Result));
			return {};
		}
	}

	const auto DestroyCreatedImage = [this, Image, Allocation, bAliased]()
	{
		if (bAliased)
		{
			vkDestroyImage(Device, Image, nullptr);
		}
		else
		{
			vmaDestroyImage(Allocator, Image, Allocation);
		}
	};

	const VkImageAspectFlags Aspect = GetAspectFlags(Desc.Format);

	const bool bNeedsView = HasFlag(Desc.Usage, ERHITextureUsage::ColorAttachment)
		|| HasFlag(Desc.Usage, ERHITextureUsage::DepthStencilAttachment)
		|| HasFlag(Desc.Usage, ERHITextureUsage::Sampled)
		|| HasFlag(Desc.Usage, ERHITextureUsage::Storage);

	const VkImageViewType MainViewType = b3D ? VK_IMAGE_VIEW_TYPE_3D
		: (bCube ? VK_IMAGE_VIEW_TYPE_CUBE
			: (b2DArray ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D));

	VkImageView View        = VK_NULL_HANDLE;
	VkImageView SampledView = VK_NULL_HANDLE;
	if (bNeedsView)
	{
		VkImageViewCreateInfo ViewInfo{};
		ViewInfo.sType                           = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		ViewInfo.image                           = Image;
		ViewInfo.viewType                        = MainViewType;
		ViewInfo.format                          = Format;
		ViewInfo.components                      = VkComponentMapping{
			VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
			VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
		ViewInfo.subresourceRange.aspectMask     = Aspect;
		ViewInfo.subresourceRange.baseMipLevel   = 0;
		ViewInfo.subresourceRange.levelCount     = ImageInfo.mipLevels;
		ViewInfo.subresourceRange.baseArrayLayer = 0;
		ViewInfo.subresourceRange.layerCount     = ArrayLayers;

		if (vkCreateImageView(Device, &ViewInfo, nullptr, &View) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.Resources", "vkCreateImageView for {}x{} texture failed",
				Desc.Width, Desc.Height);
			DestroyCreatedImage();
			return {};
		}

		// Sampling a combined depth-stencil image (e.g. D24_UNorm_S8_UInt) in a shader requires a
		// depth-only aspect mask on the sampled VkImageView (Vulkan spec forbids BOTH depth+stencil
		// aspects in a sampled image descriptor).
		if (HasStencilAspect(Desc.Format) && HasFlag(Desc.Usage, ERHITextureUsage::Sampled))
		{
			VkImageViewCreateInfo DepthViewInfo          = ViewInfo;
			DepthViewInfo.subresourceRange.aspectMask    = VK_IMAGE_ASPECT_DEPTH_BIT;
			if (vkCreateImageView(Device, &DepthViewInfo, nullptr, &SampledView) != VK_SUCCESS)
			{
				MAHO_LOG_ERROR("RHI.Resources", "vkCreateImageView(depth sampled) failed");
				vkDestroyImageView(Device, View, nullptr);
				DestroyCreatedImage();
				return {};
			}
		}
	}

	FVulkanTexture Entry{};
	Entry.Image       = Image;
	Entry.View        = View;
	Entry.SampledView = SampledView;
	Entry.Allocation  = Allocation;
	Entry.Width       = Desc.Width;
	Entry.Height      = Desc.Height;
	Entry.Depth       = b3D ? Desc.Depth : 1u;
	Entry.ArrayLayers = ArrayLayers;
	Entry.Dimension   = Desc.Dimension;
	Entry.MipLevels   = ImageInfo.mipLevels;
	Entry.Format      = Desc.Format;
	Entry.VkFormat    = Format;
	Entry.Aspect      = Aspect;
	Entry.Usage       = Desc.Usage;
	Entry.SampleCount = Desc.SampleCount;
	Entry.bAliased    = bAliased;

	const auto CleanupOnError = [this, &Entry, DestroyCreatedImage]()
	{
		if (Entry.AttachmentSubViews)
		{
			for (VkImageView Sub : Entry.AttachmentSubViews->Views)
			{
				if (Sub != VK_NULL_HANDLE)
				{
					vkDestroyImageView(Device, Sub, nullptr);
				}
			}
			Entry.AttachmentSubViews.reset();
		}
		if (Entry.StorageMipViews)
		{
			for (std::uint32_t M = 0; M < Entry.StorageMipViews->Count; ++M)
			{
				if (Entry.StorageMipViews->Views[M] != VK_NULL_HANDLE)
				{
					vkDestroyImageView(Device, Entry.StorageMipViews->Views[M], nullptr);
				}
			}
			Entry.StorageMipViews.reset();
		}
		if (Entry.SampledView != VK_NULL_HANDLE)
		{
			vkDestroyImageView(Device, Entry.SampledView, nullptr);
		}
		if (Entry.View != VK_NULL_HANDLE)
		{
			vkDestroyImageView(Device, Entry.View, nullptr);
		}
		DestroyCreatedImage();
	};

	const bool bNeedsStorageViews = HasFlag(Desc.Usage, ERHITextureUsage::Storage)
		&& (ImageInfo.mipLevels > 1 || bCube || b2DArray) && View != VK_NULL_HANDLE;
	if (bNeedsStorageViews)
	{
		auto MipViews = std::make_shared<FVulkanStorageMipViews>();
		for (std::uint32_t Mip = 0; Mip < ImageInfo.mipLevels; ++Mip)
		{
			VkImageViewCreateInfo MipViewInfo{};
			MipViewInfo.sType                           = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
			MipViewInfo.image                           = Image;
			MipViewInfo.viewType                        = b3D ? VK_IMAGE_VIEW_TYPE_3D
				: ((bCube || b2DArray) ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
			MipViewInfo.format                          = Format;
			MipViewInfo.components                      = VkComponentMapping{
				VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
				VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
			MipViewInfo.subresourceRange.aspectMask     = Aspect;
			MipViewInfo.subresourceRange.baseMipLevel   = Mip;
			MipViewInfo.subresourceRange.levelCount     = 1;
			MipViewInfo.subresourceRange.baseArrayLayer = 0;
			MipViewInfo.subresourceRange.layerCount     = ArrayLayers;

			if (vkCreateImageView(Device, &MipViewInfo, nullptr, &MipViews->Views[Mip]) != VK_SUCCESS)
			{
				MAHO_LOG_ERROR("RHI.Resources", "vkCreateImageView for storage mip {} of {}x{} failed",
					Mip, Desc.Width, Desc.Height);
				Entry.StorageMipViews = std::move(MipViews);
				CleanupOnError();
				return {};
			}
			++MipViews->Count;
		}
		Entry.StorageMipViews = std::move(MipViews);
	}

	// Per-(Mip, Layer) 2D attachment views enable rendering directly to any CSM array slice, cubemap
	// face, or specific mip level (without mutating descriptor pools or locking during parallel record).
	const bool bIsAttachment = HasFlag(Desc.Usage, ERHITextureUsage::ColorAttachment)
		|| HasFlag(Desc.Usage, ERHITextureUsage::DepthStencilAttachment);
	const bool bNeedsSubViews = bIsAttachment && !b3D && (ImageInfo.mipLevels > 1 || ArrayLayers > 1)
		&& View != VK_NULL_HANDLE;
	if (bNeedsSubViews)
	{
		auto SubViews         = std::make_shared<FVulkanAttachmentSubViews>();
		SubViews->MipLevels   = ImageInfo.mipLevels;
		SubViews->ArrayLayers = ArrayLayers;
		SubViews->Views.assign(static_cast<std::size_t>(ImageInfo.mipLevels) * ArrayLayers, VK_NULL_HANDLE);
		for (std::uint32_t Mip = 0; Mip < ImageInfo.mipLevels; ++Mip)
		{
			for (std::uint32_t Layer = 0; Layer < ArrayLayers; ++Layer)
			{
				VkImageViewCreateInfo SubInfo{};
				SubInfo.sType                           = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
				SubInfo.image                           = Image;
				SubInfo.viewType                        = VK_IMAGE_VIEW_TYPE_2D;
				SubInfo.format                          = Format;
				SubInfo.components                      = VkComponentMapping{
					VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
					VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
				SubInfo.subresourceRange.aspectMask     = Aspect;
				SubInfo.subresourceRange.baseMipLevel   = Mip;
				SubInfo.subresourceRange.levelCount     = 1;
				SubInfo.subresourceRange.baseArrayLayer = Layer;
				SubInfo.subresourceRange.layerCount     = 1;

				const std::size_t FlatIdx = static_cast<std::size_t>(Mip) * ArrayLayers + Layer;
				if (vkCreateImageView(Device, &SubInfo, nullptr, &SubViews->Views[FlatIdx]) != VK_SUCCESS)
				{
					MAHO_LOG_ERROR("RHI.Resources",
						"vkCreateImageView for attachment sub-view (mip={}, layer={}) failed", Mip, Layer);
					Entry.AttachmentSubViews = std::move(SubViews);
					CleanupOnError();
					return {};
				}
			}
		}
		Entry.AttachmentSubViews = std::move(SubViews);
	}

	return Textures.Add(Entry);
}

bool FVulkanResourceManager::DestroyTexture(FRHITextureHandle Handle)
{
	FVulkanTexture Entry;
	if (!Textures.Remove(Handle, Entry))
	{
		MAHO_LOG_WARN("RHI.Resources", "DestroyTexture ignored a stale handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}
	if (Entry.bExternalSwapchain)
	{
		MAHO_LOG_WARN("RHI.Resources", "DestroyTexture ignored external swapchain handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}

	FDeferredDelete Delete{};
	Delete.Type    = EDeferredType::Texture;
	Delete.Texture = Entry;
	PushDeferred(std::move(Delete));
	return true;
}

FRHITextureHandle FVulkanResourceManager::RegisterExternalSwapchainTexture(VkImage Image,
	VkImageView View, VkFormat Format, std::uint32_t Width, std::uint32_t Height)
{
	if (Image == VK_NULL_HANDLE || View == VK_NULL_HANDLE || Width == 0 || Height == 0)
	{
		return {};
	}
	FVulkanTexture Entry{};
	Entry.Image              = Image;
	Entry.View               = View;
	Entry.Width              = Width;
	Entry.Height             = Height;
	Entry.MipLevels          = 1;
	Entry.Format             = FromVkFormat(Format);
	Entry.VkFormat           = Format;
	Entry.Aspect             = VK_IMAGE_ASPECT_COLOR_BIT;
	Entry.Usage              = ERHITextureUsage::ColorAttachment;
	Entry.SampleCount        = ERHISampleCount::Count1;
	Entry.Dimension          = ERHITextureDimension::Texture2D;
	Entry.bExternalSwapchain = true;
	return Textures.Add(Entry);
}

void FVulkanResourceManager::UnregisterExternalSwapchainTexture(FRHITextureHandle Handle)
{
	if (!Handle.IsValid())
	{
		return;
	}
	FVulkanTexture Entry;
	(void)Textures.Remove(Handle, Entry);
}

void FVulkanResourceManager::InvalidateFramebuffersForView(VkImageView View)
{
	if (View == VK_NULL_HANDLE || Device == VK_NULL_HANDLE)
	{
		return;
	}
	const std::lock_guard Lock(FramebufferCacheMutex);
	for (auto It = FramebufferCache.begin(); It != FramebufferCache.end(); )
	{
		bool bUsesView = false;
		for (std::uint32_t I = 0; I < It->first.ViewCount; ++I)
		{
			if (It->first.Views[I] == View)
			{
				bUsesView = true;
				break;
			}
		}
		if (bUsesView)
		{
			if (It->second != VK_NULL_HANDLE)
			{
				vkDestroyFramebuffer(Device, It->second, nullptr);
			}
			It = FramebufferCache.erase(It);
		}
		else
		{
			++It;
		}
	}
}

VkRenderPass FVulkanResourceManager::GetOrCreateRenderPass(const FVulkanRenderPassKey& Key) const
{
	if (Device == VK_NULL_HANDLE)
	{
		return VK_NULL_HANDLE;
	}
	{
		const std::lock_guard Lock(RenderPassCacheMutex);
		if (const auto It = RenderPassCache.find(Key); It != RenderPassCache.end())
		{
			return It->second;
		}
	}

	std::array<VkAttachmentDescription, KMaxColorAttachments * 2 + 1> Attachments{};
	std::array<VkAttachmentReference, KMaxColorAttachments>           ColorRefs{};
	std::array<VkAttachmentReference, KMaxColorAttachments>           ResolveRefs{};
	VkAttachmentReference                                             DepthRef{};
	std::uint32_t                                                     AttCount   = 0;
	bool                                                              bAnyResolve = false;

	for (std::uint32_t I = 0; I < Key.ColorCount && I < KMaxColorAttachments; ++I)
	{
		VkAttachmentDescription& Desc = Attachments[AttCount];
		Desc.format         = Key.ColorFormats[I];
		Desc.samples        = Key.Samples;
		Desc.loadOp         = Key.ColorLoadOps[I];
		Desc.storeOp        = Key.ColorStoreOps[I];
		Desc.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		Desc.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		Desc.initialLayout  = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		Desc.finalLayout    = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

		ColorRefs[I].attachment = AttCount;
		ColorRefs[I].layout     = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		ResolveRefs[I].attachment = VK_ATTACHMENT_UNUSED;
		ResolveRefs[I].layout     = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		++AttCount;
	}

	for (std::uint32_t I = 0; I < Key.ColorCount && I < KMaxColorAttachments; ++I)
	{
		if (Key.ColorHasResolve[I] != 0)
		{
			VkAttachmentDescription& RDesc = Attachments[AttCount];
			RDesc.format         = Key.ColorFormats[I];
			RDesc.samples        = VK_SAMPLE_COUNT_1_BIT;
			RDesc.loadOp         = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			RDesc.storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
			RDesc.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			RDesc.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
			RDesc.initialLayout  = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			RDesc.finalLayout    = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

			ResolveRefs[I].attachment = AttCount;
			ResolveRefs[I].layout     = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			bAnyResolve               = true;
			++AttCount;
		}
	}

	const bool bHasDepth = (Key.DepthFormat != VK_FORMAT_UNDEFINED);
	if (bHasDepth)
	{
		const VkImageLayout DepthLayout = Key.bDepthReadOnly
			? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
			: VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

		VkAttachmentDescription& DDesc = Attachments[AttCount];
		DDesc.format         = Key.DepthFormat;
		DDesc.samples        = Key.Samples;
		DDesc.loadOp         = Key.DepthLoadOp;
		DDesc.storeOp        = Key.bDepthReadOnly ? VK_ATTACHMENT_STORE_OP_DONT_CARE : Key.DepthStoreOp;
		DDesc.stencilLoadOp  = Key.bHasStencil ? Key.StencilLoadOp : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		DDesc.stencilStoreOp = (Key.bHasStencil && !Key.bDepthReadOnly) ? Key.StencilStoreOp : VK_ATTACHMENT_STORE_OP_DONT_CARE;
		DDesc.initialLayout  = DepthLayout;
		DDesc.finalLayout    = DepthLayout;

		DepthRef.attachment = AttCount;
		DepthRef.layout     = DepthLayout;
		++AttCount;
	}

	VkSubpassDescription Subpass{};
	Subpass.pipelineBindPoint       = VK_PIPELINE_BIND_POINT_GRAPHICS;
	Subpass.colorAttachmentCount    = Key.ColorCount;
	Subpass.pColorAttachments       = (Key.ColorCount > 0) ? ColorRefs.data() : nullptr;
	Subpass.pResolveAttachments     = (Key.ColorCount > 0 && bAnyResolve) ? ResolveRefs.data() : nullptr;
	Subpass.pDepthStencilAttachment = bHasDepth ? &DepthRef : nullptr;

	VkRenderPassCreateInfo RPInfo{};
	RPInfo.sType           = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	RPInfo.attachmentCount = AttCount;
	RPInfo.pAttachments    = (AttCount > 0) ? Attachments.data() : nullptr;
	RPInfo.subpassCount    = 1;
	RPInfo.pSubpasses      = &Subpass;

	VkRenderPass RenderPass = VK_NULL_HANDLE;
	if (vkCreateRenderPass(Device, &RPInfo, nullptr, &RenderPass) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "vkCreateRenderPass(fallback cache) failed (colors={}, depth={})",
			Key.ColorCount, static_cast<int>(Key.DepthFormat));
		return VK_NULL_HANDLE;
	}

	const std::lock_guard Lock(RenderPassCacheMutex);
	const auto [It, bInserted] = RenderPassCache.emplace(Key, RenderPass);
	if (!bInserted)
	{
		vkDestroyRenderPass(Device, RenderPass, nullptr);
		return It->second;
	}
	return RenderPass;
}

VkFramebuffer FVulkanResourceManager::GetOrCreateFramebuffer(const FVulkanFramebufferKey& Key) const
{
	if (Device == VK_NULL_HANDLE || Key.RenderPass == VK_NULL_HANDLE || Key.Width == 0 || Key.Height == 0)
	{
		return VK_NULL_HANDLE;
	}
	{
		const std::lock_guard Lock(FramebufferCacheMutex);
		if (const auto It = FramebufferCache.find(Key); It != FramebufferCache.end())
		{
			return It->second;
		}
	}

	VkFramebufferCreateInfo FBInfo{};
	FBInfo.sType           = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
	FBInfo.renderPass      = Key.RenderPass;
	FBInfo.attachmentCount = Key.ViewCount;
	FBInfo.pAttachments    = (Key.ViewCount > 0) ? Key.Views.data() : nullptr;
	FBInfo.width           = Key.Width;
	FBInfo.height          = Key.Height;
	FBInfo.layers          = 1;

	VkFramebuffer Framebuffer = VK_NULL_HANDLE;
	if (vkCreateFramebuffer(Device, &FBInfo, nullptr, &Framebuffer) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "vkCreateFramebuffer(fallback cache) failed ({}x{}, views={})",
			Key.Width, Key.Height, Key.ViewCount);
		return VK_NULL_HANDLE;
	}

	const std::lock_guard Lock(FramebufferCacheMutex);
	const auto [It, bInserted] = FramebufferCache.emplace(Key, Framebuffer);
	if (!bInserted)
	{
		vkDestroyFramebuffer(Device, Framebuffer, nullptr);
		return It->second;
	}
	return Framebuffer;
}

bool FVulkanResourceManager::CopyThroughStagingToImage(const FVulkanTexture& Destination,
	std::span<const std::byte> PixelData, const FRHITextureCopyRegion& Region,
	ERHITextureState FinalState)
{
	if (Destination.Image == VK_NULL_HANDLE || UploadCommandPool == VK_NULL_HANDLE)
	{
		return false;
	}

	VkBufferCreateInfo StagingInfo{};
	StagingInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	StagingInfo.size        = PixelData.size();
	StagingInfo.usage       = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
	StagingInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

	const VmaAllocationCreateInfo StagingAllocationInfo = MakeHostVisibleAllocation(true);
	VkBuffer                      Staging               = VK_NULL_HANDLE;
	VmaAllocation                 StagingAllocation     = VK_NULL_HANDLE;
	VmaAllocationInfo             StagingDetails{};
	if (vmaCreateBuffer(Allocator, &StagingInfo, &StagingAllocationInfo, &Staging, &StagingAllocation,
			&StagingDetails) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "texture staging allocation ({}) failed", PixelData.size());
		return false;
	}

	bool bSucceeded = false;
	if (StagingDetails.pMappedData != nullptr)
	{
		std::memcpy(StagingDetails.pMappedData, PixelData.data(), PixelData.size());
		vmaFlushAllocation(Allocator, StagingAllocation, 0, PixelData.size());

		VkCommandBufferAllocateInfo CommandAllocateInfo{};
		CommandAllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		CommandAllocateInfo.commandPool        = UploadCommandPool;
		CommandAllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		CommandAllocateInfo.commandBufferCount = 1;

		VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
		if (vkAllocateCommandBuffers(Device, &CommandAllocateInfo, &CommandBuffer) == VK_SUCCESS)
		{
			VkCommandBufferBeginInfo BeginInfo{};
			BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
			BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

			if (vkBeginCommandBuffer(CommandBuffer, &BeginInfo) == VK_SUCCESS)
			{
				// The image was created with `initialLayout = UNDEFINED` and nothing has recorded against
				// it yet, so "discard whatever was there" is the correct source state.
				const FVulkanDynamicFunctions* DynFns = (Context != nullptr) ? &Context->DynamicFunctions() : nullptr;
				(void)RecordImageBarrier(CommandBuffer, Destination.Image, Destination.Aspect,
					ERHITextureState::Undefined, ERHITextureState::TransferDst, 0, VK_REMAINING_MIP_LEVELS,
					0, VK_REMAINING_ARRAY_LAYERS, false, DynFns);

				VkBufferImageCopy Copy{};
				Copy.bufferOffset                    = 0;
				Copy.bufferRowLength                 = 0; // 0 == tightly packed rows of `extent.width`
				Copy.bufferImageHeight               = 0; // 0 == tightly packed `extent.height`
				Copy.imageSubresource.aspectMask     = Destination.Aspect;
				Copy.imageSubresource.mipLevel       = Region.MipLevel;
				Copy.imageSubresource.baseArrayLayer = Region.BaseArrayLayer;
				// One layer for a 2D / 3D upload, `1..6` for a cube face range: `vkCmdCopyBufferToImage`
				// packs the layers back-to-back in the source buffer.
				Copy.imageSubresource.layerCount     = (Region.LayerCount == 0) ? 1u : Region.LayerCount;
				Copy.imageOffset                     = VkOffset3D{ Region.DstOffset.X,
					Region.DstOffset.Y, Region.DstOffset.Z };
				Copy.imageExtent                     = VkExtent3D{ Region.Extent.Width,
					Region.Extent.Height, Region.Extent.Depth };
				vkCmdCopyBufferToImage(CommandBuffer, Staging, Destination.Image,
					VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Copy);

				(void)RecordImageBarrier(CommandBuffer, Destination.Image, Destination.Aspect,
					ERHITextureState::TransferDst, FinalState, 0, VK_REMAINING_MIP_LEVELS, 0,
					VK_REMAINING_ARRAY_LAYERS, false, DynFns);

				if (vkEndCommandBuffer(CommandBuffer) == VK_SUCCESS)
				{

					VkSubmitInfo SubmitInfo{};
					SubmitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
					SubmitInfo.commandBufferCount = 1;
					SubmitInfo.pCommandBuffers    = &CommandBuffer;

					if (SubmitTransfer(SubmitInfo, Staging, StagingAllocation))
					{
						bSucceeded = true;
					}
				}
			}
			if (PendingStaging == Staging)
			{
				return false;
			}
			vkFreeCommandBuffers(Device, UploadCommandPool, 1, &CommandBuffer);
		}
	}

	vmaDestroyBuffer(Allocator, Staging, StagingAllocation);

	if (!bSucceeded)
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadTexture staging copy failed ({}x{} mip {})",
			Region.Extent.Width, Region.Extent.Height, Region.MipLevel);
	}
	return bSucceeded;
}

bool FVulkanResourceManager::UploadTexture(FRHITextureHandle Handle,
	std::span<const std::byte> PixelData, const FRHITextureCopyRegion& Region,
	ERHITextureState FinalState)
{
	FVulkanTexture Entry;
	if (!Textures.Get(Handle, Entry))
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadTexture on an invalid texture handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}
	if (PixelData.empty())
	{
		return true; // nothing to upload is not an error (an empty texture stays as created)
	}

	const std::uint32_t TexelBlockBytes = GetFormatTexelBlockBytes(Entry.Format);
	if (TexelBlockBytes == 0)
	{
		// `0` covers both "no host layout at all" (depth) and "unknown": a buffer -> image upload of one
		// of those is meaningless rather than "4 bytes". A BCn format answers its BLOCK size here (8 / 16),
		// which is why the check is `GetFormatTexelBlockBytes` and not `GetFormatBytesPerPixel`.
		MAHO_LOG_ERROR("RHI.Resources", "UploadTexture rejected format {} (not a color format)",
			static_cast<int>(Entry.Format));
		return false;
	}

	if (Region.MipLevel >= Entry.MipLevels)
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadTexture mip {} out of range (texture has {})",
			Region.MipLevel, Entry.MipLevels);
		return false;
	}

	// `{0, 0, 0}` resolves to the WHOLE mip — the convention this interface hard-requires, because the
	// inherited `{1, 1, 1}` default silently uploaded a single texel and produced a grey screen.
	const std::uint32_t MipWidth  = (std::max)(1u, Entry.Width >> Region.MipLevel);
	const std::uint32_t MipHeight = (std::max)(1u, Entry.Height >> Region.MipLevel);
	const std::uint32_t MipDepth  = (std::max)(1u, Entry.Depth >> Region.MipLevel);
	const bool          b3D       = Entry.Dimension == ERHITextureDimension::Texture3D;

	FRHITextureCopyRegion Resolved = Region;
	if (Resolved.Extent.Width == 0)
	{
		Resolved.Extent.Width = MipWidth;
	}
	if (Resolved.Extent.Height == 0)
	{
		Resolved.Extent.Height = MipHeight;
	}
	if (Resolved.Extent.Depth == 0)
	{
		Resolved.Extent.Depth = b3D ? MipDepth : 1u;
	}
	if (Resolved.LayerCount == 0)
	{
		Resolved.LayerCount = 1;
	}

	if (Resolved.Extent.Width == 0 || Resolved.Extent.Height == 0 || Resolved.Extent.Depth == 0)
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadTexture rejected an empty extent {}x{}x{}",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth);
		return false;
	}
	if (!b3D && Resolved.Extent.Depth != 1)
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadTexture rejected extent {}x{}x{} (a 2D / cube upload is "
			"one layer deep)", Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth);
		return false;
	}
	if (Resolved.BaseArrayLayer + Resolved.LayerCount > Entry.ArrayLayers)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"UploadTexture rejected layers {}..{} (the texture has {})", Resolved.BaseArrayLayer,
			Resolved.BaseArrayLayer + Resolved.LayerCount, Entry.ArrayLayers);
		return false;
	}
	if (Resolved.DstOffset.X < 0 || Resolved.DstOffset.Y < 0
		|| Resolved.DstOffset.Z < 0
		|| (!b3D && Resolved.DstOffset.Z != 0)
		|| static_cast<std::uint32_t>(Resolved.DstOffset.X) + Resolved.Extent.Width > MipWidth
		|| static_cast<std::uint32_t>(Resolved.DstOffset.Y) + Resolved.Extent.Height > MipHeight
		|| static_cast<std::uint32_t>(Resolved.DstOffset.Z) + Resolved.Extent.Depth > MipDepth)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"UploadTexture region ({}x{}x{} at {},{},{}) exceeds mip {} ({}x{}x{})",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth, Resolved.DstOffset.X,
			Resolved.DstOffset.Y, Resolved.DstOffset.Z, Region.MipLevel, MipWidth, MipHeight, MipDepth);
		return false;
	}

	// A cube face range is `LayerCount` images of `Width * Height * Depth` texels each; a 3D sub-block is
	// one image of `Width * Height * Depth`. Both are exactly what `vkCmdCopyBufferToImage` consumes.
	//
	// Wave 2C / W2C.3: the size comes from `GetFormatLinearSize`, i.e. the ONE rule that also owns the
	// BCn block arithmetic (`ceil(W / 4) * ceil(H / 4) * blockBytes`). A 136x136 BC1 upload is therefore
	// 9,248 bytes and a span of 9,247 is REJECTED -- the failure mode a hand-rolled `W * H * bpp` has is
	// a silently accepted half-texture.
	const std::uint64_t Needed = GetFormatLinearSize(Entry.Format, Resolved.Extent.Width,
		Resolved.Extent.Height, Resolved.Extent.Depth, Resolved.LayerCount);
	if (Needed == 0)
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadTexture could not size a {}x{}x{} x{} upload of format {}",
			Resolved.Extent.Width, Resolved.Extent.Height, Resolved.Extent.Depth,
			Resolved.LayerCount, static_cast<int>(Entry.Format));
		return false;
	}
	if (static_cast<std::uint64_t>(PixelData.size()) < Needed)
	{
		MAHO_LOG_ERROR("RHI.Resources", "UploadTexture pixel span too small ({} < {} bytes)",
			PixelData.size(), Needed);
		return false;
	}

	// `Region.SrcOffset` is unused for a buffer -> image upload: the pixel span IS the source region,
	// packed row-major, and `DstOffset` decides where it lands inside the mip.
	return CopyThroughStagingToImage(Entry, PixelData.first(static_cast<std::size_t>(Needed)),
		Resolved, FinalState);
}

bool FVulkanResourceManager::GenerateTextureMipmaps(FRHITextureHandle Handle,
	ERHITextureState CurrentState, ERHITextureState FinalState)
{
	FVulkanTexture Entry;
	if (!Textures.Get(Handle, Entry))
	{
		MAHO_LOG_ERROR("RHI.Resources", "GenerateTextureMipmaps on an invalid texture handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}
	if (Entry.Image == VK_NULL_HANDLE || UploadCommandPool == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.Resources", "GenerateTextureMipmaps rejected an empty texture / missing pool");
		return false;
	}
	// The chain reads mip 0 (TRANSFER_SRC) and writes levels 1..N-1 (TRANSFER_DST), so both usages are a
	// hard requirement. Reporting it here turns a silently-all-black mip chain into one log line.
	if (!HasFlag(Entry.Usage, ERHITextureUsage::TransferSrc)
		|| !HasFlag(Entry.Usage, ERHITextureUsage::TransferDst))
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"GenerateTextureMipmaps requires ERHITextureUsage::TransferSrc | TransferDst");
		return false;
	}

	VkCommandBufferAllocateInfo CommandAllocateInfo{};
	CommandAllocateInfo.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	CommandAllocateInfo.commandPool        = UploadCommandPool;
	CommandAllocateInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	CommandAllocateInfo.commandBufferCount = 1;

	VkCommandBuffer CommandBuffer = VK_NULL_HANDLE;
	if (vkAllocateCommandBuffers(Device, &CommandAllocateInfo, &CommandBuffer) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "GenerateTextureMipmaps could not allocate a command buffer");
		return false;
	}

	bool bSucceeded = false;
	VkCommandBufferBeginInfo BeginInfo{};
	BeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	BeginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

	if (vkBeginCommandBuffer(CommandBuffer, &BeginInfo) == VK_SUCCESS)
	{
		const FVulkanDynamicFunctions* DynFns = (Context != nullptr) ? &Context->DynamicFunctions() : nullptr;
		(void)RecordMipmapChain(CommandBuffer, Entry.Image, Entry.Aspect, Entry.Width, Entry.Height,
			Entry.MipLevels, CurrentState, FinalState, DynFns);

		if (vkEndCommandBuffer(CommandBuffer) == VK_SUCCESS)
		{

			VkSubmitInfo SubmitInfo{};
			SubmitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
			SubmitInfo.commandBufferCount = 1;
			SubmitInfo.pCommandBuffers    = &CommandBuffer;

			if (SubmitTransfer(SubmitInfo, VK_NULL_HANDLE, VK_NULL_HANDLE))
			{
				bSucceeded = true;
			}
		}
	}
	if (Context->GetFault() != ERHIDeviceFault::None) { return false; }
	vkFreeCommandBuffers(Device, UploadCommandPool, 1, &CommandBuffer);

	if (!bSucceeded)
	{
		MAHO_LOG_ERROR("RHI.Resources", "GenerateTextureMipmaps failed ({}x{}, {} levels)",
			Entry.Width, Entry.Height, Entry.MipLevels);
	}
	return bSucceeded;
}

// ── Persistent pipeline cache (Wave 2C / W2C.3) ───────────────────────────────────────────

std::uint64_t FVulkanResourceManager::QueryPipelineCacheBytes() const noexcept
{
	if (Device == VK_NULL_HANDLE || Context == nullptr)
	{
		return 0;
	}
	const VkPipelineCache Cache = Context->GetPipelineCache();
	if (Cache == VK_NULL_HANDLE)
	{
		return 0;
	}

	std::size_t Size = 0;
	if (vkGetPipelineCacheData(Device, Cache, &Size, nullptr) != VK_SUCCESS)
	{
		return 0;
	}
	return static_cast<std::uint64_t>(Size);
}

void FVulkanResourceManager::NotePipelineCreated(std::uint64_t CacheBytesBefore) noexcept
{
	CachedPipelineCounter.fetch_add(1, std::memory_order_relaxed);

	// The hit heuristic, and the reason it is the only honest one available: Vulkan reports no "this PSO
	// came out of the cache" flag, but a creation the driver had to COMPILE appends an entry, so a payload
	// that did not grow was resolved from bytes that were already resident -- which is exactly the
	// first-frame stutter the persisted cache is meant to remove.
	const std::uint64_t After = QueryPipelineCacheBytes();
	if (CacheBytesBefore > 0 && After > 0 && After <= CacheBytesBefore)
	{
		CacheHitCounter.fetch_add(1, std::memory_order_relaxed);
	}
}

bool FVulkanResourceManager::LoadPipelineCacheBytes(std::span<const std::byte> CacheBytes)
{
	if (Device == VK_NULL_HANDLE || Context == nullptr
		|| Context->GetPipelineCache() == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"LoadPipelineCacheBytes rejected: this device has no VkPipelineCache");
		CacheRejectedLoadCounter.fetch_add(1, std::memory_order_relaxed);
		return false;
	}

	// ONE rejection helper, so every refusal below bumps the same counter and logs the same way: a
	// container that does not pass is never partially merged, which is what stops a foreign / torn file
	// from poisoning the live cache.
	const auto Reject = [this](const char* Reason) -> bool
	{
		// The shipping log level compiles `MAHO_LOG_ERROR`'s argument pack away, so the parameter would be
		// unreferenced there (`/W4` C4100). Counting it as used is the honest fix: the string is still the
		// diagnostic the debug / development builds print.
		(void)Reason;
		MAHO_LOG_ERROR("RHI.Resources",
			"LoadPipelineCacheBytes rejected the container: {} (the live cache is left untouched)", Reason);
		CacheRejectedLoadCounter.fetch_add(1, std::memory_order_relaxed);
		return false;
	};

	if (CacheBytes.size() < KPipelineCacheHeaderBytes)
	{
		return Reject("shorter than the 32-byte container header");
	}

	FRHIPipelineCacheHeader Header{};
	std::memcpy(&Header, CacheBytes.data(), sizeof(Header));

	if (Header.Magic0 != KPipelineCacheMagic0 || Header.Magic1 != KPipelineCacheMagic1)
	{
		return Reject("magic is not 'MAHOCACH'");
	}
	if (Header.Version != KPipelineCacheVersion)
	{
		return Reject("container version is not the one this build writes");
	}
	if (Header.HeaderBytes != KPipelineCacheHeaderBytes)
	{
		return Reject("header size field disagrees with the container layout");
	}
	if (Header.VendorId != Context->GetVendorId() || Header.DeviceId != Context->GetDeviceId())
	{
		// The cross-driver crash guard: a blob from another GPU must never reach the driver.
		MAHO_LOG_ERROR("RHI.Resources",
			"LoadPipelineCacheBytes rejected a container from a DIFFERENT GPU (file {:#x}:{:#x}, this "
			"device {:#x}:{:#x})",
			Header.VendorId, Header.DeviceId, Context->GetVendorId(), Context->GetDeviceId());
		CacheRejectedLoadCounter.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	if (Header.ApiVersion != Context->GetApiVersion())
	{
		return Reject("the payload was produced for a different Vulkan API version");
	}
	if (static_cast<std::uint64_t>(Header.PayloadBytes) + KPipelineCacheHeaderBytes
		!= CacheBytes.size())
	{
		return Reject("the payload length field disagrees with the buffer size (torn file)");
	}

	const std::span<const std::byte> Payload = CacheBytes.subspan(KPipelineCacheHeaderBytes);
	if (!Payload.empty() && ComputePipelineCacheCrc32(Payload) != Header.PayloadCrc32)
	{
		return Reject("CRC-32 mismatch (corrupted payload)");
	}

	if (!Payload.empty())
	{
		// Vulkan has NO "merge these bytes" entry point: persisted data is only ever consumed through
		// `VkPipelineCacheCreateInfo::initialData`, so the blob is materialized into a TRANSIENT cache and
		// merged into the live one (`vkMergePipelineCaches`), which is the only order that keeps the PSOs
		// this process already compiled. The transient object exists for exactly two driver calls.
		VkPipelineCacheCreateInfo CacheInfo{};
		CacheInfo.sType           = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
		CacheInfo.initialDataSize = Payload.size();
		CacheInfo.pInitialData    = Payload.data();

		VkPipelineCache Transient = VK_NULL_HANDLE;
		const VkResult  CreateResult = vkCreatePipelineCache(Device, &CacheInfo, nullptr, &Transient);
		if (CreateResult != VK_SUCCESS || Transient == VK_NULL_HANDLE)
		{
			MAHO_LOG_ERROR("RHI.Resources",
				"vkCreatePipelineCache(initialData = {} bytes) failed: {}", Payload.size(),
				static_cast<int>(CreateResult));
			CacheRejectedLoadCounter.fetch_add(1, std::memory_order_relaxed);
			return false;
		}

		const VkResult MergeResult = vkMergePipelineCaches(Device, Context->GetPipelineCache(), 1,
			&Transient);
		vkDestroyPipelineCache(Device, Transient, nullptr);
		if (MergeResult != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.Resources", "vkMergePipelineCaches failed: {}",
				static_cast<int>(MergeResult));
			CacheRejectedLoadCounter.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
	}

	CacheLoadedPayloadBytes.store(Header.PayloadBytes, std::memory_order_relaxed);
	bCacheLoadedFromBytes.store(true, std::memory_order_relaxed);
	MAHO_LOG_INFO("RHI.Resources",
		"pipeline cache container merged: {} payload bytes ({} total now)", Header.PayloadBytes,
		QueryPipelineCacheBytes());
	return true;
}

bool FVulkanResourceManager::SavePipelineCacheBytes(std::vector<std::byte>& OutCacheBytes) const
{
	OutCacheBytes.clear();

	if (Device == VK_NULL_HANDLE || Context == nullptr
		|| Context->GetPipelineCache() == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"SavePipelineCacheBytes failed: this device has no VkPipelineCache");
		return false;
	}
	const VkPipelineCache Cache = Context->GetPipelineCache();

	std::size_t Size = 0;
	if (vkGetPipelineCacheData(Device, Cache, &Size, nullptr) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "vkGetPipelineCacheData(size) failed");
		return false;
	}

	std::vector<std::byte> Payload(Size);
	std::size_t            Written = Size;
	if (Written > 0)
	{
		// The driver may legitimately report FEWER bytes the second time (another thread compiled in
		// between): the returned count is the authoritative length, never the size query.
		if (vkGetPipelineCacheData(Device, Cache, &Written, Payload.data()) != VK_SUCCESS)
		{
			MAHO_LOG_ERROR("RHI.Resources", "vkGetPipelineCacheData(payload) failed");
			return false;
		}
		Payload.resize(Written);
	}
	else
	{
		Payload.clear();
	}

	if (Payload.size() > 0xFFFFFFFFu)
	{
		MAHO_LOG_ERROR("RHI.Resources", "pipeline cache payload is {} bytes; the container is 32-bit",
			Payload.size());
		return false;
	}

	FRHIPipelineCacheHeader Header{};
	Header.VendorId     = Context->GetVendorId();
	Header.DeviceId     = Context->GetDeviceId();
	Header.ApiVersion   = Context->GetApiVersion();
	Header.PayloadBytes = static_cast<std::uint32_t>(Payload.size());
	Header.PayloadCrc32 = ComputePipelineCacheCrc32(
		std::span<const std::byte>(Payload.data(), Payload.size()));

	OutCacheBytes.resize(KPipelineCacheHeaderBytes + Payload.size());
	std::memcpy(OutCacheBytes.data(), &Header, sizeof(Header));
	if (!Payload.empty())
	{
		std::memcpy(OutCacheBytes.data() + KPipelineCacheHeaderBytes, Payload.data(), Payload.size());
	}
	return true;
}

void FVulkanResourceManager::GetPipelineCacheStats(FRHIPipelineCacheStats& OutStats) const
{
	OutStats = FRHIPipelineCacheStats{};
	if (Device == VK_NULL_HANDLE || Context == nullptr)
	{
		return;
	}

	OutStats.bCacheValid = Context->GetPipelineCache() != VK_NULL_HANDLE;
	if (OutStats.bCacheValid)
	{
		const std::uint64_t Bytes = QueryPipelineCacheBytes();
		OutStats.CacheBytes = (Bytes > 0xFFFFFFFFu) ? 0xFFFFFFFFu
			: static_cast<std::uint32_t>(Bytes);
	}
	OutStats.FileBytes          = OutStats.CacheBytes + KPipelineCacheHeaderBytes;
	OutStats.CachedPipelineCount = CachedPipelineCounter.load(std::memory_order_relaxed);
	OutStats.CacheHitCount       = CacheHitCounter.load(std::memory_order_relaxed);
	OutStats.LoadedPayloadBytes  = CacheLoadedPayloadBytes.load(std::memory_order_relaxed);
	OutStats.RejectedLoadCount   = CacheRejectedLoadCounter.load(std::memory_order_relaxed);
	OutStats.VendorId            = Context->GetVendorId();
	OutStats.DeviceId            = Context->GetDeviceId();
	OutStats.bLoadedFromBytes    = bCacheLoadedFromBytes.load(std::memory_order_relaxed);
}

FRHIPipelineHandle FVulkanResourceManager::CreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc)
{
	if (Device == VK_NULL_HANDLE)
	{
		return {};
	}

	// Resolve effective color attachment formats (explicit MRT list or legacy single `ColorFormat`).
	std::array<ERHIFormat, KMaxColorAttachments> ResolvedColorFormats{};
	std::uint32_t                                ResolvedColorCount = 0;
	if (Desc.ColorAttachmentCount > 0)
	{
		const std::uint32_t MaxAttachments = (Context != nullptr)
			? Context->Capabilities().MaxColorAttachments
			: KMaxColorAttachments;
		if (Desc.ColorAttachmentCount > MaxAttachments)
		{
			MAHO_LOG_ERROR("RHI.Resources",
				"CreateGraphicsPipeline requested {} color attachments (device limit={})",
				Desc.ColorAttachmentCount, MaxAttachments);
			return {};
		}
		ResolvedColorCount = Desc.ColorAttachmentCount;
		for (std::uint32_t Index = 0; Index < ResolvedColorCount; ++Index)
		{
			ResolvedColorFormats[Index] = Desc.ColorFormats[Index];
			if (ResolvedColorFormats[Index] == ERHIFormat::Unknown)
			{
				MAHO_LOG_ERROR("RHI.Resources",
					"CreateGraphicsPipeline MRT attachment {} has Unknown format", Index);
				return {};
			}
		}
	}
	else if (Desc.ColorFormat != ERHIFormat::Unknown)
	{
		ResolvedColorCount      = 1;
		ResolvedColorFormats[0] = Desc.ColorFormat;
	}

	const bool bHasColor = ResolvedColorCount > 0;
	const bool bHasDepth = Desc.DepthFormat != ERHIFormat::Unknown;

	const auto& Caps = Context->Capabilities();
	if (!IsSupportedShader(Desc.VertexShader) ||
		(!Desc.FragmentShader.IsOmitted() && !IsSupportedShader(Desc.FragmentShader)))
	{
		MAHO_LOG_ERROR("RHI.Resources", "CreateGraphicsPipeline requires valid, aligned SPIR-V stages");
		return {};
	}
	if (!IsValidLayout(Desc, Caps) || !IsValidSampleCount(Desc.SampleCount, Caps)
		|| !IsValidVertexInput(Desc, Context->Support().Limits)
		|| Desc.Topology > ERHIPrimitiveTopology::PointList || Desc.CullMode > ERHICullMode::Front
		|| Desc.FrontFace > ERHIFrontFace::Clockwise || Desc.PolygonMode > ERHIPolygonMode::Wireframe
		|| Desc.DepthCompareOp > ERHICompareOp::Never
		|| (Desc.PolygonMode == ERHIPolygonMode::Wireframe && !Caps.bFillModeNonSolid)
		|| (Desc.bDepthClamp && !Caps.bDepthClamp)
		|| (bHasDepth && !IsDepthFormat(Desc.DepthFormat))
		|| (Desc.bStencilTest && !HasStencilAspect(Desc.DepthFormat)))
	{
		MAHO_LOG_ERROR("RHI.Resources", "CreateGraphicsPipeline invalid or unsupported layout, depth, raster or sample state ('{}')", Desc.DebugName);
		return {};
	}
	for (std::uint32_t Index = 0; Index < ResolvedColorCount; ++Index)
	{
		const auto Format = ResolvedColorFormats[Index];
		const auto Blend = Desc.bUsePerAttachmentBlend ? Desc.ColorBlendModes[Index] : Desc.BlendMode;
		if (ToVkFormat(Format) == VK_FORMAT_UNDEFINED || IsDepthFormat(Format) || IsBlockCompressedFormat(Format)
			|| Blend > ERHIBlendModeType::PremultipliedAlpha
			|| (IsIntegerColorFormat(Format) && (Blend != ERHIBlendModeType::Opaque || (!Desc.bUsePerAttachmentBlend && Desc.bAlphaBlend)))
			|| (Desc.bUsePerAttachmentBlend && !Caps.bIndependentBlend && Blend != Desc.ColorBlendModes[0]))
		{
			MAHO_LOG_ERROR("RHI.Resources", "CreateGraphicsPipeline invalid format or unsupported blend at attachment {}", Index);
			return {};
		}
	}
	if (!bHasColor && !bHasDepth)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"CreateGraphicsPipeline needs a color format, a depth format, or both");
		return {};
	}
	if (Desc.FragmentShader.IsOmitted() && bHasColor)
	{
		// A fragment stage is OPTIONAL only where its outputs are irrelevant (a depth-only pass). A color
		// pipeline with no fragment shader would leave its attachment unwritten, which is never intended.
		MAHO_LOG_ERROR("RHI.Resources",
			"CreateGraphicsPipeline requires a fragment shader unless it is a depth-only pipeline");
		return {};
	}

	auto CreateModule = [this](FRHIShaderBytecode Shader, VkShaderModule& OutModule)
	{
		VkShaderModuleCreateInfo CreateInfo{};
		CreateInfo.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
		CreateInfo.codeSize = Shader.Bytes.size();
		CreateInfo.pCode    = reinterpret_cast<const std::uint32_t*>(Shader.Bytes.data());
		return vkCreateShaderModule(Device, &CreateInfo, nullptr, &OutModule) == VK_SUCCESS;
	};

	VkShaderModule VertexModule   = VK_NULL_HANDLE;
	VkShaderModule FragmentModule = VK_NULL_HANDLE;
	if (!CreateModule(Desc.VertexShader, VertexModule))
	{
		MAHO_LOG_ERROR("RHI.Resources", "vertex shader module creation failed");
		return {};
	}
	if (!Desc.FragmentShader.IsOmitted() && !CreateModule(Desc.FragmentShader, FragmentModule))
	{
		MAHO_LOG_ERROR("RHI.Resources", "fragment shader module creation failed");
		vkDestroyShaderModule(Device, VertexModule, nullptr);
		return {};
	}

	const std::uint32_t UniformCount = Desc.UniformBindingCount;
	const std::uint32_t SampledCount = Desc.SampledTextureBindingCount;
	const std::uint32_t StorageBufferCount = Desc.StorageBufferBindingCount;
	const std::uint32_t StorageImageCount = Desc.StorageImageBindingCount;
	// The GRAPHICS path used to hard-code `(U, S, 0, 0)`, so a skinned / instanced pipeline could never
	// declare its SSBO group. It now declares all four groups exactly like the compute path does.
	const VkDescriptorSetLayout SetLayout = GetSetLayout(UniformCount, SampledCount,
		StorageBufferCount, StorageImageCount);
	const auto ReleaseModules = [this, &VertexModule, &FragmentModule]()
	{
		if (FragmentModule != VK_NULL_HANDLE)
		{
			vkDestroyShaderModule(Device, FragmentModule, nullptr);
		}
		if (VertexModule != VK_NULL_HANDLE)
		{
			vkDestroyShaderModule(Device, VertexModule, nullptr);
		}
	};
	if (SetLayout == VK_NULL_HANDLE)
	{
		ReleaseModules();
		return {};
	}

	if (Desc.bUseBindlessSet1 && BindlessSetLayout == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"CreateGraphicsPipeline('{}') requested Set 1 Bindless, but Bindless is unavailable on this tier",
			Desc.DebugName);
		ReleaseModules();
		return {};
	}

	VkPushConstantRange PushRange{};
	PushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
	PushRange.offset     = 0;
	PushRange.size       = Desc.PushConstantBytes;

	const std::array<VkDescriptorSetLayout, 2> PipelineSetLayouts = { SetLayout, BindlessSetLayout };
	VkPipelineLayoutCreateInfo LayoutInfo{};
	LayoutInfo.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	LayoutInfo.setLayoutCount         = Desc.bUseBindlessSet1 ? 2u : 1u;
	LayoutInfo.pSetLayouts            = PipelineSetLayouts.data();
	LayoutInfo.pushConstantRangeCount = Desc.PushConstantBytes > 0 ? 1u : 0u;
	LayoutInfo.pPushConstantRanges    = Desc.PushConstantBytes > 0 ? &PushRange : nullptr;

	VkPipelineLayout PipelineLayout = VK_NULL_HANDLE;
	if (vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &PipelineLayout) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "vkCreatePipelineLayout failed");
		ReleaseModules();
		return {};
	}

	std::vector<VkPipelineShaderStageCreateInfo> Stages;
	Stages.reserve(2);
	{
		VkPipelineShaderStageCreateInfo Stage{};
		Stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		Stage.stage  = VK_SHADER_STAGE_VERTEX_BIT;
		Stage.module = VertexModule;
		Stage.pName  = "main";
		Stages.push_back(Stage);
	}
	if (FragmentModule != VK_NULL_HANDLE)
	{
		VkPipelineShaderStageCreateInfo Stage{};
		Stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		Stage.stage  = VK_SHADER_STAGE_FRAGMENT_BIT;
		Stage.module = FragmentModule;
		Stage.pName  = "main";
		Stages.push_back(Stage);
	}

	std::vector<VkVertexInputBindingDescription>   BindingDescriptions;
	BindingDescriptions.reserve(Desc.VertexBindings.size());
	for (const FRHIVertexBinding& Binding : Desc.VertexBindings)
	{
		VkVertexInputBindingDescription Description{};
		Description.binding   = Binding.Binding;
		Description.stride    = Binding.Stride;
		Description.inputRate = Binding.bPerInstance ? VK_VERTEX_INPUT_RATE_INSTANCE
													 : VK_VERTEX_INPUT_RATE_VERTEX;
		BindingDescriptions.push_back(Description);
	}

	std::vector<VkVertexInputAttributeDescription> AttributeDescriptions;
	AttributeDescriptions.reserve(Desc.VertexAttributes.size());
	for (const FRHIVertexAttribute& Attribute : Desc.VertexAttributes)
	{
		VkVertexInputAttributeDescription Description{};
		Description.location = Attribute.Location;
		Description.binding  = Attribute.Binding;
		Description.format   = ToVkVertexFormat(Attribute.Format);
		Description.offset   = Attribute.Offset;
		AttributeDescriptions.push_back(Description);
	}

	VkPipelineVertexInputStateCreateInfo VertexInput{};
	VertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	VertexInput.vertexBindingDescriptionCount =
		static_cast<std::uint32_t>(BindingDescriptions.size());
	VertexInput.pVertexBindingDescriptions = BindingDescriptions.empty() ? nullptr
																		: BindingDescriptions.data();
	VertexInput.vertexAttributeDescriptionCount =
		static_cast<std::uint32_t>(AttributeDescriptions.size());
	VertexInput.pVertexAttributeDescriptions = AttributeDescriptions.empty() ? nullptr
																			: AttributeDescriptions.data();

	VkPipelineInputAssemblyStateCreateInfo InputAssembly{};
	InputAssembly.sType    = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	InputAssembly.topology = ToVkTopology(Desc.Topology);

	VkPipelineViewportStateCreateInfo ViewportState{};
	ViewportState.sType         = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	ViewportState.viewportCount = 1;
	ViewportState.scissorCount  = 1;

	VkPipelineRasterizationStateCreateInfo Rasterization{};
	Rasterization.sType       = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	Rasterization.depthClampEnable = Desc.bDepthClamp ? VK_TRUE : VK_FALSE;
	Rasterization.polygonMode = Desc.PolygonMode == ERHIPolygonMode::Wireframe ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
	Rasterization.cullMode    = ToVkCullMode(Desc.CullMode);
	Rasterization.frontFace   = ToVkFrontFace(Desc.FrontFace);
	Rasterization.lineWidth   = 1.0f;
	Rasterization.depthBiasEnable         = (bHasDepth && Desc.bDepthBias) ? VK_TRUE : VK_FALSE;
	Rasterization.depthBiasConstantFactor = (bHasDepth && Desc.bDepthBias) ? Desc.DepthBiasConstant : 0.0f;
	Rasterization.depthBiasSlopeFactor    = (bHasDepth && Desc.bDepthBias) ? Desc.DepthBiasSlope : 0.0f;
	Rasterization.depthBiasClamp          = 0.0f;

	VkPipelineMultisampleStateCreateInfo Multisample{};
	Multisample.sType                = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	Multisample.rasterizationSamples = ToVkSampleCount(Desc.SampleCount);

	const bool bHasStencil = bHasDepth && HasStencilAspect(Desc.DepthFormat);
	const bool bUseStencil = bHasStencil && Desc.bStencilTest;

	VkPipelineDepthStencilStateCreateInfo DepthStencil{};
	DepthStencil.sType                 = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
	DepthStencil.depthTestEnable       = (bHasDepth && Desc.bDepthTest) ? VK_TRUE : VK_FALSE;
	DepthStencil.depthWriteEnable      = (bHasDepth && Desc.bDepthWrite) ? VK_TRUE : VK_FALSE;
	DepthStencil.depthCompareOp        = ToVkCompareOp(Desc.DepthCompareOp);
	DepthStencil.depthBoundsTestEnable = VK_FALSE;
	DepthStencil.stencilTestEnable     = bUseStencil ? VK_TRUE : VK_FALSE;
	if (bUseStencil)
	{
		DepthStencil.front = ToVkStencilOpState(Desc.StencilFront);
		DepthStencil.back  = ToVkStencilOpState(Desc.StencilBack);
	}

	const ERHIBlendModeType DefaultBlend =
		(Desc.BlendMode == ERHIBlendModeType::Opaque && Desc.bAlphaBlend)
		? ERHIBlendModeType::AlphaBlend
		: Desc.BlendMode;

	const auto BuildBlendAttachment = [](ERHIBlendModeType Mode, ERHIFormat TargetFormat) noexcept
	{
		VkPipelineColorBlendAttachmentState Att{};
		Att.colorWriteMask      = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
			| VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
		Att.colorBlendOp        = VK_BLEND_OP_ADD;
		Att.alphaBlendOp        = VK_BLEND_OP_ADD;
		Att.blendEnable         = VK_FALSE;
		Att.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
		Att.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
		Att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
		Att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;

		if (IsIntegerColorFormat(TargetFormat))
		{
			return Att;
		}

		switch (Mode)
		{
		case ERHIBlendModeType::Opaque:
			break;
		case ERHIBlendModeType::AlphaBlend:
			Att.blendEnable         = VK_TRUE;
			Att.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
			Att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
			Att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
			Att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
			break;
		case ERHIBlendModeType::Additive:
			Att.blendEnable         = VK_TRUE;
			Att.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
			Att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
			Att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
			Att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
			break;
		case ERHIBlendModeType::PremultipliedAlpha:
			Att.blendEnable         = VK_TRUE;
			Att.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
			Att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
			Att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
			Att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
			break;
		}
		return Att;
	};

	std::array<VkPipelineColorBlendAttachmentState, KMaxColorAttachments> ColorBlendAttachments{};
	std::array<VkFormat, KMaxColorAttachments>                            ColorFormatValues{};
	for (std::uint32_t Index = 0; Index < ResolvedColorCount; ++Index)
	{
		const ERHIBlendModeType Mode = Desc.bUsePerAttachmentBlend ? Desc.ColorBlendModes[Index] : DefaultBlend;
		ColorBlendAttachments[Index] = BuildBlendAttachment(Mode, ResolvedColorFormats[Index]);
		ColorFormatValues[Index]     = ToVkFormat(ResolvedColorFormats[Index]);
	}

	VkPipelineColorBlendStateCreateInfo ColorBlend{};
	ColorBlend.sType           = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	ColorBlend.attachmentCount = ResolvedColorCount;
	ColorBlend.pAttachments    = bHasColor ? ColorBlendAttachments.data() : nullptr;

	std::array<VkDynamicState, 3> DynamicStates = {
		VK_DYNAMIC_STATE_VIEWPORT,
		VK_DYNAMIC_STATE_SCISSOR,
		VK_DYNAMIC_STATE_STENCIL_REFERENCE,
	};
	VkPipelineDynamicStateCreateInfo DynamicState{};
	DynamicState.sType             = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	DynamicState.dynamicStateCount = bUseStencil ? 3u : 2u;
	DynamicState.pDynamicStates    = DynamicStates.data();

	const VkFormat DepthFormatValue   = bHasDepth ? ToVkFormat(Desc.DepthFormat) : VK_FORMAT_UNDEFINED;
	const VkFormat StencilFormatValue = bHasStencil ? DepthFormatValue : VK_FORMAT_UNDEFINED;

	VkPipelineRenderingCreateInfo RenderingCreateInfo{};

	VkGraphicsPipelineCreateInfo PipelineInfo{};
	PipelineInfo.sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	PipelineInfo.stageCount          = static_cast<std::uint32_t>(Stages.size());
	PipelineInfo.pStages             = Stages.data();
	PipelineInfo.pVertexInputState   = &VertexInput;
	PipelineInfo.pInputAssemblyState = &InputAssembly;
	PipelineInfo.pViewportState      = &ViewportState;
	PipelineInfo.pRasterizationState = &Rasterization;
	PipelineInfo.pMultisampleState   = &Multisample;
	PipelineInfo.pDepthStencilState  = &DepthStencil;
	PipelineInfo.pColorBlendState    = &ColorBlend;
	PipelineInfo.pDynamicState       = &DynamicState;
	PipelineInfo.layout              = PipelineLayout;

	const bool bUseDynamicRendering = (Context != nullptr) && Context->DynamicFunctions().bUseDynamicRendering;
	VkRenderPass CompatibleRenderPass = VK_NULL_HANDLE;
	if (bUseDynamicRendering)
	{
		RenderingCreateInfo.sType                   = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
		RenderingCreateInfo.colorAttachmentCount    = ResolvedColorCount;
		RenderingCreateInfo.pColorAttachmentFormats = bHasColor ? ColorFormatValues.data() : nullptr;
		RenderingCreateInfo.depthAttachmentFormat   = DepthFormatValue;
		RenderingCreateInfo.stencilAttachmentFormat = StencilFormatValue;
		PipelineInfo.pNext                          = &RenderingCreateInfo;
		PipelineInfo.renderPass                     = VK_NULL_HANDLE;
	}
	else
	{
		// Vulkan 1.1 compatible render pass: LoadOp/StoreOp/Resolve/ReadOnly do not affect Vulkan
		// render-pass compatibility (spec section "Render Pass Compatibility"), so one canonical
		// key per (ColorFormats, DepthFormat, SampleCount) serves all BeginRendering variants.
		FVulkanRenderPassKey RPKey{};
		RPKey.ColorCount = ResolvedColorCount;
		for (std::uint32_t I = 0; I < ResolvedColorCount; ++I)
		{
			RPKey.ColorFormats[I]  = ColorFormatValues[I];
			RPKey.ColorLoadOps[I]  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			RPKey.ColorStoreOps[I] = VK_ATTACHMENT_STORE_OP_STORE;
		}
		RPKey.DepthFormat    = DepthFormatValue;
		RPKey.DepthLoadOp    = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		RPKey.DepthStoreOp   = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		RPKey.StencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		RPKey.StencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		RPKey.Samples        = ToVkSampleCount(Desc.SampleCount);
		RPKey.bHasStencil    = bHasStencil;
		CompatibleRenderPass = GetOrCreateRenderPass(RPKey);
		if (CompatibleRenderPass == VK_NULL_HANDLE)
		{
			ReleaseModules();
			vkDestroyPipelineLayout(Device, PipelineLayout, nullptr);
			return {};
		}
		PipelineInfo.pNext      = nullptr;
		PipelineInfo.renderPass = CompatibleRenderPass;
		PipelineInfo.subpass    = 0;
	}

	VkPipeline Pipeline = VK_NULL_HANDLE;
	// Wave 2C / W2C.3: the DEVICE-OWNED cache, never `VK_NULL_HANDLE`. The payload size is sampled first
	// so a creation that does not grow it is recorded as a persisted-cache HIT by `NotePipelineCreated`.
	const VkPipelineCache PipelineCache = (Context != nullptr) ? Context->GetPipelineCache()
		: VK_NULL_HANDLE;
	const std::uint64_t   CacheBytesBefore = QueryPipelineCacheBytes();
	const VkResult Result = vkCreateGraphicsPipelines(Device, PipelineCache, 1, &PipelineInfo,
		nullptr, &Pipeline);
	ReleaseModules();

	if (Result != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "vkCreateGraphicsPipelines failed: {}",
			static_cast<int>(Result));
		vkDestroyPipelineLayout(Device, PipelineLayout, nullptr);
		return {};
	}
	NotePipelineCreated(CacheBytesBefore);

	FVulkanPipeline Entry{};
	Entry.Pipeline                   = Pipeline;
	Entry.Layout                     = PipelineLayout;
	Entry.SetLayout                  = SetLayout;
	Entry.UniformBindingCount        = UniformCount;
	Entry.SampledTextureBindingCount = SampledCount;
	Entry.StorageBufferBindingCount  = StorageBufferCount;
	Entry.StorageImageBindingCount   = StorageImageCount;
	Entry.PushConstantBytes          = Desc.PushConstantBytes;
	Entry.bUseBindlessSet1           = Desc.bUseBindlessSet1;
	Entry.bCompute                   = false;
	return Pipelines.Add(Entry);
}

FRHIComputePipelineHandle FVulkanResourceManager::CreateComputePipeline(
	const FRHIComputePipelineDesc& Desc)
{
	if (Device == VK_NULL_HANDLE)
	{
		return {};
	}
	if (!IsSupportedShader(Desc.ComputeShader) || !IsValidLayout(Desc, Context->Capabilities()))
	{
		MAHO_LOG_ERROR("RHI.Resources", "CreateComputePipeline requires valid, aligned SPIR-V and a supported layout ('{}')",
			Desc.DebugName);
		return {};
	}

	VkShaderModuleCreateInfo ModuleInfo{};
	ModuleInfo.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	ModuleInfo.codeSize = Desc.ComputeShader.Bytes.size();
	ModuleInfo.pCode    = reinterpret_cast<const std::uint32_t*>(Desc.ComputeShader.Bytes.data());

	VkShaderModule Module = VK_NULL_HANDLE;
	if (vkCreateShaderModule(Device, &ModuleInfo, nullptr, &Module) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "compute shader module creation failed ('{}')",
			Desc.DebugName);
		return {};
	}

	const std::uint32_t UniformCount = Desc.UniformBindingCount;
	const std::uint32_t SampledCount = Desc.SampledTextureBindingCount;
	const std::uint32_t StorageCount = Desc.StorageBufferBindingCount;
	const std::uint32_t ImageCount   = Desc.StorageImageBindingCount;

	const VkDescriptorSetLayout SetLayout = GetSetLayout(UniformCount, SampledCount, StorageCount,
		ImageCount);
	if (SetLayout == VK_NULL_HANDLE)
	{
		vkDestroyShaderModule(Device, Module, nullptr);
		return {};
	}

	if (Desc.bUseBindlessSet1 && BindlessSetLayout == VK_NULL_HANDLE)
	{
		MAHO_LOG_ERROR("RHI.Resources",
			"CreateComputePipeline('{}') requested Set 1 Bindless, but Bindless is unavailable on this tier",
			Desc.DebugName);
		vkDestroyShaderModule(Device, Module, nullptr);
		return {};
	}

	VkPushConstantRange PushRange{};
	PushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	PushRange.offset     = 0;
	PushRange.size       = Desc.PushConstantBytes;

	const std::array<VkDescriptorSetLayout, 2> PipelineSetLayouts = { SetLayout, BindlessSetLayout };
	VkPipelineLayoutCreateInfo LayoutInfo{};
	LayoutInfo.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	LayoutInfo.setLayoutCount         = Desc.bUseBindlessSet1 ? 2u : 1u;
	LayoutInfo.pSetLayouts            = PipelineSetLayouts.data();
	LayoutInfo.pushConstantRangeCount = Desc.PushConstantBytes > 0 ? 1u : 0u;
	LayoutInfo.pPushConstantRanges    = Desc.PushConstantBytes > 0 ? &PushRange : nullptr;

	VkPipelineLayout PipelineLayout = VK_NULL_HANDLE;
	if (vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &PipelineLayout) != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "compute vkCreatePipelineLayout failed ('{}')",
			Desc.DebugName);
		vkDestroyShaderModule(Device, Module, nullptr);
		return {};
	}

	VkComputePipelineCreateInfo PipelineInfo{};
	PipelineInfo.sType        = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
	PipelineInfo.stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	PipelineInfo.stage.stage  = VK_SHADER_STAGE_COMPUTE_BIT;
	PipelineInfo.stage.module = Module;
	PipelineInfo.stage.pName  = "main";
	PipelineInfo.layout       = PipelineLayout;

	VkPipeline Pipeline = VK_NULL_HANDLE;
	// Same contract as the graphics path: the ONE device-owned cache, plus the before / after payload
	// sample that turns "the persisted bytes saved a compilation" into a counter.
	const VkPipelineCache PipelineCache = (Context != nullptr) ? Context->GetPipelineCache()
		: VK_NULL_HANDLE;
	const std::uint64_t   CacheBytesBefore = QueryPipelineCacheBytes();
	const VkResult Result = vkCreateComputePipelines(Device, PipelineCache, 1, &PipelineInfo,
		nullptr, &Pipeline);
	vkDestroyShaderModule(Device, Module, nullptr);

	if (Result != VK_SUCCESS)
	{
		MAHO_LOG_ERROR("RHI.Resources", "vkCreateComputePipelines failed ('{}'): {}",
			Desc.DebugName, static_cast<int>(Result));
		vkDestroyPipelineLayout(Device, PipelineLayout, nullptr);
		return {};
	}
	NotePipelineCreated(CacheBytesBefore);

	FVulkanPipeline Entry{};
	Entry.Pipeline                   = Pipeline;
	Entry.Layout                     = PipelineLayout;
	Entry.SetLayout                  = SetLayout;
	Entry.UniformBindingCount        = UniformCount;
	Entry.SampledTextureBindingCount = SampledCount;
	Entry.StorageBufferBindingCount  = StorageCount;
	Entry.StorageImageBindingCount   = ImageCount;
	Entry.PushConstantBytes          = Desc.PushConstantBytes;
	Entry.bUseBindlessSet1           = Desc.bUseBindlessSet1;
	Entry.bCompute                   = true;
	return ComputePipelines.Add(Entry);
}

bool FVulkanResourceManager::DestroyComputePipeline(FRHIComputePipelineHandle Handle)
{
	FVulkanPipeline Entry;
	if (!ComputePipelines.Remove(Handle, Entry))
	{
		MAHO_LOG_WARN("RHI.Resources", "DestroyComputePipeline ignored a stale handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}

	FDeferredDelete Delete{};
	Delete.Type     = EDeferredType::ComputePipeline;
	Delete.Pipeline = Entry;
	PushDeferred(std::move(Delete));
	return true;
}

bool FVulkanResourceManager::GetComputePipeline(FRHIComputePipelineHandle Handle,
	FVulkanPipeline& Out) const
{
	return ComputePipelines.Get(Handle, Out);
}

bool FVulkanResourceManager::DestroyPipeline(FRHIPipelineHandle Handle)
{
	FVulkanPipeline Entry;
	if (!Pipelines.Remove(Handle, Entry))
	{
		MAHO_LOG_WARN("RHI.Resources", "DestroyPipeline ignored a stale handle ({}/{})",
			Handle.Index, Handle.Generation);
		return false;
	}

	FDeferredDelete Delete{};
	Delete.Type     = EDeferredType::Pipeline;
	Delete.Pipeline = Entry;
	PushDeferred(std::move(Delete));
	return true;
}

void FVulkanResourceManager::SetActiveSlot(std::size_t Slot)
{
	ActiveSlot = (Slot < Pending.size()) ? Slot : 0;
}

void FVulkanResourceManager::PushDeferred(FDeferredDelete&& Entry)
{
	std::lock_guard Lock(DeferredMutex);
	if (Pending.empty())
	{
		ReleaseDeferred(Entry);
		return;
	}
	Pending[ActiveSlot].push_back(std::move(Entry));
}

void FVulkanResourceManager::ReleaseDeferred(FDeferredDelete& Entry)
{
	if (Device == VK_NULL_HANDLE)
	{
		return;
	}

	switch (Entry.Type)
	{
	case EDeferredType::Buffer:
		if (Entry.Buffer.Buffer != VK_NULL_HANDLE)
		{
			if (Entry.Buffer.bAliased)
			{
				vkDestroyBuffer(Device, Entry.Buffer.Buffer, nullptr);
			}
			else
			{
				vmaDestroyBuffer(Allocator, Entry.Buffer.Buffer, Entry.Buffer.Allocation);
			}
		}
		break;

	case EDeferredType::Texture:
		if (Entry.Texture.AttachmentSubViews)
		{
			for (VkImageView Sub : Entry.Texture.AttachmentSubViews->Views)
			{
				if (Sub != VK_NULL_HANDLE)
				{
					InvalidateFramebuffersForView(Sub);
					vkDestroyImageView(Device, Sub, nullptr);
				}
			}
			Entry.Texture.AttachmentSubViews.reset();
		}
		if (Entry.Texture.SampledView != VK_NULL_HANDLE)
		{
			InvalidateFramebuffersForView(Entry.Texture.SampledView);
			vkDestroyImageView(Device, Entry.Texture.SampledView, nullptr);
		}
		if (Entry.Texture.View != VK_NULL_HANDLE)
		{
			InvalidateFramebuffersForView(Entry.Texture.View);
			vkDestroyImageView(Device, Entry.Texture.View, nullptr);
		}
		if (Entry.Texture.StorageMipViews)
		{
			for (std::uint32_t Mip = 0; Mip < Entry.Texture.StorageMipViews->Count; ++Mip)
			{
				if (Entry.Texture.StorageMipViews->Views[Mip] != VK_NULL_HANDLE)
				{
					vkDestroyImageView(Device, Entry.Texture.StorageMipViews->Views[Mip], nullptr);
				}
			}
			Entry.Texture.StorageMipViews.reset();
		}
		if (Entry.Texture.Image != VK_NULL_HANDLE)
		{
			if (Entry.Texture.bAliased)
			{
				vkDestroyImage(Device, Entry.Texture.Image, nullptr);
			}
			else
			{
				vmaDestroyImage(Allocator, Entry.Texture.Image, Entry.Texture.Allocation);
			}
		}
		break;

	case EDeferredType::AliasingHeap:
		if (Entry.AliasingHeap.Allocation != VK_NULL_HANDLE)
		{
			vmaFreeMemory(Allocator, Entry.AliasingHeap.Allocation);
		}
		break;

	case EDeferredType::Pipeline:
		if (Entry.Pipeline.Pipeline != VK_NULL_HANDLE)
		{
			vkDestroyPipeline(Device, Entry.Pipeline.Pipeline, nullptr);
		}
		if (Entry.Pipeline.Layout != VK_NULL_HANDLE)
		{
			vkDestroyPipelineLayout(Device, Entry.Pipeline.Layout, nullptr);
		}
		break;

	case EDeferredType::ComputePipeline:
		// The Set 0 layout is SHARED and owned by the layout cache, so it is never destroyed here.
		if (Entry.Pipeline.Pipeline != VK_NULL_HANDLE)
		{
			vkDestroyPipeline(Device, Entry.Pipeline.Pipeline, nullptr);
		}
		if (Entry.Pipeline.Layout != VK_NULL_HANDLE)
		{
			vkDestroyPipelineLayout(Device, Entry.Pipeline.Layout, nullptr);
		}
		break;
	}
}

void FVulkanResourceManager::FlushDeferredDeletes(std::size_t Slot)
{
	if (Pending.empty() || Slot >= Pending.size())
	{
		return;
	}

	std::vector<FDeferredDelete> ToRelease;
	std::vector<std::uint32_t>   BindlessToFree;
	{
		std::lock_guard Lock(DeferredMutex);
		// Two-cycle ring: what was pushed two BeginFrameSlot calls ago is released now, because by then
		// every slot in the ring has been fenced at least once since the push.
		ToRelease.swap(Quarantine[Slot]);
		Quarantine[Slot] = std::move(Pending[Slot]);
		Pending[Slot].clear();
	}

	// The bindless table uses the same two-cycle quarantine: a slot released K frames ago only becomes
	// reusable now, so no in-flight descriptor can still be pointing at it.
	{
		std::lock_guard Lock(BindlessMutex);
		if (QuarantineBindless.size() > Slot)
		{
			BindlessToFree.swap(QuarantineBindless[Slot]);
			if (PendingBindless.size() > Slot)
			{
				QuarantineBindless[Slot] = std::move(PendingBindless[Slot]);
			}
			BindlessFreeList.insert(BindlessFreeList.end(), BindlessToFree.begin(), BindlessToFree.end());
		}
	}

	for (FDeferredDelete& Entry : ToRelease)
	{
		ReleaseDeferred(Entry);
	}
}

void FVulkanResourceManager::FlushAllDeferredDeletes()
{
	std::vector<FDeferredDelete> ToRelease;
	{
		std::lock_guard Lock(DeferredMutex);
		for (std::size_t Slot = 0; Slot < Pending.size(); ++Slot)
		{
			for (FDeferredDelete& Entry : Pending[Slot])
			{
				ToRelease.push_back(std::move(Entry));
			}
			Pending[Slot].clear();
			for (FDeferredDelete& Entry : Quarantine[Slot])
			{
				ToRelease.push_back(std::move(Entry));
			}
			Quarantine[Slot].clear();
		}
	}

	for (FDeferredDelete& Entry : ToRelease)
	{
		ReleaseDeferred(Entry);
	}

	// The table is being torn down with the device, so every retired slot is simply returned: there is no
	// in-flight frame left to alias it.
	{
		std::lock_guard Lock(BindlessMutex);
		for (std::vector<std::uint32_t>& Retired : PendingBindless)
		{
			BindlessFreeList.insert(BindlessFreeList.end(), Retired.begin(), Retired.end());
			Retired.clear();
		}
		for (std::vector<std::uint32_t>& Retired : QuarantineBindless)
		{
			BindlessFreeList.insert(BindlessFreeList.end(), Retired.begin(), Retired.end());
			Retired.clear();
		}
	}
}

std::size_t FVulkanResourceManager::GetPendingDeleteCount() const
{
	std::lock_guard Lock(DeferredMutex);
	std::size_t Count = 0;
	for (const std::vector<FDeferredDelete>& Slot : Pending)
	{
		Count += Slot.size();
	}
	for (const std::vector<FDeferredDelete>& Slot : Quarantine)
	{
		Count += Slot.size();
	}
	return Count;
}

void FVulkanResourceManager::GetResourceInspectStats(FRHIResourceInspectStats& OutStats) const
{
	OutStats = FRHIResourceInspectStats{};

	Buffers.ForEachLive([&OutStats](const FVulkanBuffer& B)
	{
		++OutStats.LiveBufferCount;
		if (!B.bAliased)
		{
			OutStats.LiveBufferBytes += B.Size;
		}
	});

	Textures.ForEachLive([&OutStats](const FVulkanTexture& T)
	{
		++OutStats.LiveTextureCount;
		if (!T.bAliased && !T.bExternalSwapchain)
		{
			std::uint64_t Bpp = GetFormatBytesPerPixel(T.Format);
			if (Bpp == 0)
			{
				Bpp = (T.Format == ERHIFormat::D32_SFloat || T.Format == ERHIFormat::D24_UNorm_S8_UInt) ? 4u : 1u;
			}
			const std::uint64_t BaseSlice = static_cast<std::uint64_t>(T.Width) * T.Height * T.Depth * Bpp;
			const std::uint64_t MipFactor = (T.MipLevels > 1u) ? 4u : 3u;
			OutStats.LiveTextureEstBytes += (BaseSlice * MipFactor / 3u) * std::max<std::uint32_t>(1u, T.ArrayLayers);
		}
	});

	OutStats.LiveGraphicsPsoCount = Pipelines.LiveCount();
	OutStats.LiveComputePsoCount  = ComputePipelines.LiveCount();

	AliasingHeaps.ForEachLive([&OutStats](const FVulkanAliasingHeap& H)
	{
		++OutStats.LiveAliasingHeapCount;
		OutStats.LiveAliasingHeapBytes += H.SizeBytes;
	});

	{
		std::lock_guard Lock(DeferredMutex);
		for (const std::vector<FDeferredDelete>& Slot : Pending)
		{
			OutStats.DeferredDestroyPending += Slot.size();
		}
		for (const std::vector<FDeferredDelete>& Slot : Quarantine)
		{
			OutStats.DeferredDestroyQuarantine += Slot.size();
		}
	}

	{
		std::lock_guard Lock(BindlessMutex);
		std::size_t Occupied = 0;
		for (bool bUsed : BindlessOccupied)
		{
			if (bUsed) { ++Occupied; }
		}
		OutStats.BindlessOccupiedCount = Occupied;
	}
}

} // namespace Maho::RHI
