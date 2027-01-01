// Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Vulkan device bring-up: staged hardware probe, instance/surface/device creation,
///        Validation Layer + `VK_EXT_debug_utils` wiring, VMA ownership, and five-platform
///        WSI surface creation from `HAL::FNativeWindow`.

// Android's API 26 link library only exports Vulkan 1.0. Let VMA load
// commands for the negotiated API from the actual instance and device.
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#define VMA_IMPLEMENTATION
#if defined(_MSC_VER)
#	pragma warning(push, 0)
#endif
#include <vk_mem_alloc.h>
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

#include "VulkanContext.h"

#include <Core/Diagnostics/Fatal.h>
#include "VulkanLog.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::RHI
{

namespace
{

constexpr const char* KValidationLayerName = "VK_LAYER_KHRONOS_validation";

[[maybe_unused, nodiscard]] const char* VkResultToString(VkResult Result)
{
	switch (Result)
	{
	case VK_SUCCESS:                        return "VK_SUCCESS";
	case VK_NOT_READY:                      return "VK_NOT_READY";
	case VK_TIMEOUT:                        return "VK_TIMEOUT";
	case VK_EVENT_SET:                      return "VK_EVENT_SET";
	case VK_EVENT_RESET:                    return "VK_EVENT_RESET";
	case VK_INCOMPLETE:                     return "VK_INCOMPLETE";
	case VK_ERROR_OUT_OF_HOST_MEMORY:       return "VK_ERROR_OUT_OF_HOST_MEMORY";
	case VK_ERROR_OUT_OF_DEVICE_MEMORY:     return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
	case VK_ERROR_INITIALIZATION_FAILED:    return "VK_ERROR_INITIALIZATION_FAILED";
	case VK_ERROR_DEVICE_LOST:              return "VK_ERROR_DEVICE_LOST";
	case VK_ERROR_MEMORY_MAP_FAILED:        return "VK_ERROR_MEMORY_MAP_FAILED";
	case VK_ERROR_LAYER_NOT_PRESENT:        return "VK_ERROR_LAYER_NOT_PRESENT";
	case VK_ERROR_EXTENSION_NOT_PRESENT:    return "VK_ERROR_EXTENSION_NOT_PRESENT";
	case VK_ERROR_FEATURE_NOT_PRESENT:      return "VK_ERROR_FEATURE_NOT_PRESENT";
	case VK_ERROR_INCOMPATIBLE_DRIVER:      return "VK_ERROR_INCOMPATIBLE_DRIVER";
	case VK_ERROR_TOO_MANY_OBJECTS:         return "VK_ERROR_TOO_MANY_OBJECTS";
	case VK_ERROR_FORMAT_NOT_SUPPORTED:     return "VK_ERROR_FORMAT_NOT_SUPPORTED";
	case VK_ERROR_SURFACE_LOST_KHR:         return "VK_ERROR_SURFACE_LOST_KHR";
	case VK_ERROR_OUT_OF_DATE_KHR:          return "VK_ERROR_OUT_OF_DATE_KHR";
	case VK_SUBOPTIMAL_KHR:                 return "VK_SUBOPTIMAL_KHR";
	default:                                return "VK_ERROR_UNKNOWN";
	}
}

} // namespace

FVulkanContext::~FVulkanContext()
{
	Shutdown();
}

VkResult FVulkanContext::WaitDeviceIdle() const
{
	return Device ? vkDeviceWaitIdle(Device) : VK_ERROR_INITIALIZATION_FAILED;
}

bool FVulkanContext::CheckExecution(VkResult Result) const noexcept
{
	if (Result == VK_SUCCESS)
	{
		return true;
	}
	const auto Failure = Result == VK_ERROR_DEVICE_LOST
		? ERHIDeviceFault::DeviceLost : ERHIDeviceFault::ExecutionFailed;
	auto Expected = ERHIDeviceFault::None;
	Fault.compare_exchange_strong(Expected, Failure, std::memory_order_release);
	return false;
}

bool FVulkanContext::LoaderInstanceVersion(std::uint32_t& OutVersion) const
{
	OutVersion = VK_API_VERSION_1_0;
	const auto Enumerate = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
		vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
	if (Enumerate == nullptr)
	{
		return true;
	}
	return Enumerate(&OutVersion) == VK_SUCCESS;
}

bool FVulkanContext::HasInstanceExtension(const char* Name) const
{
	std::uint32_t Count = 0;
	if (vkEnumerateInstanceExtensionProperties(nullptr, &Count, nullptr) != VK_SUCCESS || Count == 0)
	{
		return false;
	}
	std::vector<VkExtensionProperties> Available(Count);
	if (vkEnumerateInstanceExtensionProperties(nullptr, &Count, Available.data()) != VK_SUCCESS)
	{
		return false;
	}
	for (const VkExtensionProperties& Extension : Available)
	{
		if (std::strcmp(Extension.extensionName, Name) == 0)
		{
			return true;
		}
	}
	return false;
}

bool FVulkanContext::HasValidationLayer() const
{
	std::uint32_t Count = 0;
	if (vkEnumerateInstanceLayerProperties(&Count, nullptr) != VK_SUCCESS || Count == 0)
	{
		return false;
	}
	std::vector<VkLayerProperties> Available(Count);
	if (vkEnumerateInstanceLayerProperties(&Count, Available.data()) != VK_SUCCESS)
	{
		return false;
	}
	for (const VkLayerProperties& Layer : Available)
	{
		if (std::strcmp(Layer.layerName, KValidationLayerName) == 0)
		{
			return true;
		}
	}
	return false;
}

bool FVulkanContext::DeviceHasExtension(VkPhysicalDevice Physical, const char* Name) const
{
	std::uint32_t Count = 0;
	if (vkEnumerateDeviceExtensionProperties(Physical, nullptr, &Count, nullptr) != VK_SUCCESS
		|| Count == 0)
	{
		return false;
	}
	std::vector<VkExtensionProperties> Available(Count);
	if (vkEnumerateDeviceExtensionProperties(Physical, nullptr, &Count, Available.data()) != VK_SUCCESS)
	{
		return false;
	}
	for (const VkExtensionProperties& Extension : Available)
	{
		if (std::strcmp(Extension.extensionName, Name) == 0)
		{
			return true;
		}
	}
	return false;
}

std::int32_t FVulkanContext::ScorePhysicalDevice(const VkPhysicalDeviceProperties& Properties) const
{
	std::int32_t Score = 0;
	switch (Properties.deviceType)
	{
	case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   Score = 4000; break;
	case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: Score = 3000; break;
	case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    Score = 2000; break;
	case VK_PHYSICAL_DEVICE_TYPE_CPU:            Score = 1000; break;
	default:                                     Score = 500;  break;
	}
	Score += static_cast<std::int32_t>(VK_API_VERSION_MINOR(Properties.apiVersion));
	return Score;
}

std::uint32_t FVulkanContext::FindGraphicsQueueFamily(VkPhysicalDevice Physical) const
{
	std::uint32_t Count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(Physical, &Count, nullptr);
	if (Count == 0)
	{
		return UINT32_MAX;
	}
	std::vector<VkQueueFamilyProperties> Families(Count);
	vkGetPhysicalDeviceQueueFamilyProperties(Physical, &Count, Families.data());

	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		if ((Families[Index].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0)
		{
			continue;
		}
		if (Surface != VK_NULL_HANDLE && !DeviceSupportsSurface(Physical, Index))
		{
			continue;
		}
		return Index;
	}
	return UINT32_MAX;
}

std::uint32_t FVulkanContext::FindDedicatedComputeQueueFamily(VkPhysicalDevice Physical) const
{
	if (Physical == VK_NULL_HANDLE)
	{
		return UINT32_MAX;
	}

	std::uint32_t Count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(Physical, &Count, nullptr);
	if (Count == 0)
	{
		return UINT32_MAX;
	}
	std::vector<VkQueueFamilyProperties> Families(Count);
	vkGetPhysicalDeviceQueueFamilyProperties(Physical, &Count, Families.data());

	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		const VkQueueFlags Flags = Families[Index].queueFlags;
		if ((Flags & VK_QUEUE_COMPUTE_BIT) != 0 && (Flags & VK_QUEUE_GRAPHICS_BIT) == 0
			&& Families[Index].queueCount > 0)
		{
			return Index;
		}
	}
	return UINT32_MAX;
}

