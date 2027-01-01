// Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Vulkan instance / physical-device / logical-device / VMA / WSI surface ownership (`FVulkanContext`).
/// @note PRIVATE to MahoRHI. Supports headless devices as well as dynamic surface attach/detach via
///       `HAL::FNativeWindow` across all five platforms (Windows Win32, Linux Xlib, Android ANativeWindow,
///       macOS/iOS CAMetalLayer).
#pragma once

#if defined(_MSC_VER)
#	pragma warning(push, 0)
#endif
#include <vk_mem_alloc.h>
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

#include "VulkanTypes.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace Maho::RHI
{

/// @brief Capability override mask driven by `r.RHI.*` CVars for deterministic target-device testing
///        (e.g. testing Android Vulkan 1.1 `VkRenderPass` + Legacy Sync fallback on a desktop Vulkan 1.3 GPU).
struct FVulkanCapabilityMask
{
	bool bForceRenderPassFallback   = false;
	bool bForceLegacySync           = false;
	bool bDisableBindless           = false;
	bool bDisableBufferDeviceAddress = false;
	bool bDisableAsyncCompute       = false;
	bool bDisableDrawIndirectCount  = false;
	bool bDisableTimelineSemaphore  = false;
};

struct FVulkanDeviceSupport
{
	bool             bCore13DynamicRendering      = false;
	bool             bKhrDynamicRendering         = false;
	bool             bCore13Synchronization2      = false;
	bool             bKhrSynchronization2         = false;
	bool             bPortabilitySubset           = false;
	bool             bBindless                    = false;
	bool             bBufferDeviceAddress         = false;
	bool             bRayTracing                  = false;
	bool             bMeshShaders                 = false;
	bool             bSamplerAnisotropy           = false;
	float            MaxSamplerAnisotropy         = 1.0f;
	bool             bExtendedStorageImageFormats = false;
	VkPhysicalDeviceLimits Limits{};
	std::uint32_t    MaxVertexClipDistances        = 0;
	bool             bDrawIndirectFirstInstance   = false;
	bool             bMultiDrawIndirect           = false;
	bool             bDrawIndirectCount           = false;
	bool             bShaderBufferInt64Atomics    = false;
	bool             bShaderImageInt64Atomics     = false;
	bool             bTextureCompressionBC        = false;
	bool             bTextureCompressionETC2      = false;
	bool             bTextureCompressionASTC      = false;
	bool             bDepthClamp                  = false;
	bool             bFillModeNonSolid            = false;
	bool             bIndependentBlend            = false;
	bool             bTimelineSemaphore           = false;
	bool             bKhrTimelineSemaphore        = false;
	bool             bLazilyAllocatedMemory       = false;
	std::uint32_t    MaxColorAttachments          = 4;
	std::uint32_t    SupportedSampleCountsMask    = 1u;
	std::uint32_t    MaxPushConstantBytes         = 128;
	std::uint32_t    MaxTextureDimension2D        = 4096;
	std::uint32_t    ApiVersion                   = VK_API_VERSION_1_1;
};

class FVulkanContext
{
public:
	FVulkanContext() = default;
	~FVulkanContext();

	FVulkanContext(const FVulkanContext&)            = delete;
	FVulkanContext& operator=(const FVulkanContext&) = delete;

	/// @brief Probes the hardware and creates instance / optional surface / device / VMA.
	/// @param bHeadless        When true, creates a pure compute/offscreen device without WSI extensions.
	///                         When false, enables platform WSI instance extensions and VK_KHR_swapchain
	///                         so presentation surfaces can be created/recreated dynamically.
	/// @param CapabilityMask   Optional CVar overrides to disable capabilities or force fallback paths.
	/// @param InitialNative    Optional initial native window handle (may be null even when !bHeadless,
	///                         e.g. if the window is currently hidden/not yet presentable).
	bool Initialize(bool bHeadless, const FVulkanCapabilityMask& CapabilityMask, bool bEnableValidation,
		const HAL::FNativeWindow* InitialNative, std::size_t FramesInFlight);

	void Shutdown();

	/// @brief Creates (or replaces) `VkSurfaceKHR` for `Native` on an already-initialized WSI-capable device.
	///        Caller must have already destroyed any swapchain referencing the old surface and waited GPU idle.
	[[nodiscard]] bool CreateSurfaceFromNative(const HAL::FNativeWindow& Native);

	/// @brief Destroys the current `VkSurfaceKHR` (caller must destroy the swapchain first).
	void DestroySurface();

	[[nodiscard]] bool IsInitialized() const noexcept { return Device != VK_NULL_HANDLE; }

	[[nodiscard]] VkInstance                  GetInstance() const noexcept { return Instance; }
	[[nodiscard]] VkPhysicalDevice            GetPhysicalDevice() const noexcept { return PhysicalDevice; }
	[[nodiscard]] VkDevice                    GetDevice() const noexcept { return Device; }
	[[nodiscard]] VkQueue                     GetGraphicsQueue() const noexcept { return GraphicsQueue; }
	[[nodiscard]] VkSurfaceKHR                GetSurface() const noexcept { return Surface; }
	[[nodiscard]] std::uint32_t               GetGraphicsFamily() const noexcept { return GraphicsFamily; }
	[[nodiscard]] VkQueue                     GetComputeQueue() const noexcept { return ComputeQueue; }
	[[nodiscard]] std::uint32_t               GetComputeFamily() const noexcept { return ComputeFamily; }
	[[nodiscard]] bool                        HasDedicatedComputeQueue() const noexcept { return bDedicatedComputeQueue; }
	[[nodiscard]] VkPipelineCache             GetPipelineCache() const noexcept { return PipelineCache; }
	[[nodiscard]] std::uint32_t               GetVendorId() const noexcept { return VendorId; }
	[[nodiscard]] std::uint32_t               GetDeviceId() const noexcept { return DeviceId; }
	[[nodiscard]] VmaAllocator                GetAllocator() const noexcept { return Allocator; }
	[[nodiscard]] std::uint32_t               GetApiVersion() const noexcept { return ApiVersion; }
	[[nodiscard]] bool                        IsHeadless() const noexcept { return bHeadless; }
	[[nodiscard]] bool                        IsWsiEnabled() const noexcept { return bWsiEnabled; }
	[[nodiscard]] bool                        IsValidationEnabled() const noexcept { return bValidationEnabled; }
	[[nodiscard]] const FRHICapabilities&        Capabilities() const noexcept { return Caps; }
	[[nodiscard]] const FVulkanDeviceSupport&    Support() const noexcept { return HardwareSupport; }
	[[nodiscard]] const FVulkanDynamicFunctions& DynamicFunctions() const noexcept { return DynFns; }
	[[nodiscard]] const std::string&             GetAdapterName() const noexcept { return AdapterName; }

	[[nodiscard]] std::uint64_t ValidationErrorCount() const noexcept
	{
		return ValidationErrors.load(std::memory_order_relaxed);
	}

	[[nodiscard]] std::uint64_t ValidationWarningCount() const noexcept
	{
		return ValidationWarnings.load(std::memory_order_relaxed);
	}

	void CopyRecentValidationMessages(std::vector<FRHIValidationMessage>& OutMessages) const;

	[[nodiscard]] VkResult WaitDeviceIdle() const;
	[[nodiscard]] bool CheckExecution(VkResult Result) const noexcept;
	[[nodiscard]] ERHIDeviceFault GetFault() const noexcept { return Fault.load(std::memory_order_acquire); }

private:
	mutable std::atomic<ERHIDeviceFault> Fault{ ERHIDeviceFault::None };

private:
	struct FProbeCandidate
	{
		FVulkanDeviceSupport Support{};
		std::string          AdapterName;
		std::uint32_t        VendorId   = 0;
		std::uint32_t        DeviceId   = 0;
		std::uint32_t        ApiVersion = VK_API_VERSION_1_0;
		std::int32_t         Score      = 0;
		bool                 bFound     = false;
	};

	struct FDeviceCandidate
	{
		VkPhysicalDevice Device      = VK_NULL_HANDLE;
		std::uint32_t    VendorId    = 0;
		std::uint32_t    DeviceId    = 0;
		std::uint32_t    ApiVersion  = VK_API_VERSION_1_0;
		std::uint32_t    QueueFamily = UINT32_MAX;
		std::string      AdapterName;
		std::int32_t     Score       = 0;
	};

	[[nodiscard]] FProbeCandidate      ProbeHardware() const;
	[[nodiscard]] bool QueryDeviceSupport(VkInstance Owner, VkPhysicalDevice Physical, std::uint32_t ApiCeiling,
		FVulkanDeviceSupport& Support) const;
	[[nodiscard]] std::int32_t         ScorePhysicalDevice(const VkPhysicalDeviceProperties& Properties) const;
	[[nodiscard]] std::uint32_t        FindGraphicsQueueFamily(VkPhysicalDevice Physical) const;
	[[nodiscard]] std::uint32_t        FindDedicatedComputeQueueFamily(VkPhysicalDevice Physical) const;
	[[nodiscard]] bool                 DeviceSupportsSurface(VkPhysicalDevice Physical, std::uint32_t QueueFamily) const;
	[[nodiscard]] bool                 DeviceHasExtension(VkPhysicalDevice Physical, const char* Name) const;

	[[nodiscard]] bool LoaderInstanceVersion(std::uint32_t& OutVersion) const;
	[[nodiscard]] bool CreateProbeInstance(VkInstance& OutInstance, std::uint32_t& OutProbeVersion) const;
	[[nodiscard]] bool CreateInstance(bool bEnableValidation, const std::vector<const char*>& Extensions);
	[[nodiscard]] bool PickPhysicalDevice(const FProbeCandidate& Preferred, const FVulkanCapabilityMask& Mask);
	[[nodiscard]] bool CreateLogicalDevice(const FVulkanCapabilityMask& Mask);
	[[nodiscard]] bool ResolveDynamicFunctions(bool bEnableBDA, bool bEnableDrawIndirectCount);
	[[nodiscard]] bool CreatePipelineCache();
	void               DestroyPipelineCache();
	[[nodiscard]] bool CreateAllocator();
	void               DestroyValidationMessenger();
	void               FillCapabilities(const FVulkanCapabilityMask& Mask);

	[[nodiscard]] bool HasInstanceExtension(const char* Name) const;
	[[nodiscard]] bool HasValidationLayer() const;
	[[nodiscard]] bool CreateValidationMessenger();
	static VKAPI_ATTR VkBool32 VKAPI_CALL DebugCallback(
		VkDebugUtilsMessageSeverityFlagBitsEXT      Severity,
		VkDebugUtilsMessageTypeFlagsEXT             Type,
		const VkDebugUtilsMessengerCallbackDataEXT* Data,
		void*                                       UserData);

	VkInstance                 Instance               = VK_NULL_HANDLE;
	VkDebugUtilsMessengerEXT   DebugMessenger         = VK_NULL_HANDLE;
	VkPhysicalDevice           PhysicalDevice         = VK_NULL_HANDLE;
	VkDevice                   Device                 = VK_NULL_HANDLE;
	VkQueue                    GraphicsQueue          = VK_NULL_HANDLE;
	VkSurfaceKHR               Surface                = VK_NULL_HANDLE;
	std::uint32_t              GraphicsFamily         = UINT32_MAX;
	VkQueue                    ComputeQueue           = VK_NULL_HANDLE;
	std::uint32_t              ComputeFamily          = UINT32_MAX;
	bool                       bDedicatedComputeQueue = false;
	VkPipelineCache            PipelineCache          = VK_NULL_HANDLE;
	std::uint32_t              VendorId               = 0;
	std::uint32_t              DeviceId               = 0;
	VmaAllocator               Allocator              = VK_NULL_HANDLE;
	std::uint32_t              ApiVersion             = VK_API_VERSION_1_3;
	bool                       bHeadless              = false;
	bool                       bWsiEnabled            = false;
	bool                       bValidationEnabled     = false;
	std::size_t                FramesInFlight         = 0;
	std::string                AdapterName;
	FRHICapabilities           Caps{};
	FVulkanDeviceSupport       HardwareSupport{};
	FVulkanDynamicFunctions    DynFns{};
	bool                       bUsingCore13DynamicRendering = false;
	bool                       bUsingKhrDynamicRendering    = false;
	bool                       bUsingCore13Sync2            = false;
	bool                       bUsingKhrSync2               = false;
	bool                       bUsingCore12Timeline         = false;
	bool                       bUsingKhrTimeline            = false;
	std::atomic<std::uint64_t> ValidationErrors{ 0 };
	std::atomic<std::uint64_t> ValidationWarnings{ 0 };
	mutable std::mutex         ValidationLogMutex;
	std::deque<FRHIValidationMessage> RecentValidationMessages;
};

} // namespace Maho::RHI