bool FVulkanContext::DeviceSupportsSurface(VkPhysicalDevice Physical, std::uint32_t QueueFamily) const
{
	if (Surface == VK_NULL_HANDLE)
	{
		return true;
	}
	VkBool32 bSupported = VK_FALSE;
	const VkResult Result = vkGetPhysicalDeviceSurfaceSupportKHR(Physical, QueueFamily, Surface, &bSupported);
	return Result == VK_SUCCESS && bSupported == VK_TRUE;
}

bool FVulkanContext::QueryDeviceSupport(VkInstance Owner, VkPhysicalDevice Physical,
	std::uint32_t ApiCeiling, FVulkanDeviceSupport& Support) const
{
	// The temporary probe and the final instance have separate dispatch lifetimes.
	const auto GetFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
		vkGetInstanceProcAddr(Owner, "vkGetPhysicalDeviceFeatures2"));
	const auto GetProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
		vkGetInstanceProcAddr(Owner, "vkGetPhysicalDeviceProperties2"));
	if (!GetFeatures2 || !GetProperties2)
	{
		MAHO_RHI_LOG(Error, "RHI", "Missing Vulkan 1.1 physical device queries");
		return false;
	}
	Support = {};

	VkPhysicalDeviceProperties Properties{};
	vkGetPhysicalDeviceProperties(Physical, &Properties);
	Support.ApiVersion            = Properties.apiVersion;
	Support.Limits                = Properties.limits;
	Support.MaxPushConstantBytes  = Properties.limits.maxPushConstantsSize;
	Support.MaxTextureDimension2D = Properties.limits.maxImageDimension2D;
	Support.MaxColorAttachments   = (std::min)(Properties.limits.maxColorAttachments, KMaxColorAttachments);
	const VkSampleCountFlags CombinedSamples =
		Properties.limits.framebufferColorSampleCounts & Properties.limits.framebufferDepthSampleCounts;
	std::uint32_t SampleMask = 1u;
	if ((CombinedSamples & VK_SAMPLE_COUNT_2_BIT) != 0) SampleMask |= 2u;
	if ((CombinedSamples & VK_SAMPLE_COUNT_4_BIT) != 0) SampleMask |= 4u;
	if ((CombinedSamples & VK_SAMPLE_COUNT_8_BIT) != 0) SampleMask |= 8u;
	Support.SupportedSampleCountsMask = SampleMask;

	VkPhysicalDeviceFeatures CoreFeatures{};
	vkGetPhysicalDeviceFeatures(Physical, &CoreFeatures);
	Support.bSamplerAnisotropy = CoreFeatures.samplerAnisotropy == VK_TRUE
		&& Properties.limits.maxSamplerAnisotropy > 1.0f;
	Support.MaxSamplerAnisotropy         = (std::max)(1.0f, Properties.limits.maxSamplerAnisotropy);
	Support.bExtendedStorageImageFormats = CoreFeatures.shaderStorageImageExtendedFormats == VK_TRUE;
	Support.MaxVertexClipDistances = CoreFeatures.shaderClipDistance
		? (std::min)(Properties.limits.maxClipDistances, Properties.limits.maxCombinedClipAndCullDistances) : 0u;
	Support.bMultiDrawIndirect           = CoreFeatures.multiDrawIndirect == VK_TRUE;
	Support.bDrawIndirectFirstInstance   = CoreFeatures.drawIndirectFirstInstance == VK_TRUE;
	Support.bTextureCompressionBC        = CoreFeatures.textureCompressionBC == VK_TRUE;
	Support.bTextureCompressionETC2      = CoreFeatures.textureCompressionETC2 == VK_TRUE;
	Support.bTextureCompressionASTC      = CoreFeatures.textureCompressionASTC_LDR == VK_TRUE;
	Support.bDepthClamp                  = CoreFeatures.depthClamp == VK_TRUE;
	Support.bFillModeNonSolid            = CoreFeatures.fillModeNonSolid == VK_TRUE;
	Support.bIndependentBlend            = CoreFeatures.independentBlend == VK_TRUE;

	// Query memory properties for mobile TBDR LAZILY_ALLOCATED memory availability.
	VkPhysicalDeviceMemoryProperties MemProps{};
	vkGetPhysicalDeviceMemoryProperties(Physical, &MemProps);
	for (std::uint32_t I = 0; I < MemProps.memoryTypeCount; ++I)
	{
		if ((MemProps.memoryTypes[I].propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) != 0)
		{
			Support.bLazilyAllocatedMemory = true;
			break;
		}
	}

	const bool bCanQuery12 = ApiCeiling >= VK_API_VERSION_1_2 && Properties.apiVersion >= VK_API_VERSION_1_2;
	const bool bCanQuery13 = ApiCeiling >= VK_API_VERSION_1_3 && Properties.apiVersion >= VK_API_VERSION_1_3;

	const bool bHasImageAtomicExtension =
		DeviceHasExtension(Physical, "VK_EXT_shader_image_atomic_int64");
	const bool bHasKhrDynamicRenderingExt =
		DeviceHasExtension(Physical, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
	const bool bHasKhrSync2Ext =
		DeviceHasExtension(Physical, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
	const bool bHasKhrTimelineExt =
		DeviceHasExtension(Physical, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
	Support.bPortabilitySubset = DeviceHasExtension(Physical, "VK_KHR_portability_subset");

	// Query Vulkan 1.1+ features via vkGetPhysicalDeviceFeatures2 (core in Vulkan 1.1).
	VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT ImageAtomicFeatures{};
	ImageAtomicFeatures.sType =
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT;

	VkPhysicalDeviceDynamicRenderingFeatures KhrDynFeatures{};
	KhrDynFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;

	VkPhysicalDeviceSynchronization2Features KhrSync2Features{};
	KhrSync2Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;

	VkPhysicalDeviceTimelineSemaphoreFeatures KhrTimelineFeatures{};
	KhrTimelineFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;

	VkPhysicalDeviceVulkan13Features Features13{};
	Features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;

	VkPhysicalDeviceVulkan12Features Features12{};
	Features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;

	VkPhysicalDeviceFeatures2 Features2{};
	Features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;

	void** ChainTail = &Features2.pNext;
	const auto AppendChain = [&ChainTail](auto& Struct)
	{
		Struct.pNext = nullptr;
		*ChainTail   = &Struct;
		ChainTail    = &Struct.pNext;
	};

	if (bCanQuery12)
	{
		AppendChain(Features12);
	}
	else if (bHasKhrTimelineExt)
	{
		AppendChain(KhrTimelineFeatures);
	}

	if (bCanQuery13)
	{
		AppendChain(Features13);
	}
	else
	{
		if (bHasKhrDynamicRenderingExt)
		{
			AppendChain(KhrDynFeatures);
		}
		if (bHasKhrSync2Ext)
		{
			AppendChain(KhrSync2Features);
		}
	}

	if (bHasImageAtomicExtension)
	{
		AppendChain(ImageAtomicFeatures);
	}

	GetFeatures2(Physical, &Features2);

	if (bCanQuery12)
	{
		// Update-after-bind limits also count the ordinary set 0 when both
		// layouts are present. A combined sampler consumes both descriptor classes.
		VkPhysicalDeviceVulkan12Properties P12{};
		P12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
		VkPhysicalDeviceProperties2 P2{};
		P2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
		P2.pNext = &P12;
		GetProperties2(Physical, &P2);
		constexpr auto Sampled = KMaxBindlessTextures + KMaxSampledTextureBindings;
		constexpr auto Resources = Sampled + KMaxUniformBindings + KMaxStorageBufferBindings + KMaxStorageImageBindings;
		Support.bBindless = P12.maxUpdateAfterBindDescriptorsInAllPools >= KMaxBindlessTextures
			&& P12.maxPerStageDescriptorUpdateAfterBindSamplers >= Sampled
			&& P12.maxPerStageDescriptorUpdateAfterBindSampledImages >= Sampled
			&& P12.maxDescriptorSetUpdateAfterBindSamplers >= Sampled
			&& P12.maxDescriptorSetUpdateAfterBindSampledImages >= Sampled
			&& P12.maxPerStageUpdateAfterBindResources >= Resources
			&& P12.maxPerStageDescriptorUpdateAfterBindUniformBuffers >= KMaxUniformBindings
			&& P12.maxDescriptorSetUpdateAfterBindUniformBuffers >= KMaxUniformBindings
			&& P12.maxPerStageDescriptorUpdateAfterBindStorageBuffers >= KMaxStorageBufferBindings
			&& P12.maxDescriptorSetUpdateAfterBindStorageBuffers >= KMaxStorageBufferBindings
			&& P12.maxPerStageDescriptorUpdateAfterBindStorageImages >= KMaxStorageImageBindings
			&& P12.maxDescriptorSetUpdateAfterBindStorageImages >= KMaxStorageImageBindings
			&& Features12.descriptorIndexing == VK_TRUE
			&& Features12.shaderSampledImageArrayNonUniformIndexing == VK_TRUE
			&& Features12.runtimeDescriptorArray == VK_TRUE
			&& Features12.descriptorBindingPartiallyBound == VK_TRUE
			&& Features12.descriptorBindingSampledImageUpdateAfterBind == VK_TRUE;
		Support.bBufferDeviceAddress      = Features12.bufferDeviceAddress == VK_TRUE;
		Support.bDrawIndirectCount        = Features12.drawIndirectCount == VK_TRUE;
		Support.bTimelineSemaphore        = Features12.timelineSemaphore == VK_TRUE;
		Support.bShaderBufferInt64Atomics =
			Features12.shaderBufferInt64Atomics == VK_TRUE && CoreFeatures.shaderInt64 == VK_TRUE;
		Support.bShaderImageInt64Atomics  = bHasImageAtomicExtension
			&& ImageAtomicFeatures.shaderImageInt64Atomics == VK_TRUE
			&& Support.bShaderBufferInt64Atomics;
	}
	else if (bHasKhrTimelineExt && KhrTimelineFeatures.timelineSemaphore == VK_TRUE)
	{
		Support.bTimelineSemaphore    = true;
		Support.bKhrTimelineSemaphore = true;
	}

	if (bCanQuery13)
	{
		Support.bCore13DynamicRendering = Features13.dynamicRendering == VK_TRUE;
		Support.bCore13Synchronization2 = Features13.synchronization2 == VK_TRUE;
	}
	else
	{
		Support.bKhrDynamicRendering = bHasKhrDynamicRenderingExt && KhrDynFeatures.dynamicRendering == VK_TRUE;
		Support.bKhrSynchronization2 = bHasKhrSync2Ext && KhrSync2Features.synchronization2 == VK_TRUE;
	}

	Support.bRayTracing = DeviceHasExtension(Physical, "VK_KHR_acceleration_structure")
		&& (DeviceHasExtension(Physical, "VK_KHR_ray_query")
			|| DeviceHasExtension(Physical, "VK_KHR_ray_tracing_pipeline"));
	Support.bMeshShaders = DeviceHasExtension(Physical, "VK_EXT_mesh_shader");
	return true;
}

bool FVulkanContext::CreateProbeInstance(VkInstance& OutInstance, std::uint32_t& OutProbeVersion) const
{
	OutInstance     = VK_NULL_HANDLE;
	OutProbeVersion = VK_API_VERSION_1_1;

	std::uint32_t LoaderVersion = VK_API_VERSION_1_0;
	if (!LoaderInstanceVersion(LoaderVersion))
	{
		MAHO_RHI_LOG(Error, "RHI", "vkEnumerateInstanceVersion failed; the Vulkan loader is unusable");
		return false;
	}
	if (LoaderVersion < VK_API_VERSION_1_1)
	{
		MAHO_RHI_LOG(Error, "RHI", "Vulkan loader only supports "
			<< VK_API_VERSION_MAJOR(LoaderVersion) << "."
			<< VK_API_VERSION_MINOR(LoaderVersion) << ", RHI needs at least 1.1");
		return false;
	}

	const std::uint32_t ProbeVersion = (std::min)(LoaderVersion,
		static_cast<std::uint32_t>(VK_API_VERSION_1_3));
	OutProbeVersion = ProbeVersion;

	VkApplicationInfo ApplicationInfo{};
	ApplicationInfo.sType              = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	ApplicationInfo.pApplicationName   = "MahoRHICapabilityProbe";
	ApplicationInfo.applicationVersion = 1;
	ApplicationInfo.pEngineName        = "Maho";
	ApplicationInfo.engineVersion      = 1;
	ApplicationInfo.apiVersion         = ProbeVersion;

	std::vector<const char*> ProbeExtensions;
	VkInstanceCreateInfo CreateInfo{};
	CreateInfo.sType            = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	CreateInfo.pApplicationInfo = &ApplicationInfo;
#if defined(VK_KHR_portability_enumeration) && (MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS)
	if (HasInstanceExtension(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME))
	{
		ProbeExtensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
		CreateInfo.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
	}
#endif
	CreateInfo.enabledExtensionCount   = static_cast<std::uint32_t>(ProbeExtensions.size());
	CreateInfo.ppEnabledExtensionNames = ProbeExtensions.empty() ? nullptr : ProbeExtensions.data();

	const VkResult Result = vkCreateInstance(&CreateInfo, nullptr, &OutInstance);
	if (Result != VK_SUCCESS)
	{
		OutInstance = VK_NULL_HANDLE;
		MAHO_RHI_LOG(Error, "RHI", "probe vkCreateInstance failed: " << VkResultToString(Result));
		return false;
	}
	return true;
}

FVulkanContext::FProbeCandidate FVulkanContext::ProbeHardware() const
{
	FProbeCandidate Best{};

	VkInstance    Probe        = VK_NULL_HANDLE;
	std::uint32_t ProbeVersion = VK_API_VERSION_1_1;
	if (!CreateProbeInstance(Probe, ProbeVersion))
	{
		return Best;
	}

	const auto ReleaseProbe = [](VkInstance InstanceToRelease) noexcept { vkDestroyInstance(InstanceToRelease, nullptr); };
	const std::unique_ptr<std::remove_pointer_t<VkInstance>, decltype(ReleaseProbe)> ProbeOwner(Probe, ReleaseProbe);
	std::uint32_t Count = 0;
	if (vkEnumeratePhysicalDevices(Probe, &Count, nullptr) != VK_SUCCESS || Count == 0)
	{
		MAHO_RHI_LOG(Error, "RHI", "no Vulkan physical device found");
		return Best;
	}
	std::vector<VkPhysicalDevice> Devices(Count);
	if (vkEnumeratePhysicalDevices(Probe, &Count, Devices.data()) != VK_SUCCESS)
	{
		return Best;
	}

	for (VkPhysicalDevice Candidate : Devices)
	{
		if (FindGraphicsQueueFamily(Candidate) == UINT32_MAX)
		{
			continue;
		}

		VkPhysicalDeviceProperties Properties{};
		vkGetPhysicalDeviceProperties(Candidate, &Properties);

		if (Properties.apiVersion < VK_API_VERSION_1_1)
		{
			MAHO_RHI_LOG(Error, "RHI", "skipping adapter '" << Properties.deviceName << "' (api "
				<< VK_API_VERSION_MAJOR(Properties.apiVersion) << "."
				<< VK_API_VERSION_MINOR(Properties.apiVersion) << "): Vulkan 1.1+ is required");
			continue;
		}

		FVulkanDeviceSupport Support{};
		if (!QueryDeviceSupport(Probe, Candidate, ProbeVersion, Support)) return Best;
		const std::int32_t Score = ScorePhysicalDevice(Properties);
		if (Best.bFound && Score <= Best.Score)
		{
			continue;
		}

		Best.bFound      = true;
		Best.Score       = Score;
		Best.AdapterName = Properties.deviceName;
		Best.VendorId    = Properties.vendorID;
		Best.DeviceId    = Properties.deviceID;
		Best.ApiVersion  = (std::min)(Properties.apiVersion, ProbeVersion);
		Best.Support     = Support;
	}

	if (Best.bFound)
	{
		MAHO_RHI_LOG(Info, "RHI", "probed adapter '" << Best.AdapterName << "' (api "
			<< VK_API_VERSION_MAJOR(Best.ApiVersion) << "."
			<< VK_API_VERSION_MINOR(Best.ApiVersion) << ", coreDyn="
			<< Best.Support.bCore13DynamicRendering << " khrDyn="
			<< Best.Support.bKhrDynamicRendering << " coreSync2="
			<< Best.Support.bCore13Synchronization2 << " khrSync2="
			<< Best.Support.bKhrSynchronization2 << ")");
	}
	return Best;
}

bool FVulkanContext::CreateInstance(bool bEnableValidation,
	const std::vector<const char*>& Extensions)
{
	VkApplicationInfo ApplicationInfo{};
	ApplicationInfo.sType              = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	ApplicationInfo.pApplicationName   = "MahoRHI";
	ApplicationInfo.applicationVersion = 1;
	ApplicationInfo.pEngineName        = "Maho";
	ApplicationInfo.engineVersion      = 1;
	ApplicationInfo.apiVersion         = ApiVersion;

	std::vector<const char*> Layers;
	if (bEnableValidation)
	{
		Layers.push_back(KValidationLayerName);
	}

	VkInstanceCreateInfo CreateInfo{};
	CreateInfo.sType                   = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	CreateInfo.pApplicationInfo        = &ApplicationInfo;
	CreateInfo.enabledExtensionCount   = static_cast<std::uint32_t>(Extensions.size());
	CreateInfo.ppEnabledExtensionNames = Extensions.empty() ? nullptr : Extensions.data();
	CreateInfo.enabledLayerCount       = static_cast<std::uint32_t>(Layers.size());
	CreateInfo.ppEnabledLayerNames     = Layers.empty() ? nullptr : Layers.data();
#if defined(VK_KHR_portability_enumeration) && (MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS)
	if (std::any_of(Extensions.begin(), Extensions.end(), [](const char* Name)
		{ return std::strcmp(Name, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME) == 0; }))
	{
		CreateInfo.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
	}
#endif

	const VkResult Result = vkCreateInstance(&CreateInfo, nullptr, &Instance);
	if (Result != VK_SUCCESS)
	{
		Instance = VK_NULL_HANDLE;
		MAHO_RHI_LOG(Error, "RHI", "vkCreateInstance(api " << VK_API_VERSION_MAJOR(ApiVersion) << "."
			<< VK_API_VERSION_MINOR(ApiVersion) << ") failed: " << VkResultToString(Result));
		return false;
	}
	return true;
}

void FVulkanContext::DestroySurface()
{
	if (Surface != VK_NULL_HANDLE && Instance != VK_NULL_HANDLE)
	{
		vkDestroySurfaceKHR(Instance, Surface, nullptr);
	}
	Surface = VK_NULL_HANDLE;
}

bool FVulkanContext::CreateSurfaceFromNative(const HAL::FNativeWindow& Native)
{
	if (Instance == VK_NULL_HANDLE || !bWsiEnabled)
	{
		MAHO_RHI_LOG(Error, "RHI", "CreateSurfaceFromNative called without a WSI-enabled Vulkan instance");
		return false;
	}

	DestroySurface();

#if defined(VK_USE_PLATFORM_WIN32_KHR)
	if (Native.Platform == HAL::EWindowPlatform::Windows)
	{
		if (Native.Window == nullptr || Native.Instance == nullptr)
		{
			MAHO_RHI_LOG(Error, "RHI", "Win32 native surface missing HWND or HINSTANCE");
			return false;
		}
		VkWin32SurfaceCreateInfoKHR CreateInfo{};
		CreateInfo.sType     = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
		CreateInfo.hinstance = static_cast<HINSTANCE>(Native.Instance);
		CreateInfo.hwnd      = static_cast<HWND>(Native.Window);

		const VkResult Result = vkCreateWin32SurfaceKHR(Instance, &CreateInfo, nullptr, &Surface);
		if (Result != VK_SUCCESS)
		{
			Surface = VK_NULL_HANDLE;
			MAHO_RHI_LOG(Error, "RHI", "vkCreateWin32SurfaceKHR failed: " << VkResultToString(Result));
			return false;
		}
		if (PhysicalDevice != VK_NULL_HANDLE && GraphicsFamily != UINT32_MAX
			&& !DeviceSupportsSurface(PhysicalDevice, GraphicsFamily))
		{
			MAHO_RHI_LOG(Error, "RHI", "chosen queue family "
				<< GraphicsFamily << " cannot present to new Win32 surface");
			DestroySurface();
			return false;
		}
		return true;
	}
#elif defined(VK_USE_PLATFORM_XLIB_KHR)
	if (Native.Platform == HAL::EWindowPlatform::Linux)
	{
		if (Native.Window == nullptr || Native.Instance == nullptr)
		{
			MAHO_RHI_LOG(Error, "RHI", "Xlib native surface missing Window or Display");
			return false;
		}
		VkXlibSurfaceCreateInfoKHR CreateInfo{};
		CreateInfo.sType  = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR;
		CreateInfo.dpy    = static_cast<Display*>(Native.Instance);
		CreateInfo.window = static_cast<::Window>(reinterpret_cast<std::uintptr_t>(Native.Window));

		const VkResult Result = vkCreateXlibSurfaceKHR(Instance, &CreateInfo, nullptr, &Surface);
		if (Result != VK_SUCCESS)
		{
			Surface = VK_NULL_HANDLE;
			MAHO_RHI_LOG(Error, "RHI", "vkCreateXlibSurfaceKHR failed: " << VkResultToString(Result));
			return false;
		}
		if (PhysicalDevice != VK_NULL_HANDLE && GraphicsFamily != UINT32_MAX
			&& !DeviceSupportsSurface(PhysicalDevice, GraphicsFamily))
		{
			MAHO_RHI_LOG(Error, "RHI", "chosen queue family "
				<< GraphicsFamily << " cannot present to new Xlib surface");
			DestroySurface();
			return false;
		}
		return true;
	}
#elif defined(VK_USE_PLATFORM_ANDROID_KHR)
	if (Native.Platform == HAL::EWindowPlatform::Android)
	{
		if (Native.Window == nullptr)
		{
			MAHO_RHI_LOG(Error, "RHI", "Android native surface missing ANativeWindow");
			return false;
		}
		VkAndroidSurfaceCreateInfoKHR CreateInfo{};
		CreateInfo.sType  = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
		CreateInfo.window = static_cast<ANativeWindow*>(Native.Window);

		const VkResult Result = vkCreateAndroidSurfaceKHR(Instance, &CreateInfo, nullptr, &Surface);
		if (Result != VK_SUCCESS)
		{
			Surface = VK_NULL_HANDLE;
			MAHO_RHI_LOG(Error, "RHI", "vkCreateAndroidSurfaceKHR failed: " << VkResultToString(Result));
			return false;
		}
		if (PhysicalDevice != VK_NULL_HANDLE && GraphicsFamily != UINT32_MAX
			&& !DeviceSupportsSurface(PhysicalDevice, GraphicsFamily))
		{
			MAHO_RHI_LOG(Error, "RHI", "chosen queue family "
				<< GraphicsFamily << " cannot present to new Android surface");
			DestroySurface();
			return false;
		}
		return true;
	}
#elif defined(VK_USE_PLATFORM_METAL_EXT)
	if (Native.Platform == HAL::EWindowPlatform::MacOS || Native.Platform == HAL::EWindowPlatform::IOS)
	{
		if (Native.Layer == nullptr)
		{
			MAHO_RHI_LOG(Error, "RHI", "Apple native surface missing CAMetalLayer");
			return false;
		}
		VkMetalSurfaceCreateInfoEXT CreateInfo{};
		CreateInfo.sType  = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT;
		CreateInfo.pLayer = static_cast<const CAMetalLayer*>(Native.Layer);

		const VkResult Result = vkCreateMetalSurfaceEXT(Instance, &CreateInfo, nullptr, &Surface);
		if (Result != VK_SUCCESS)
		{
			Surface = VK_NULL_HANDLE;
			MAHO_RHI_LOG(Error, "RHI", "vkCreateMetalSurfaceEXT failed: " << VkResultToString(Result));
			return false;
		}
		if (PhysicalDevice != VK_NULL_HANDLE && GraphicsFamily != UINT32_MAX
			&& !DeviceSupportsSurface(PhysicalDevice, GraphicsFamily))
		{
			MAHO_RHI_LOG(Error, "RHI", "chosen queue family "
				<< GraphicsFamily << " cannot present to new Metal surface");
			DestroySurface();
			return false;
		}
		return true;
	}
#endif

	(void)Native;
	MAHO_RHI_LOG(Error, "RHI", "windowed RHI on this platform has no matching Vulkan surface implementation");
	return false;
}

bool FVulkanContext::PickPhysicalDevice(const FProbeCandidate& Preferred, const FVulkanCapabilityMask& Mask)
{
	std::uint32_t Count = 0;
	if (vkEnumeratePhysicalDevices(Instance, &Count, nullptr) != VK_SUCCESS || Count == 0)
	{
		MAHO_RHI_LOG(Error, "RHI", "no Vulkan physical device found for the real instance");
		return false;
	}
	std::vector<VkPhysicalDevice> Devices(Count);
	if (vkEnumeratePhysicalDevices(Instance, &Count, Devices.data()) != VK_SUCCESS)
	{
		return false;
	}

	FDeviceCandidate Best{};
	for (VkPhysicalDevice Candidate : Devices)
	{
		VkPhysicalDeviceProperties Properties{};
		vkGetPhysicalDeviceProperties(Candidate, &Properties);

		if (Properties.apiVersion < VK_API_VERSION_1_1)
		{
			continue;
		}
		if (bWsiEnabled && !DeviceHasExtension(Candidate, VK_KHR_SWAPCHAIN_EXTENSION_NAME))
		{
			continue;
		}
		const std::uint32_t QueueFamily = FindGraphicsQueueFamily(Candidate);
		if (QueueFamily == UINT32_MAX)
		{
			continue;
		}

		std::int32_t Score = ScorePhysicalDevice(Properties);
		if (Properties.vendorID == Preferred.VendorId && Properties.deviceID == Preferred.DeviceId)
		{
			Score += 1000;
		}
		if (Best.Device != VK_NULL_HANDLE && Score <= Best.Score)
		{
			continue;
		}

		Best.Device      = Candidate;
		Best.VendorId    = Properties.vendorID;
		Best.DeviceId    = Properties.deviceID;
		Best.ApiVersion  = Properties.apiVersion;
		Best.QueueFamily = QueueFamily;
		Best.AdapterName = Properties.deviceName;
		Best.Score       = Score;
	}

	if (Best.Device == VK_NULL_HANDLE)
	{
		MAHO_RHI_LOG(Error, "RHI", "no physical device satisfies Vulkan 1.1+ + "
			<< (bWsiEnabled ? "swapchain present" : "headless compute"));
		return false;
	}

	PhysicalDevice = Best.Device;
	GraphicsFamily = Best.QueueFamily;
	AdapterName    = Best.AdapterName;
	VendorId       = Best.VendorId;
	DeviceId       = Best.DeviceId;
	ApiVersion     = (std::min)(ApiVersion, Best.ApiVersion);

	const std::uint32_t Dedicated = Mask.bDisableAsyncCompute
		? UINT32_MAX
		: FindDedicatedComputeQueueFamily(PhysicalDevice);
	if (Dedicated != UINT32_MAX)
	{
		ComputeFamily          = Dedicated;
		bDedicatedComputeQueue = true;
		MAHO_RHI_LOG(Info, "RHI", "dedicated async-compute queue family "
			<< Dedicated << " found (graphics is " << GraphicsFamily << ")");
	}
	else
	{
		ComputeFamily          = GraphicsFamily;
		bDedicatedComputeQueue = false;
		MAHO_RHI_LOG(Info, "RHI", "no dedicated async-compute queue active (masked="
			<< Mask.bDisableAsyncCompute << "); async compute shares main family " << GraphicsFamily);
	}
	return true;
}

bool FVulkanContext::CreateLogicalDevice(const FVulkanCapabilityMask& Mask)
{
	const float Priority = 1.0f;

	VkDeviceQueueCreateInfo QueueCreateInfo{};
	QueueCreateInfo.sType            = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	QueueCreateInfo.queueFamilyIndex = GraphicsFamily;
	QueueCreateInfo.queueCount       = 1;
	QueueCreateInfo.pQueuePriorities = &Priority;

	std::array<VkDeviceQueueCreateInfo, 2> QueueCreateInfos{ QueueCreateInfo, VkDeviceQueueCreateInfo{} };
	std::uint32_t QueueFamilyCount = 1;
	if (bDedicatedComputeQueue && ComputeFamily != GraphicsFamily)
	{
		QueueCreateInfos[1].sType            = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
		QueueCreateInfos[1].queueFamilyIndex = ComputeFamily;
		QueueCreateInfos[1].queueCount       = 1;
		QueueCreateInfos[1].pQueuePriorities = &Priority;
		QueueFamilyCount                     = 2;
	}

	std::vector<const char*> DeviceExtensions;
	if (bWsiEnabled)
	{
		DeviceExtensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
	}
	if (HardwareSupport.bPortabilitySubset)
	{
		// MoltenVK / Vulkan Portability compliance (VUID-VkDeviceCreateInfo-pProperties-04451).
		DeviceExtensions.push_back("VK_KHR_portability_subset");
	}

	bUsingCore13DynamicRendering = !Mask.bForceRenderPassFallback
		&& ApiVersion >= VK_API_VERSION_1_3 && HardwareSupport.bCore13DynamicRendering;
	bUsingKhrDynamicRendering    = !Mask.bForceRenderPassFallback
		&& !bUsingCore13DynamicRendering && HardwareSupport.bKhrDynamicRendering;

	bUsingCore13Sync2 = !Mask.bForceLegacySync
		&& ApiVersion >= VK_API_VERSION_1_3 && HardwareSupport.bCore13Synchronization2;
	bUsingKhrSync2    = !Mask.bForceLegacySync
		&& !bUsingCore13Sync2 && HardwareSupport.bKhrSynchronization2;

	const bool bEnableTimeline = !Mask.bDisableTimelineSemaphore && HardwareSupport.bTimelineSemaphore;
	bUsingCore12Timeline = bEnableTimeline && ApiVersion >= VK_API_VERSION_1_2 && !HardwareSupport.bKhrTimelineSemaphore;
	bUsingKhrTimeline    = bEnableTimeline && !bUsingCore12Timeline && HardwareSupport.bKhrTimelineSemaphore;

	const bool bEnableBindless = !Mask.bDisableBindless && HardwareSupport.bBindless && ApiVersion >= VK_API_VERSION_1_2;
	const bool bEnableBDA      = !Mask.bDisableBufferDeviceAddress && HardwareSupport.bBufferDeviceAddress && ApiVersion >= VK_API_VERSION_1_2;
	const bool bEnableDrawIndirectCount = !Mask.bDisableDrawIndirectCount && HardwareSupport.bDrawIndirectCount && ApiVersion >= VK_API_VERSION_1_2;

	VkPhysicalDeviceVulkan13Features Features13{};
	Features13.sType            = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
	Features13.dynamicRendering = bUsingCore13DynamicRendering ? VK_TRUE : VK_FALSE;
	Features13.synchronization2 = bUsingCore13Sync2 ? VK_TRUE : VK_FALSE;

	VkPhysicalDeviceDynamicRenderingFeatures KhrDynFeatures{};
	KhrDynFeatures.sType            = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;
	KhrDynFeatures.dynamicRendering = VK_TRUE;

	VkPhysicalDeviceSynchronization2Features KhrSync2Features{};
	KhrSync2Features.sType            = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
	KhrSync2Features.synchronization2 = VK_TRUE;

	VkPhysicalDeviceTimelineSemaphoreFeatures KhrTimelineFeatures{};
	KhrTimelineFeatures.sType             = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
	KhrTimelineFeatures.timelineSemaphore = VK_TRUE;

	VkPhysicalDeviceVulkan12Features Features12{};
	Features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;

	VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT ImageAtomicFeatures{};
	ImageAtomicFeatures.sType =
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT;

	void*  FeatureChain = nullptr;
	void** ChainTail    = &FeatureChain;
	const auto AppendChain = [&ChainTail](auto& Struct)
	{
		Struct.pNext = nullptr;
		*ChainTail   = &Struct;
		ChainTail    = &Struct.pNext;
	};

	if (bUsingCore13DynamicRendering || bUsingCore13Sync2)
	{
		AppendChain(Features13);
	}
	if (bUsingKhrDynamicRendering)
	{
		DeviceExtensions.push_back(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
		AppendChain(KhrDynFeatures);
	}
	if (bUsingKhrSync2)
	{
		DeviceExtensions.push_back(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
		AppendChain(KhrSync2Features);
	}
	if (bUsingKhrTimeline)
	{
		DeviceExtensions.push_back(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
		AppendChain(KhrTimelineFeatures);
	}

	const bool bEnableImageInt64Atomics = HardwareSupport.bShaderImageInt64Atomics
		&& HardwareSupport.bShaderBufferInt64Atomics && ApiVersion >= VK_API_VERSION_1_2;
	if (bEnableImageInt64Atomics)
	{
		ImageAtomicFeatures.shaderImageInt64Atomics = VK_TRUE;
		DeviceExtensions.push_back("VK_EXT_shader_image_atomic_int64");
		AppendChain(ImageAtomicFeatures);
	}

	bool bNeedFeatures12 = false;
	if (ApiVersion >= VK_API_VERSION_1_2)
	{
		if (HardwareSupport.bShaderBufferInt64Atomics)
		{
			Features12.shaderBufferInt64Atomics = VK_TRUE;
			bNeedFeatures12                     = true;
		}
		if (bEnableDrawIndirectCount)
		{
			Features12.drawIndirectCount = VK_TRUE;
			bNeedFeatures12              = true;
		}
		if (bUsingCore12Timeline)
		{
			Features12.timelineSemaphore = VK_TRUE;
			bNeedFeatures12              = true;
		}
		if (bEnableBindless)
		{
			Features12.descriptorIndexing                           = VK_TRUE;
			Features12.shaderSampledImageArrayNonUniformIndexing    = VK_TRUE;
			Features12.runtimeDescriptorArray                       = VK_TRUE;
			Features12.descriptorBindingPartiallyBound              = VK_TRUE;
			Features12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
			bNeedFeatures12                                         = true;
		}
		if (bEnableBDA)
		{
			Features12.bufferDeviceAddress = VK_TRUE;
			bNeedFeatures12                = true;
		}
	}
	if (bNeedFeatures12)
	{
		AppendChain(Features12);
	}

	VkPhysicalDeviceFeatures CoreFeatures{};
	CoreFeatures.samplerAnisotropy = HardwareSupport.bSamplerAnisotropy ? VK_TRUE : VK_FALSE;
	CoreFeatures.shaderStorageImageExtendedFormats =
		HardwareSupport.bExtendedStorageImageFormats ? VK_TRUE : VK_FALSE;
	CoreFeatures.shaderInt64              =
		(HardwareSupport.bShaderBufferInt64Atomics && ApiVersion >= VK_API_VERSION_1_2) ? VK_TRUE : VK_FALSE;
	CoreFeatures.textureCompressionBC     = HardwareSupport.bTextureCompressionBC ? VK_TRUE : VK_FALSE;
	CoreFeatures.textureCompressionETC2   = HardwareSupport.bTextureCompressionETC2 ? VK_TRUE : VK_FALSE;
	CoreFeatures.textureCompressionASTC_LDR = HardwareSupport.bTextureCompressionASTC ? VK_TRUE : VK_FALSE;
	CoreFeatures.depthClamp               = HardwareSupport.bDepthClamp ? VK_TRUE : VK_FALSE;
	CoreFeatures.fillModeNonSolid         = HardwareSupport.bFillModeNonSolid ? VK_TRUE : VK_FALSE;
	CoreFeatures.independentBlend         = HardwareSupport.bIndependentBlend ? VK_TRUE : VK_FALSE;
	CoreFeatures.shaderClipDistance       = HardwareSupport.MaxVertexClipDistances ? VK_TRUE : VK_FALSE;
	CoreFeatures.multiDrawIndirect         = HardwareSupport.bMultiDrawIndirect ? VK_TRUE : VK_FALSE;
	CoreFeatures.drawIndirectFirstInstance = HardwareSupport.bDrawIndirectFirstInstance ? VK_TRUE : VK_FALSE;

	VkDeviceCreateInfo CreateInfo{};
	CreateInfo.sType                   = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	CreateInfo.pNext                   = FeatureChain;
	CreateInfo.queueCreateInfoCount    = QueueFamilyCount;
	CreateInfo.pQueueCreateInfos       = QueueCreateInfos.data();
	CreateInfo.enabledExtensionCount   = static_cast<std::uint32_t>(DeviceExtensions.size());
	CreateInfo.ppEnabledExtensionNames = DeviceExtensions.empty() ? nullptr : DeviceExtensions.data();
	CreateInfo.pEnabledFeatures        = &CoreFeatures;

	const VkResult Result = vkCreateDevice(PhysicalDevice, &CreateInfo, nullptr, &Device);
	if (Result != VK_SUCCESS)
	{
		Device = VK_NULL_HANDLE;
		MAHO_RHI_LOG(Error, "RHI", "vkCreateDevice failed: " << VkResultToString(Result));
		return false;
	}

	if (!ResolveDynamicFunctions(bEnableBDA, bEnableDrawIndirectCount)) return false;

	vkGetDeviceQueue(Device, GraphicsFamily, 0, &GraphicsQueue);
	if (GraphicsQueue == VK_NULL_HANDLE)
	{
		return false;
	}

	ComputeQueue = GraphicsQueue;
	if (bDedicatedComputeQueue && ComputeFamily != GraphicsFamily)
	{
		VkQueue DedicatedQueue = VK_NULL_HANDLE;
		vkGetDeviceQueue(Device, ComputeFamily, 0, &DedicatedQueue);
		if (DedicatedQueue != VK_NULL_HANDLE)
		{
			ComputeQueue = DedicatedQueue;
		}
		else
		{
			MAHO_RHI_LOG(Warn, "RHI", "vkGetDeviceQueue(compute family "
				<< ComputeFamily << ") returned null; falling back");
			ComputeFamily          = GraphicsFamily;
			bDedicatedComputeQueue = false;
		}
	}
	return true;
}

bool FVulkanContext::ResolveDynamicFunctions(bool bEnableBDA, bool bEnableDrawIndirectCount)
{
	DynFns = FVulkanDynamicFunctions{};
	if (Device == VK_NULL_HANDLE)
	{
		return false;
	}
	DynFns.GetBufferMemoryRequirements2 = reinterpret_cast<PFN_vkGetBufferMemoryRequirements2>(
		vkGetDeviceProcAddr(Device, "vkGetBufferMemoryRequirements2"));
	DynFns.GetImageMemoryRequirements2 = reinterpret_cast<PFN_vkGetImageMemoryRequirements2>(
		vkGetDeviceProcAddr(Device, "vkGetImageMemoryRequirements2"));
	if (!DynFns.GetBufferMemoryRequirements2 || !DynFns.GetImageMemoryRequirements2)
	{
		MAHO_RHI_LOG(Error, "RHI", "Missing Vulkan 1.1 memory requirements queries");
		return false;
	}
	if (bEnableBDA)
		DynFns.GetBufferDeviceAddress = reinterpret_cast<PFN_vkGetBufferDeviceAddress>(
			vkGetDeviceProcAddr(Device, "vkGetBufferDeviceAddress"));
	if (bEnableDrawIndirectCount)
		DynFns.CmdDrawIndexedIndirectCount = reinterpret_cast<PFN_vkCmdDrawIndexedIndirectCount>(
			vkGetDeviceProcAddr(Device, "vkCmdDrawIndexedIndirectCount"));

	if (bUsingCore13DynamicRendering)
	{
		DynFns.CmdBeginRendering = reinterpret_cast<PFN_vkCmdBeginRendering>(
			vkGetDeviceProcAddr(Device, "vkCmdBeginRendering"));
		DynFns.CmdEndRendering = reinterpret_cast<PFN_vkCmdEndRendering>(
			vkGetDeviceProcAddr(Device, "vkCmdEndRendering"));
	}
	else if (bUsingKhrDynamicRendering)
	{
		DynFns.CmdBeginRendering = reinterpret_cast<PFN_vkCmdBeginRendering>(
			vkGetDeviceProcAddr(Device, "vkCmdBeginRenderingKHR"));
		DynFns.CmdEndRendering = reinterpret_cast<PFN_vkCmdEndRendering>(
			vkGetDeviceProcAddr(Device, "vkCmdEndRenderingKHR"));
	}
	DynFns.bUseDynamicRendering = (DynFns.CmdBeginRendering != nullptr && DynFns.CmdEndRendering != nullptr);

	if (bUsingCore13Sync2)
	{
		DynFns.CmdPipelineBarrier2 = reinterpret_cast<PFN_vkCmdPipelineBarrier2>(
			vkGetDeviceProcAddr(Device, "vkCmdPipelineBarrier2"));
		DynFns.QueueSubmit2 = reinterpret_cast<PFN_vkQueueSubmit2>(
			vkGetDeviceProcAddr(Device, "vkQueueSubmit2"));
	}
	else if (bUsingKhrSync2)
	{
		DynFns.CmdPipelineBarrier2 = reinterpret_cast<PFN_vkCmdPipelineBarrier2>(
			vkGetDeviceProcAddr(Device, "vkCmdPipelineBarrier2KHR"));
		DynFns.QueueSubmit2 = reinterpret_cast<PFN_vkQueueSubmit2>(
			vkGetDeviceProcAddr(Device, "vkQueueSubmit2KHR"));
	}
	DynFns.bUseSync2 = (DynFns.CmdPipelineBarrier2 != nullptr && DynFns.QueueSubmit2 != nullptr);
	return true;
}

bool FVulkanContext::CreatePipelineCache()
{
	DestroyPipelineCache();
	if (Device == VK_NULL_HANDLE)
	{
		return false;
	}

	VkPipelineCacheCreateInfo CreateInfo{};
	CreateInfo.sType           = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
	CreateInfo.initialDataSize = 0;
	CreateInfo.pInitialData    = nullptr;

	const VkResult Result = vkCreatePipelineCache(Device, &CreateInfo, nullptr, &PipelineCache);
	if (Result != VK_SUCCESS)
	{
		PipelineCache = VK_NULL_HANDLE;
		MAHO_RHI_LOG(Error, "RHI", "vkCreatePipelineCache failed: " << VkResultToString(Result));
		return false;
	}
	return true;
}

void FVulkanContext::DestroyPipelineCache()
{
	if (PipelineCache != VK_NULL_HANDLE && Device != VK_NULL_HANDLE)
	{
		vkDestroyPipelineCache(Device, PipelineCache, nullptr);
	}
	PipelineCache = VK_NULL_HANDLE;
}

bool FVulkanContext::CreateAllocator()
{
	VmaVulkanFunctions Functions{};
	Functions.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
	Functions.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
	Functions.vkGetBufferMemoryRequirements2KHR = DynFns.GetBufferMemoryRequirements2;
	Functions.vkGetImageMemoryRequirements2KHR = DynFns.GetImageMemoryRequirements2;
	Functions.vkBindBufferMemory2KHR = reinterpret_cast<PFN_vkBindBufferMemory2>(
		vkGetDeviceProcAddr(Device, "vkBindBufferMemory2"));
	Functions.vkBindImageMemory2KHR = reinterpret_cast<PFN_vkBindImageMemory2>(
		vkGetDeviceProcAddr(Device, "vkBindImageMemory2"));
	Functions.vkGetPhysicalDeviceMemoryProperties2KHR = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(
		vkGetInstanceProcAddr(Instance, "vkGetPhysicalDeviceMemoryProperties2"));
	if (!Functions.vkBindBufferMemory2KHR || !Functions.vkBindImageMemory2KHR
		|| !Functions.vkGetPhysicalDeviceMemoryProperties2KHR)
	{
		MAHO_RHI_LOG(Error, "RHI", "Missing Vulkan 1.1 allocator functions");
		return false;
	}
	VmaAllocatorCreateInfo CreateInfo{};
	CreateInfo.pVulkanFunctions = &Functions;
	CreateInfo.physicalDevice   = PhysicalDevice;
	CreateInfo.device           = Device;
	CreateInfo.instance         = Instance;
	CreateInfo.vulkanApiVersion = ApiVersion;
	if (Caps.bBufferDeviceAddress)
	{
		CreateInfo.flags |= VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
	}

	const VkResult Result = vmaCreateAllocator(&CreateInfo, &Allocator);
	if (Result != VK_SUCCESS)
	{
		Allocator = VK_NULL_HANDLE;
		MAHO_RHI_LOG(Error, "RHI", "vmaCreateAllocator failed: " << VkResultToString(Result));
		return false;
	}
	return true;
}

void FVulkanContext::FillCapabilities(const FVulkanCapabilityMask& Mask)
{
	Caps                                = FRHICapabilities{};
	Caps.ApiVersion                     = ApiVersion;
	Caps.bReadOnlyDepthAttachment      = DynFns.bUseDynamicRendering || GetApiVersion() >= VK_API_VERSION_1_3;
	Caps.bNativeRenderingScopes         = DynFns.bUseDynamicRendering;
	Caps.ShaderFormat                   = ERHIShaderFormat::SpirV;
	Caps.bSamplerAnisotropy             = HardwareSupport.bSamplerAnisotropy;
	const auto& Limits                  = HardwareSupport.Limits;
	Caps.MaxIndirectDrawCount           = HardwareSupport.bMultiDrawIndirect ? Limits.maxDrawIndirectCount : 1u;
	Caps.MaxUniformBufferRange          = Limits.maxUniformBufferRange;
	Caps.MinUniformBufferOffsetAlignment = Limits.minUniformBufferOffsetAlignment;
	Caps.MaxStorageBufferRange          = Limits.maxStorageBufferRange;
	Caps.MinStorageBufferOffsetAlignment = Limits.minStorageBufferOffsetAlignment;
	Caps.MaxComputeWorkGroupCount       = std::to_array(Limits.maxComputeWorkGroupCount);
	Caps.MaxComputeWorkGroupSize        = std::to_array(Limits.maxComputeWorkGroupSize);
	Caps.MaxComputeWorkGroupInvocations = Limits.maxComputeWorkGroupInvocations;
	Caps.bFineGrainedBarriers           = DynFns.bUseSync2;
	Caps.bBindless                      = !Mask.bDisableBindless && ApiVersion >= VK_API_VERSION_1_2 && HardwareSupport.bBindless;
	Caps.bBufferDeviceAddress           = DynFns.GetBufferDeviceAddress != nullptr;
	// Enumeration alone does not enable these extensions or expose their commands.
	Caps.bRayTracing                    = false;
	Caps.bMeshShaders                   = false;
	Caps.bExtendedStorageImageFormats   = HardwareSupport.bExtendedStorageImageFormats;
	Caps.bDrawIndirectFirstInstance     = HardwareSupport.bDrawIndirectFirstInstance;
	Caps.MaxVertexClipDistances         = HardwareSupport.MaxVertexClipDistances;
	Caps.bMultiDrawIndirect             = HardwareSupport.bMultiDrawIndirect;
	Caps.bDrawIndirectCount             = DynFns.CmdDrawIndexedIndirectCount != nullptr;
	Caps.bShaderBufferInt64Atomics      = ApiVersion >= VK_API_VERSION_1_2 && HardwareSupport.bShaderBufferInt64Atomics;
	Caps.bShaderImageInt64Atomics       = ApiVersion >= VK_API_VERSION_1_2 && HardwareSupport.bShaderImageInt64Atomics;
	Caps.bTextureCompressionBC          = HardwareSupport.bTextureCompressionBC;
	Caps.bTextureCompressionETC2        = HardwareSupport.bTextureCompressionETC2;
	Caps.bTextureCompressionASTC        = HardwareSupport.bTextureCompressionASTC;
	Caps.bDepthClamp                    = HardwareSupport.bDepthClamp;
	Caps.bFillModeNonSolid              = HardwareSupport.bFillModeNonSolid;
	Caps.bIndependentBlend              = HardwareSupport.bIndependentBlend;
	Caps.MaxColorAttachments            = HardwareSupport.MaxColorAttachments;
	Caps.SupportedSampleCountsMask      = HardwareSupport.SupportedSampleCountsMask;
	Caps.bSupportsAsyncComputeBatches = bDedicatedComputeQueue
		&& (bUsingCore12Timeline || bUsingKhrTimeline);
	Caps.MaxBindlessTextures            = Caps.bBindless ? KMaxBindlessTextures : 0u;
	Caps.MaxPushConstantBytes           = HardwareSupport.MaxPushConstantBytes;
	Caps.MaxTextureDimension2D          = HardwareSupport.MaxTextureDimension2D;
	Caps.bSupportsLazilyAllocatedMemory = HardwareSupport.bLazilyAllocatedMemory;
	Caps.bSupportsDirectSwapchainRender = bWsiEnabled;
}

bool FVulkanContext::Initialize(bool bHeadlessMode, const FVulkanCapabilityMask& CapabilityMask,
	bool bEnableValidation, const HAL::FNativeWindow* InitialNative, std::size_t InFramesInFlight)
{
	Fault.store(ERHIDeviceFault::None, std::memory_order_release);
	if (IsInitialized())
	{
		return true;
	}

	bHeadless      = bHeadlessMode;
	bWsiEnabled    = !bHeadlessMode;
	FramesInFlight = InFramesInFlight;
	{
		const std::lock_guard Lock(ValidationLogMutex);
		RecentValidationMessages.clear();
		ValidationErrors.store(0, std::memory_order_relaxed);
		ValidationWarnings.store(0, std::memory_order_relaxed);
	}

	const FProbeCandidate Probe = ProbeHardware();
	if (!Probe.bFound)
	{
		return false;
	}
	HardwareSupport = Probe.Support;

	ApiVersion = (std::max)(static_cast<std::uint32_t>(VK_API_VERSION_1_1),
		(std::min)(Probe.ApiVersion, static_cast<std::uint32_t>(VK_API_VERSION_1_3)));

	bool bUseValidation = false;
#if MAHO_DO_CHECK
	bUseValidation = bEnableValidation && HasValidationLayer()
		&& HasInstanceExtension(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
	if (bEnableValidation && !bUseValidation)
	{
		MAHO_RHI_LOG(Warn, "RHI", "r.RHI.Validation=1 but VK_LAYER_KHRONOS_validation/VK_EXT_debug_utils "
			"is unavailable; continuing without validation");
	}
#else
	(void)bEnableValidation;
#endif

	std::vector<const char*> InstanceExtensions;
	if (bUseValidation)
	{
		InstanceExtensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
	}
	if (bWsiEnabled)
	{
		InstanceExtensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
#if defined(VK_USE_PLATFORM_WIN32_KHR)
		InstanceExtensions.push_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
#elif defined(VK_USE_PLATFORM_XLIB_KHR)
		InstanceExtensions.push_back(VK_KHR_XLIB_SURFACE_EXTENSION_NAME);
#elif defined(VK_USE_PLATFORM_ANDROID_KHR)
		InstanceExtensions.push_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
#elif defined(VK_USE_PLATFORM_METAL_EXT)
		InstanceExtensions.push_back(VK_EXT_METAL_SURFACE_EXTENSION_NAME);
#else
		MAHO_RHI_LOG(Error, "RHI", "windowed RHI on this platform has no surface extension");
		return false;
#endif
	}

#if defined(VK_KHR_portability_enumeration) && (MAHO_PLATFORM_MACOS || MAHO_PLATFORM_IOS)
	if (HasInstanceExtension(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME))
	{
		InstanceExtensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
	}
#endif
	if (!CreateInstance(bUseValidation, InstanceExtensions))
	{
		return false;
	}
	bValidationEnabled = bUseValidation;

	if (bUseValidation && !CreateValidationMessenger())
	{
		MAHO_RHI_LOG(Warn, "RHI", "VK_EXT_debug_utils messenger creation failed; validation is silent");
		bValidationEnabled = false;
	}

	if (bWsiEnabled && InitialNative != nullptr)
	{
		if (!CreateSurfaceFromNative(*InitialNative))
		{
			Shutdown();
			return false;
		}
	}

	if (!PickPhysicalDevice(Probe, CapabilityMask))
	{
		Shutdown();
		return false;
	}

	if (!QueryDeviceSupport(Instance, PhysicalDevice, ApiVersion, HardwareSupport)
		|| !CreateLogicalDevice(CapabilityMask))
	{
		Shutdown();
		return false;
	}
	FillCapabilities(CapabilityMask);

	if (!CreatePipelineCache())
	{
		MAHO_RHI_LOG(Warn, "RHI", "no persistent VkPipelineCache on this device");
	}
	if (!CreateAllocator())
	{
		Shutdown();
		return false;
	}

	MAHO_RHI_LOG(Info, "RHI", "device ready: '" << AdapterName << "' api="
		<< VK_API_VERSION_MAJOR(ApiVersion) << "." << VK_API_VERSION_MINOR(ApiVersion) << " wsi="
		<< bWsiEnabled << " dynamicRendering=" << Caps.bNativeRenderingScopes << " renderPassFallback="
		<< !Caps.bNativeRenderingScopes << " sync2=" << Caps.bFineGrainedBarriers << " asyncBatches="
		<< Caps.bSupportsAsyncComputeBatches << " bindless=" << Caps.bBindless << " bda="
		<< Caps.bBufferDeviceAddress << " raytracing=" << Caps.bRayTracing << " meshshaders="
		<< Caps.bMeshShaders << " validation=" << bValidationEnabled << " lazilyAllocated="
		<< Caps.bSupportsLazilyAllocatedMemory << " dedicatedAsyncCompute=" << bDedicatedComputeQueue);
	return true;
}

bool FVulkanContext::CreateValidationMessenger()
{
	const auto CreateMessenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
		vkGetInstanceProcAddr(Instance, "vkCreateDebugUtilsMessengerEXT"));
	if (CreateMessenger == nullptr)
	{
		return false;
	}

	VkDebugUtilsMessengerCreateInfoEXT CreateInfo{};
	CreateInfo.sType           = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
	CreateInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT
		| VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT
		| VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT
		| VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
	CreateInfo.messageType     = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT
		| VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT
		| VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
	CreateInfo.pfnUserCallback = &FVulkanContext::DebugCallback;
	CreateInfo.pUserData       = this;

	return CreateMessenger(Instance, &CreateInfo, nullptr, &DebugMessenger) == VK_SUCCESS;
}

void FVulkanContext::DestroyValidationMessenger()
{
	if (DebugMessenger == VK_NULL_HANDLE)
	{
		return;
	}
	const auto DestroyMessenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
		vkGetInstanceProcAddr(Instance, "vkDestroyDebugUtilsMessengerEXT"));
	if (DestroyMessenger != nullptr)
	{
		DestroyMessenger(Instance, DebugMessenger, nullptr);
	}
	DebugMessenger = VK_NULL_HANDLE;
}

VKAPI_ATTR VkBool32 VKAPI_CALL FVulkanContext::DebugCallback(
	VkDebugUtilsMessageSeverityFlagBitsEXT      Severity,
	VkDebugUtilsMessageTypeFlagsEXT             Type,
	const VkDebugUtilsMessengerCallbackDataEXT* Data,
	void*                                       UserData)
{
	auto* Context = static_cast<FVulkanContext*>(UserData);
	if (Context == nullptr || Data == nullptr)
	{
		return VK_FALSE;
	}

	const char* Message = Data->pMessage != nullptr ? Data->pMessage : "";
	const char* IdName  = Data->pMessageIdName != nullptr ? Data->pMessageIdName : "Vulkan";

	const bool Error = (Severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0;
	if (!Error && !(Severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)) return VK_FALSE;
	(Error ? Context->ValidationErrors : Context->ValidationWarnings).fetch_add(1, std::memory_order_relaxed);
	try
	{
		const std::lock_guard Lock(Context->ValidationLogMutex);
		Context->RecentValidationMessages.push_back(FRHIValidationMessage{ Error, IdName, Message });
		if (Context->RecentValidationMessages.size() > 64u) Context->RecentValidationMessages.pop_front();
	}
	catch (...) { ReportError("RHI could not retain a validation message"); }
	if (Error) { MAHO_RHI_LOG(Error, "RHI.Validation", "[" << IdName << "] " << Message); }
	else { MAHO_RHI_LOG(Warn, "RHI.Validation", "[" << IdName << "] " << Message); }

	(void)Type;
#if !MAHO_WITH_LOGGING
	(void)Message;
	(void)IdName;
#endif
	return VK_FALSE;
}

void FVulkanContext::CopyRecentValidationMessages(std::vector<FRHIValidationMessage>& OutMessages) const
{
	const std::lock_guard Lock(ValidationLogMutex);
	OutMessages.assign(RecentValidationMessages.begin(), RecentValidationMessages.end());
}

void FVulkanContext::Shutdown()
{
	if (Device != VK_NULL_HANDLE)
	{
		// The owner has drained the device or confirmed device loss before teardown.
	}

	if (Allocator != VK_NULL_HANDLE)
	{
		vmaDestroyAllocator(Allocator);
		Allocator = VK_NULL_HANDLE;
	}
	DestroyPipelineCache();
	if (Device != VK_NULL_HANDLE)
	{
		vkDestroyDevice(Device, nullptr);
		Device        = VK_NULL_HANDLE;
		GraphicsQueue = VK_NULL_HANDLE;
	}
	DestroySurface();
	DestroyValidationMessenger();
	if (Instance != VK_NULL_HANDLE)
	{
		vkDestroyInstance(Instance, nullptr);
		Instance = VK_NULL_HANDLE;
	}

	PhysicalDevice         = VK_NULL_HANDLE;
	GraphicsFamily         = UINT32_MAX;
	ComputeQueue           = VK_NULL_HANDLE;
	ComputeFamily          = UINT32_MAX;
	bDedicatedComputeQueue = false;
	VendorId               = 0;
	DeviceId               = 0;
	bHeadless              = false;
	bWsiEnabled            = false;
	bValidationEnabled     = false;
	FramesInFlight         = 0;
	AdapterName.clear();
	Caps                   = FRHICapabilities{};
	HardwareSupport        = FVulkanDeviceSupport{};
	DynFns                 = FVulkanDynamicFunctions{};
	bUsingCore13DynamicRendering = false;
	bUsingKhrDynamicRendering    = false;
	bUsingCore13Sync2            = false;
	bUsingKhrSync2               = false;
	bUsingCore12Timeline         = false;
	bUsingKhrTimeline            = false;
}

} // namespace Maho::RHI
