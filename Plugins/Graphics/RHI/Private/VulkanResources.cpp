// Adapted from Maho2 RHI (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Resource creation, Set 0 descriptor-set layouts and retirement after recording and GPU use.

#include "VulkanResources.h"

#include "VulkanContext.h"

#include <Core/Diagnostics/Fatal.h>
#include "VulkanLog.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Maho::RHI
{

namespace
{

// Shader modules are temporary. The layout transfers to Publish only once the
// pipeline exists. Vector growth and cache insertion may throw between these steps.
struct FPipelineCreation
{
	VkDevice Device;
	VkShaderModule First = VK_NULL_HANDLE;
	VkShaderModule Fragment = VK_NULL_HANDLE;
	VkPipelineLayout Layout = VK_NULL_HANDLE;

	~FPipelineCreation()
	{
		if (Layout) vkDestroyPipelineLayout(Device, Layout, nullptr);
		if (Fragment) vkDestroyShaderModule(Device, Fragment, nullptr);
		if (First) vkDestroyShaderModule(Device, First, nullptr);
	}
};

[[nodiscard]] bool IsValidSampleCount(ERHISampleCount Samples, const FRHICapabilities& Caps)
{
	const auto Count = static_cast<std::uint32_t>(Samples);
	return std::has_single_bit(Count) && (Caps.SupportedSampleCountsMask & Count) != 0;
}

[[nodiscard]] bool IsValidBuffer(const FRHIBufferDesc& Desc, const FVulkanContext& Context)
{
	constexpr auto UsageMask = (static_cast<std::uint32_t>(ERHIBufferUsage::DeviceAddress) << 1) - 1;
	return Desc.SizeBytes && Desc.Usage != ERHIBufferUsage::None && Desc.Memory <= ERHIMemoryUsage::GpuToCpu
		&& (static_cast<std::uint32_t>(Desc.Usage) & ~UsageMask) == 0
		&& (!HasFlag(Desc.Usage, ERHIBufferUsage::DeviceAddress) || Context.Capabilities().bBufferDeviceAddress);
}

// Probe, dedicated allocation and heap placement must use the same legal image.
[[nodiscard]] bool PrepareTexture(const FRHITextureDesc& Desc, const FVulkanContext& Context,
	std::span<const std::uint32_t> Families, VkImageCreateInfo& Info)
{
	const auto& Caps = Context.Capabilities();
	const auto& Limits = Context.Support().Limits;
	const auto Format = ToVkFormat(Desc.Format);
	const bool ColorAttachment = HasFlag(Desc.Usage, ERHITextureUsage::ColorAttachment);
	const bool DepthAttachment = HasFlag(Desc.Usage, ERHITextureUsage::DepthStencilAttachment);
	const bool Storage = HasFlag(Desc.Usage, ERHITextureUsage::Storage);
	if (!Desc.Width || !Desc.Height || !Desc.Depth || !Desc.ArrayLayers || !Desc.MipLevels
		|| Desc.Dimension > ERHITextureDimension::Texture2DArray
		|| Desc.MipLevels > KMaxTextureMipLevels
		|| Desc.MipLevels > static_cast<std::uint32_t>(std::bit_width((std::max)({ Desc.Width, Desc.Height, Desc.Depth })))
		|| Format == VK_FORMAT_UNDEFINED || !Desc.HasValidUsage()
		|| !IsValidSampleCount(Desc.SampleCount, Caps))
	{
		return false;
	}
	const bool Cube = Desc.Dimension == ERHITextureDimension::TextureCube;
	const bool Volume = Desc.Dimension == ERHITextureDimension::Texture3D;
	const auto MaxSide = Volume ? Limits.maxImageDimension3D
		: (Cube ? Limits.maxImageDimensionCube : Caps.MaxTextureDimension2D);
	const auto Layers = Cube ? 6u : Desc.ArrayLayers;
	// Rendering attachments use 2D views. This backend does not expose 2D slices of a volume.
	if ((Volume && (ColorAttachment || DepthAttachment)) || (!Volume && Desc.Depth != 1)
		|| (Cube && Desc.Width != Desc.Height)
		|| Desc.Width > MaxSide || Desc.Height > MaxSide || Desc.Depth > MaxSide
		|| Layers > Limits.maxImageArrayLayers
		|| (Desc.Dimension != ERHITextureDimension::Texture2DArray && Desc.ArrayLayers != 1
			&& !(Cube && Desc.ArrayLayers == 6))
		|| (Desc.SampleCount != ERHISampleCount::Count1 && (Volume || Cube || Desc.MipLevels != 1 || Storage)))
	{
		return false;
	}
	if (IsBlockCompressedFormat(Desc.Format))
	{
		const bool Supported = (IsBCCompressedFormat(Desc.Format) && Caps.bTextureCompressionBC)
			|| (IsETC2CompressedFormat(Desc.Format) && Caps.bTextureCompressionETC2)
			|| (IsASTCCompressedFormat(Desc.Format) && Caps.bTextureCompressionASTC);
		if (!Supported || ColorAttachment || DepthAttachment || Storage || Desc.SampleCount != ERHISampleCount::Count1)
		{
			return false;
		}
	}

	Info.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	Info.flags         = Cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0u;
	Info.imageType     = Volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
	Info.format        = Format;
	Info.extent        = VkExtent3D{ Desc.Width, Desc.Height, Desc.Depth };
	Info.mipLevels     = Desc.MipLevels;
	Info.arrayLayers   = Layers;
	Info.samples       = ToVkSampleCount(Desc.SampleCount);
	Info.tiling        = VK_IMAGE_TILING_OPTIMAL;
	Info.usage         = ToVkImageUsage(Desc.Usage);
	Info.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
	Info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (Families.size() > 1)
	{
		Info.sharingMode           = VK_SHARING_MODE_CONCURRENT;
		Info.queueFamilyIndexCount = static_cast<std::uint32_t>(Families.size());
		Info.pQueueFamilyIndices   = Families.data();
	}

	// Format, usage and dimension together can impose narrower limits than the device maxima.
	VkImageFormatProperties Properties{};
	return vkGetPhysicalDeviceImageFormatProperties(Context.GetPhysicalDevice(), Format, Info.imageType,
		Info.tiling, Info.usage, Info.flags, &Properties) == VK_SUCCESS
		&& Desc.Width <= Properties.maxExtent.width && Desc.Height <= Properties.maxExtent.height
		&& Desc.Depth <= Properties.maxExtent.depth && Layers <= Properties.maxArrayLayers
		&& Desc.MipLevels <= Properties.maxMipLevels && (Properties.sampleCounts & Info.samples) != 0;
}

// Inspect only the declaration section generated by ShaderCompiler. VisitBindings
// has already checked instruction lengths. No allocation or work at draw time.
using FWords = std::span<const std::uint32_t>;

constexpr std::uint32_t OpEntryPoint = 15, OpExecutionMode = 16, OpCapability = 17,
	OpTypeImage = 25, OpTypeArray = 28, OpTypeStruct = 30, OpTypePointer = 32,
	OpConstant = 43, OpConstantComposite = 44, OpSpecConstant = 50, OpSpecConstantComposite = 51,
	OpFunction = 54, OpVariable = 59, OpDecorate = 71, OpMemberDecorate = 72, OpExecutionModeId = 331;
constexpr std::uint32_t BuiltIn = 11, WorkgroupSize = 25, NonWritable = 24,
	LocalSize = 17, LocalSizeId = 38, PhysicalStorageBufferAddresses = 5347;

[[nodiscard]] FWords FindDeclaration(FWords Code, std::uint32_t Op, std::uint32_t Id, unsigned IdWord = 1)
{
	while (!Code.empty())
	{
		const auto Size = Code[0] >> 16;
		if ((Code[0] & 0xffffu) == Op && Size > IdWord && Code[IdWord] == Id)
			return Code.first(Size);
		Code = Code.subspan(Size);
	}
	return {};
}

[[nodiscard]] bool FitsWorkgroup(const FRHICapabilities& Caps, const std::array<std::uint32_t, 3>& Size)
{
	auto Remaining = Caps.MaxComputeWorkGroupInvocations;
	for (unsigned I = 0; I < 3; ++I)
	{
		if (!Size[I] || Size[I] > Caps.MaxComputeWorkGroupSize[I] || Size[I] > Remaining) return false;
		Remaining /= Size[I];
	}
	return true;
}

[[nodiscard]] bool ReadWorkgroup(FWords Code, const FRHICapabilities& Caps)
{
	std::array<std::uint32_t, 3> Size{};
	std::uint32_t Main = 0, BuiltinSize = 0;
	for (auto At = Code; !At.empty(); At = At.subspan(At[0] >> 16))
	{
		const auto Length = At[0] >> 16;
		switch (At[0] & 0xffffu)
		{
		case OpEntryPoint:
			if (Length >= 5 && At[1] == 5 && !std::memcmp(&At[3], "main", 5)) Main = At[2];
			break;
		case OpExecutionMode:
			if (Length == 6 && At[1] == Main && At[2] == LocalSize) Size = {At[3], At[4], At[5]};
			break;
		case OpExecutionModeId:
			// This backend does not enable maintenance4.
			if (Length >= 3 && At[1] == Main && At[2] == LocalSizeId) return false;
			break;
		case OpDecorate:
			if (Length == 4 && At[2] == BuiltIn && At[3] == WorkgroupSize) BuiltinSize = At[1];
			break;
		}
	}
	if (!Main) return false;
	// WorkgroupSize takes precedence over LocalSize. No specialization overrides
	// are applied, so the three literal defaults are the effective dimensions.
	if (BuiltinSize)
	{
		auto Vector = FindDeclaration(Code, OpConstantComposite, BuiltinSize, 2);
		if (Vector.empty()) Vector = FindDeclaration(Code, OpSpecConstantComposite, BuiltinSize, 2);
		if (Vector.size() != 6) return false;
		for (unsigned I = 0; I < 3; ++I)
		{
			auto Value = FindDeclaration(Code, OpConstant, Vector[I + 3], 2);
			if (Value.empty()) Value = FindDeclaration(Code, OpSpecConstant, Vector[I + 3], 2);
			if (Value.size() != 4) return false;
			Size[I] = Value[3];
		}
	}
	return FitsWorkgroup(Caps, Size);
}

[[nodiscard]] bool IsReadOnlyStorage(FWords Code, std::uint32_t Variable, FWords Struct)
{
	// GLSL readonly SSBOs normally decorate every block member instead of
	// decorating the variable itself. A single writable member still needs stores.
	std::size_t Members = 0;
	while (!Code.empty())
	{
		const auto Length = Code[0] >> 16;
		const auto Op = Code[0] & 0xffffu;
		if (Op == OpDecorate && Length == 3 && Code[1] == Variable && Code[2] == NonWritable) return true;
		if (!Struct.empty() && Op == OpMemberDecorate && Length == 4 && Code[1] == Struct[1]
			&& Code[3] == NonWritable) ++Members;
		Code = Code.subspan(Length);
	}
	return !Struct.empty() && Members == Struct.size() - 2;
}

// SPIR-V Image Format operands corresponding to storage formats exposed by IRHI.
[[nodiscard]] VkFormat StorageFormat(std::uint32_t ImageFormat)
{
	switch (ImageFormat)
	{
	case 2: return VK_FORMAT_R16G16B16A16_SFLOAT;
	case 3: return VK_FORMAT_R32_SFLOAT;
	case 4: return VK_FORMAT_R8G8B8A8_UNORM;
	case 7: return VK_FORMAT_R16G16_SFLOAT;
	case 9: return VK_FORMAT_R16_SFLOAT;
	case 15: return VK_FORMAT_R8_UNORM;
	case 33: return VK_FORMAT_R32_UINT;
	case 35: return VK_FORMAT_R32G32_UINT;
	default: return VK_FORMAT_UNDEFINED;
	}
}

[[nodiscard]] bool ReadStorage(FWords Code, const FVulkanContext& Context, FVulkanPipeline& Pipeline,
	std::uint32_t Binding, std::uint32_t Id)
{
	const auto Variable = FindDeclaration(Code, OpVariable, Id, 2);
	if (Variable.size() < 4) return false;
	const auto Pointer = FindDeclaration(Code, OpTypePointer, Variable[1]);
	if (Pointer.size() != 4) return false;
	auto Type = Pointer[3];
	if (const auto Array = FindDeclaration(Code, OpTypeArray, Type); Array.size() == 4) Type = Array[2];
	if (Binding < SpirVBindings::StorageImage(0))
	{
		const auto Block = FindDeclaration(Code, OpTypeStruct, Type);
		if (Block.size() < 3) return false;
		if (IsReadOnlyStorage(Code, Id, Block)) return true;
		// Neither vertexPipelineStoresAndAtomics nor fragmentStoresAndAtomics
		// is enabled when creating the logical device.
		if (!Pipeline.bCompute) return false;
		Pipeline.WritableBuffers |= 1u << Binding;
		return true;
	}

	const auto Image = FindDeclaration(Code, OpTypeImage, Type);
	if (Image.size() < 9 || Image[7] != 2 || (!Pipeline.bCompute && !IsReadOnlyStorage(Code, Id, {})))
		return false;
	if (!Image[8]) return true; // No format qualifier. The caller owns formatless shader validation.
	const auto Format = StorageFormat(Image[8]);
	if (Format == VK_FORMAT_UNDEFINED) return false;
	auto& Expected = Pipeline.ImageFormats[Binding - SpirVBindings::StorageImage(0)];
	if (Expected && Expected != Format) return false;
	Expected = Format;
	// StorageImageExtendedFormats guarantees a whole family of formats.
	// Even without that guarantee an individual format can still be usable.
	if (!Context.Support().bExtendedStorageImageFormats
		&& (Format == VK_FORMAT_R8_UNORM || Format == VK_FORMAT_R16_SFLOAT || Format == VK_FORMAT_R16G16_SFLOAT))
	{
		VkFormatProperties Properties{};
		vkGetPhysicalDeviceFormatProperties(Context.GetPhysicalDevice(), Format, &Properties);
		return (Properties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
	}
	return true;
}

[[nodiscard]] bool ReadStageBindings(FRHIShaderBytecode Shader, const FShaderLayout& Layout,
	const FVulkanContext& Context, FVulkanPipeline& Pipeline)
{
	if (Shader.Format != ERHIShaderFormat::SpirV || !Shader.HasValidStorage()) return false;
	const std::span Words{reinterpret_cast<const std::uint32_t*>(Shader.Bytes.data()),
		Shader.Bytes.size() / sizeof(std::uint32_t)};
	// The compiler owns shader semantics. Collect only the descriptors that
	// survived optimization, once at PSO creation. Shared layouts can have holes.
	static_assert(SpirVBindings::BindingCount <= 32);
	std::array<std::uint32_t, SpirVBindings::BindingCount> StorageIds{};
	if (!SpirVBindings::VisitBindings(Words, [&](std::uint32_t Set, std::uint32_t Binding, std::uint32_t Id)
	{
		if (Set == SpirVBindings::BindlessSet)
			return Layout.bUseBindless && Binding == SpirVBindings::BindlessTexture;
		if (Set != SpirVBindings::ResourceSet || Binding >= SpirVBindings::BindingCount) return false;
		const auto InRange = [&](auto Map, std::uint32_t Count)
		{
			return Binding >= Map(0) && Binding - Map(0) < Count;
		};
		if (!InRange(SpirVBindings::Uniform, Layout.UniformBindingCount)
			&& !InRange(SpirVBindings::SampledTexture, Layout.SampledTextureBindingCount)
			&& !InRange(SpirVBindings::StorageBuffer, Layout.StorageBufferBindingCount)
			&& !InRange(SpirVBindings::StorageImage, Layout.StorageImageBindingCount)) return false;
		Pipeline.RequiredDescriptors |= 1u << Binding;
		if (Binding >= SpirVBindings::StorageBuffer(0))
		{
			if (StorageIds[Binding]) return false;
			StorageIds[Binding] = Id;
		}
		return true;
	})) return false;

	std::size_t End = 5;
	while (End < Words.size() && (Words[End] & 0xffffu) != OpFunction) End += Words[End] >> 16;
	const auto Code = Words.subspan(5, End - 5);
	if (Pipeline.bCompute)
	{
		if (!ReadWorkgroup(Code, Context.Capabilities())) return false;
		Pipeline.bPhysicalAddresses = !FindDeclaration(Code, OpCapability, PhysicalStorageBufferAddresses).empty();
		if (Pipeline.bPhysicalAddresses && !Context.Capabilities().bBufferDeviceAddress) return false;
	}
	for (auto Binding = SpirVBindings::StorageBuffer(0); Binding < StorageIds.size(); ++Binding)
	{
		if (StorageIds[Binding] && !ReadStorage(Code, Context, Pipeline, Binding, StorageIds[Binding]))
			return false;
	}
	return true;
}

[[nodiscard]] bool IsValidVertexInput(const FRHIGraphicsPipelineDesc& Desc, const VkPhysicalDeviceLimits& Limits,
	std::uint64_t& Required)
{
	static_assert(KMaxVertexBindings <= 64);
	const auto MaxBindings = (std::min)(KMaxVertexBindings, Limits.maxVertexInputBindings);
	if (Desc.VertexBindings.size() > MaxBindings ||
		Desc.VertexAttributes.size() > Limits.maxVertexInputAttributes) return false;
	std::uint64_t Declared = 0;
	for (const auto& Binding : Desc.VertexBindings)
	{
		if (Binding.Binding >= MaxBindings || Binding.Stride > Limits.maxVertexInputBindingStride)
			return false;
		const auto Bit = std::uint64_t{1} << Binding.Binding;
		if (Declared & Bit) return false;
		Declared |= Bit;
	}
	for (const auto& Attr : Desc.VertexAttributes)
	{
		if (Attr.Location >= Limits.maxVertexInputAttributes || Attr.Offset > Limits.maxVertexInputAttributeOffset
			|| Attr.Format > ERHIVertexFormat::Half2) return false;
		if (Attr.Binding >= MaxBindings || !(Declared & (std::uint64_t{1} << Attr.Binding))) return false;
		Required |= std::uint64_t{1} << Attr.Binding;
		for (const auto& Previous : Desc.VertexAttributes)
		{
			if (&Previous == &Attr) break;
			if (Previous.Location == Attr.Location) return false;
		}
	}
	return true;
}

// All Set 0 bindings are visible to each shader stage. Check the requested
// shape, not the largest table supported by the public API. A combined image
// sampler consumes one sampler and one sampled-image binding.
[[nodiscard]] constexpr bool FitsSet0(std::uint32_t Uniforms, std::uint32_t Sampled,
	std::uint32_t Buffers, std::uint32_t Images, const VkPhysicalDeviceLimits& Limits)
{
	return Uniforms <= KMaxUniformBindings && Sampled <= KMaxSampledTextureBindings
		&& Buffers <= KMaxStorageBufferBindings && Images <= KMaxStorageImageBindings
		&& Uniforms <= Limits.maxPerStageDescriptorUniformBuffers && Uniforms <= Limits.maxDescriptorSetUniformBuffers
		&& Sampled <= Limits.maxPerStageDescriptorSamplers && Sampled <= Limits.maxDescriptorSetSamplers
		&& Sampled <= Limits.maxPerStageDescriptorSampledImages && Sampled <= Limits.maxDescriptorSetSampledImages
		&& Buffers <= Limits.maxPerStageDescriptorStorageBuffers && Buffers <= Limits.maxDescriptorSetStorageBuffers
		&& Images <= Limits.maxPerStageDescriptorStorageImages && Images <= Limits.maxDescriptorSetStorageImages
		&& Uniforms + Sampled + Buffers + Images <= Limits.maxPerStageResources;
}

#if defined(MAHO_TEST_RHI_EXECUTION)
static_assert([]
{
	VkPhysicalDeviceLimits Limits{};
	Limits.maxPerStageDescriptorStorageBuffers = 4;
	Limits.maxDescriptorSetStorageBuffers = 8;
	Limits.maxPerStageResources = 128;
	Limits.maxPerStageDescriptorSamplers = Limits.maxDescriptorSetSamplers = 16;
	Limits.maxPerStageDescriptorSampledImages = Limits.maxDescriptorSetSampledImages = 16;
	return FitsSet0(0, 1, 0, 0, Limits) && FitsSet0(0, 0, 4, 0, Limits) && !FitsSet0(0, 0, 5, 0, Limits);
}());
#endif

[[nodiscard]] bool IsValidLayout(const FShaderLayout& Layout, const FVulkanContext& Context)
{
	const auto& Caps = Context.Capabilities();
	return FitsSet0(Layout.UniformBindingCount, Layout.SampledTextureBindingCount,
		Layout.StorageBufferBindingCount, Layout.StorageImageBindingCount, Context.Support().Limits)
		&& (Layout.PushConstantBytes % 4u) == 0 && Layout.PushConstantBytes <= Caps.MaxPushConstantBytes
		&& (!Layout.bUseBindless || Caps.bBindless);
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
	default: // Compressed formats use GetFormatBlockBytes, never plain pixels.
		return 0;
	}
}

FVulkanResourceManager::~FVulkanResourceManager()
{
	Shutdown();
}

#if defined(MAHO_TEST_RHI_EXECUTION)
bool InjectOnce(std::string_view Point);
#endif

bool FVulkanResourceManager::Initialize(FVulkanContext& InContext, std::size_t FramesInFlight)
{
	Shutdown();

	CreatedPipelineCount.store(0, std::memory_order_relaxed);
	RejectedLoadCount.store(0, std::memory_order_relaxed);
	LastSavedBytes.store(0, std::memory_order_relaxed);
	LastLoadedBytes.store(0, std::memory_order_relaxed);
	bCacheValid.store(InContext.GetPipelineCache() != VK_NULL_HANDLE, std::memory_order_relaxed);

	Context         = &InContext;
	Device          = InContext.GetDevice();
	Allocator       = InContext.GetAllocator();
	++PlacementGeneration;
	BufferCreates.store(0, std::memory_order_relaxed);
	BufferDestroys.store(0, std::memory_order_relaxed);
	TextureCreates.store(0, std::memory_order_relaxed);
	TextureDestroys.store(0, std::memory_order_relaxed);
	HeapCreates.store(0, std::memory_order_relaxed);
	HeapDestroys.store(0, std::memory_order_relaxed);
	PlacementProbes.store(0, std::memory_order_relaxed);
	VkPhysicalDeviceMemoryProperties Memory{};
	vkGetPhysicalDeviceMemoryProperties(Context->GetPhysicalDevice(), &Memory);
	LocalMemoryTypes = 0;
	for (std::uint32_t Type = 0; Type < Memory.memoryTypeCount; ++Type)
	{
		const auto Flags = Memory.memoryTypes[Type].propertyFlags;
		if ((Flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0
			&& !(Flags & (VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT | VK_MEMORY_PROPERTY_PROTECTED_BIT)))
		{
			LocalMemoryTypes |= 1u << Type;
		}
	}

	(void)FramesInFlight;
	BlockingUploadCounter = BlockingReadbackCounter = 0;
	ReadbackAddresses.store(0, std::memory_order_release);
	SubmittedFrame = SubmittedAsync = FinishedFrame = FinishedAsync = 0;
	Quarantined = 0;

	// The Set 0 layouts are created LAZILY (on the first pipeline that declares a shape), so there is
	// nothing to pre-create here; the samplers and the one-shot upload machinery still are.
	if (!CreateSamplers())
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "required built-in samplers could not be created");
		return false;
	}
#if defined(MAHO_TEST_RHI_EXECUTION)
	if (InjectOnce("InitResources")) return false;
#endif
	if (!CreateUploadPool())
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "upload command pool creation failed");
		return false;
	}
	if (Context->Capabilities().bBindless && !CreateBindlessTable())
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "global Set 1 bindless table creation failed");
		return false;
	}
	return true;
}

VkDescriptorSetLayout FVulkanResourceManager::GetSetLayout(const FShaderLayout& BindingsDesc) const
{
	const auto Uniforms = BindingsDesc.UniformBindingCount;
	const auto Sampled  = BindingsDesc.SampledTextureBindingCount;
	const auto Storage  = BindingsDesc.StorageBufferBindingCount;
	const auto Images   = BindingsDesc.StorageImageBindingCount;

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
	Bindings.reserve(SpirVBindings::BindingCount);

	// Set 0 is ONE table with four fixed groups; the stage mask names every bind point that may touch
	// it, so the very same layout is legal on a graphics pipeline, a compute pipeline, or both.
	const VkShaderStageFlags StageFlags =
		VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

	for (std::uint32_t Binding = 0; Binding < Uniforms; ++Binding)
	{
		VkDescriptorSetLayoutBinding Entry{};
		Entry.binding         = SpirVBindings::Uniform(Binding);
		Entry.descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		Entry.descriptorCount = 1;
		Entry.stageFlags      = StageFlags;
		Bindings.push_back(Entry);
	}
	for (std::uint32_t Slot = 0; Slot < Sampled; ++Slot)
	{
		VkDescriptorSetLayoutBinding Entry{};
		Entry.binding         = SpirVBindings::SampledTexture(Slot);
		Entry.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		Entry.descriptorCount = 1;
		Entry.stageFlags      = StageFlags;
		Bindings.push_back(Entry);
	}
	for (std::uint32_t Slot = 0; Slot < Storage; ++Slot)
	{
		VkDescriptorSetLayoutBinding Entry{};
		Entry.binding         = SpirVBindings::StorageBuffer(Slot);
		Entry.descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		Entry.descriptorCount = 1;
		Entry.stageFlags      = StageFlags;
		Bindings.push_back(Entry);
	}
	for (std::uint32_t Slot = 0; Slot < Images; ++Slot)
	{
		VkDescriptorSetLayoutBinding Entry{};
		Entry.binding         = SpirVBindings::StorageImage(Slot);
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
		MAHO_RHI_LOG(Error, "RHI.Resources", "vkCreateDescriptorSetLayout(u=" << Uniforms << ", s="
			<< Sampled << ", sb=" << Storage << ", si=" << Images << ") failed");
		return VK_NULL_HANDLE;
	}

	const auto Destroy = [this](VkDescriptorSetLayout* Handle) noexcept { vkDestroyDescriptorSetLayout(Device, *Handle, nullptr); };
	std::unique_ptr<VkDescriptorSetLayout, decltype(Destroy)> Owner(&Layout, Destroy);
	const std::lock_guard Lock(SetLayoutMutex);
	const auto [It, bInserted] = SetLayouts.emplace(Key, Layout);
	if (!bInserted) return It->second;
	(void)Owner.release();
	MAHO_RHI_LOG(Info, "RHI.Resources", "Set 0 layout created for (u=" << Uniforms << ", s="
		<< Sampled << ", sb=" << Storage << ", si=" << Images << ") — " << SetLayouts.size() << " cached");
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

	// Unsupported anisotropic samplers remain unavailable; callers choose a fallback.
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
			Samplers[Index] = VK_NULL_HANDLE;
			MAHO_RHI_LOG(Error, "RHI.Resources", "vkCreateSampler failed for built-in sampler "
				<< static_cast<int>(Index));
			return false;
		}
	}

	MAHO_RHI_LOG(Info, "RHI.Resources",
		(bCanAnisotropize ? States.size() : States.size() - 2) << " built-in samplers ready (anisotropic filtering "
		<< (bCanAnisotropize ? "ON" : "unavailable") << ")");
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
	Binding.binding         = SpirVBindings::BindlessTexture;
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
		BindlessDescriptorPool = VK_NULL_HANDLE;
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
		BindlessPins.resize(KMaxBindlessTextures);
		RetiredDescriptors.reserve(KMaxBindlessTextures);
		BindlessFreeList.reserve(KMaxBindlessTextures);
		BindlessFreeList.clear();
		BindlessNextSlot = 0;
	}
	MAHO_RHI_LOG(Info, "RHI.Resources", "Set 1 global bindless texture table ready ("
		<< KMaxBindlessTextures << " slots)");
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
		BindlessPins.clear();
		RetiredDescriptors.clear();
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
		MAHO_RHI_LOG(Error, "RHI.Resources",
			"RegisterBindlessTexture rejected stale or unsampleable handle (" << Handle.Index << "/"
			<< Handle.Generation << ")");
		return KInvalidBindlessIndex;
	}

	const VkSampler VkSamplerHandle = GetSampler(Texture, Sampler);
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
			BindlessPins[SlotIndex] = Texture.Lifetime;
		}
	}

	if (SlotIndex == KInvalidBindlessIndex)
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "Set 1 bindless texture table exhausted ("
			<< KMaxBindlessTextures << " slots)");
		return KInvalidBindlessIndex;
	}

	VkDescriptorImageInfo ImageInfo{};
	ImageInfo.sampler     = VkSamplerHandle;
	ImageInfo.imageView   = Texture.GetSampledView();
	ImageInfo.imageLayout = SampledLayout(Texture.Usage);

	VkWriteDescriptorSet Write{};
	Write.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	Write.dstSet          = BindlessDescriptorSet;
	Write.dstBinding      = SpirVBindings::BindlessTexture;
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
	const std::lock_guard Lock(BindlessMutex);
	if (BindlessIndex >= BindlessOccupied.size() || !BindlessOccupied[BindlessIndex])
	{
		return;
	}
	BindlessOccupied[BindlessIndex] = false;
	if (SubmittedFrame <= FinishedFrame && SubmittedAsync <= FinishedAsync)
	{
		BindlessPins[BindlessIndex].reset();
		BindlessFreeList.push_back(BindlessIndex);
		return;
	}
	RetiredDescriptors.push_back({BindlessIndex, SubmittedFrame, SubmittedAsync});
}

void FVulkanResourceManager::Shutdown()
{

	// Native cleanup precedes any optional diagnostic formatting. The live and
	// retired children must be destroyed before their backing allocations.
	std::size_t Leaked = 0;
	Buffers.DrainAll([&](FVulkanBuffer& Entry)
	{
		FDeferredDelete Delete{};
		Delete.Type = EDeferredType::Buffer;
		Delete.Buffer = std::move(Entry);
		ReleaseDeferred(Delete);
		++Leaked;
	});
	Textures.DrainAll([&](FVulkanTexture& Entry)
	{
		if (Entry.bExternalSwapchain) return;
		FDeferredDelete Delete{};
		Delete.Type = EDeferredType::Texture;
		Delete.Texture = std::move(Entry);
		ReleaseDeferred(Delete);
		++Leaked;
	});
	const auto ReleasePipeline = [&](FVulkanPipeline& Entry)
	{
		FDeferredDelete Delete{};
		Delete.Type = Entry.bCompute ? EDeferredType::ComputePipeline : EDeferredType::Pipeline;
		Delete.Pipeline = std::move(Entry);
		ReleaseDeferred(Delete);
		++Leaked;
	};
	Pipelines.DrainAll(ReleasePipeline);
	ComputePipelines.DrainAll(ReleasePipeline);
	FlushAllDeferredDeletes();
	AliasingHeaps.DrainAll([&](FVulkanAliasingHeap& Entry)
	{
		FDeferredDelete Delete{};
		Delete.Type = EDeferredType::AliasingHeap;
		Delete.AliasingHeap = std::move(Entry);
		ReleaseDeferred(Delete);
		++Leaked;
	});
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
	Quarantined = 0;

	Context         = nullptr;
	Device          = VK_NULL_HANDLE;
	Allocator       = VK_NULL_HANDLE;
	if (Leaked)
	{
		MAHO_RHI_LOG(Warn, "RHI.Resources", "Shutdown reclaimed " << Leaked << " live GPU resource handles");
	}
}

VkSampler FVulkanResourceManager::GetSampler(const FVulkanTexture& Texture, ERHISamplerType Type) const
{
	if (Type != ERHISamplerType::NearestRepeat && Type != ERHISamplerType::NearestClamp
		&& !(Texture.FormatFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) return VK_NULL_HANDLE;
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
	if (Device == VK_NULL_HANDLE || !Context || !IsValidBuffer(Desc, *Context))
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "CreateBuffer rejected (device="
			<< (Device != VK_NULL_HANDLE) << ", size=" << Desc.SizeBytes << ")");
		return {};
	}

	VkBufferCreateInfo BufferInfo{};
	BufferInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	BufferInfo.size        = Desc.SizeBytes;
	BufferInfo.usage       = ToVkBufferUsage(Desc.Usage);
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
		MAHO_RHI_LOG(Error, "RHI.Resources", "vmaCreateBuffer(size=" << Desc.SizeBytes << ") failed: "
			<< static_cast<int>(Result));
		return {};
	}

	FVulkanBuffer Entry{};
	Entry.Buffer     = Buffer;
	Entry.Allocation = Allocation;
	Entry.MappedData = AllocationDetails.pMappedData;
	Entry.Size       = Desc.SizeBytes;
	Entry.Usage      = Desc.Usage;
	Entry.Memory     = Desc.Memory;
	if (HasFlag(Desc.Usage, ERHIBufferUsage::DeviceAddress))
	{
		VkBufferDeviceAddressInfo AddressInfo{};
		AddressInfo.sType  = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
		AddressInfo.buffer = Buffer;
		Entry.DeviceAddress = vkGetBufferDeviceAddress(Device, &AddressInfo);
	}
	const bool AddressedReadback = Entry.DeviceAddress && Entry.IsReadback();
	const auto Handle = Publish(Buffers, Entry, EDeferredType::Buffer);
	if (Handle.IsValid() && AddressedReadback) ReadbackAddresses.fetch_add(1, std::memory_order_release);
	return Handle;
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
	if (!ReserveRetirement()) { return false; }
	if (!Buffers.Remove(Handle, Entry))
	{
		MAHO_RHI_LOG(Warn, "RHI.Resources", "DestroyBuffer ignored a stale handle (" << Handle.Index << "/"
			<< Handle.Generation << ")");
		return false;
	}

	FDeferredDelete Delete{};
	if (Entry.DeviceAddress && Entry.IsReadback()) ReadbackAddresses.fetch_sub(1, std::memory_order_release);
	Delete.Type   = EDeferredType::Buffer;
	Delete.Buffer = std::move(Entry);
	PushDeferred(std::move(Delete));
	return true;
}

bool FVulkanResourceManager::SubmitTransfer(const VkSubmitInfo& Submit, VkBuffer Staging,
	VmaAllocation Allocation, bool Readback)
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
	// Count the actual synchronization, never a rejected transfer or a mapped write.
	if (Staging)
	{
		(Readback ? BlockingReadbackCounter : BlockingUploadCounter).fetch_add(1, std::memory_order_relaxed);
	}
	if (!Context->CheckExecution(vkWaitForFences(Device, 1, &UploadFence, VK_TRUE, UINT64_MAX)))
	{
		PendingStaging = Staging;
		PendingAllocation = Allocation;
		return false;
	}
	return true;
}

bool FVulkanResourceManager::WriteHostBuffer(FRHIBufferHandle Handle, std::span<const std::byte> Data,
	std::uint64_t DestinationOffset)
{
	FVulkanBuffer Entry;
	if (!Buffers.Get(Handle, Entry) || Entry.Memory != ERHIMemoryUsage::CpuToGpu || !Entry.MappedData
		|| DestinationOffset > Entry.Size || Data.size() > Entry.Size - DestinationOffset) return false;
	if (Data.empty()) return true;
	auto* Destination = static_cast<std::byte*>(Entry.MappedData) + DestinationOffset;
	std::memcpy(Destination, Data.data(), Data.size());
	return Context->CheckExecution(vmaFlushAllocation(Allocator, Entry.Allocation, DestinationOffset, Data.size()));
}

bool FVulkanResourceManager::CopyBackThroughStaging(const FVulkanBuffer& Source,
	std::span<std::byte> OutData, std::uint64_t SourceOffset)
{
	if (OutData.empty() || Source.Buffer == VK_NULL_HANDLE || UploadCommandPool == VK_NULL_HANDLE)
	{
		return false;
	}
	if (!HasFlag(Source.Usage, ERHIBufferUsage::TransferSrc)) { return false; }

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
		MAHO_RHI_LOG(Error, "RHI.Resources", "readback staging allocation (" << OutData.size() << ") failed");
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
				// Staging readback is a graphics-queue consumer. The copy fence below
				// completes the read, but cannot make earlier writes visible to it.
				VkBufferMemoryBarrier SourceBarrier{};
				SourceBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
				SourceBarrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
				SourceBarrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
				SourceBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				SourceBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				SourceBarrier.buffer = Source.Buffer;
				SourceBarrier.offset = SourceOffset;
				SourceBarrier.size = OutData.size();
				vkCmdPipelineBarrier(CommandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
					VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &SourceBarrier, 0, nullptr);

				VkBufferCopy Region{};
				Region.srcOffset = SourceOffset;
				Region.dstOffset = 0;
				Region.size      = OutData.size();
				vkCmdCopyBuffer(CommandBuffer, Source.Buffer, Staging, 1, &Region);
				RecordHostReadBarrier(CommandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT);

				if (vkEndCommandBuffer(CommandBuffer) == VK_SUCCESS)
				{

					VkSubmitInfo SubmitInfo{};
					SubmitInfo.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
					SubmitInfo.commandBufferCount = 1;
					SubmitInfo.pCommandBuffers    = &CommandBuffer;

					if (SubmitTransfer(SubmitInfo, Staging, StagingAllocation, true)
						&& Context->CheckExecution(vmaInvalidateAllocation(Allocator, StagingAllocation, 0, OutData.size())))
					{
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
		MAHO_RHI_LOG(Error, "RHI.Resources", "ReadbackBuffer staging copy failed");
	}
	return bSucceeded;
}

bool FVulkanResourceManager::ReadbackBuffer(FRHIBufferHandle Handle, std::span<std::byte> OutData,
	std::uint64_t SourceOffset)
{
	FVulkanBuffer Entry;
	if (!Buffers.Get(Handle, Entry))
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "ReadbackBuffer on an invalid buffer handle ("
			<< Handle.Index << "/" << Handle.Generation << ")");
		return false;
	}
	if (OutData.empty())
	{
		return true;
	}
	if (SourceOffset > Entry.Size || OutData.size() > Entry.Size - SourceOffset)
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "ReadbackBuffer overflow (" << SourceOffset << " + "
			<< OutData.size() << " > " << Entry.Size << ")");
		return false;
	}

	// Only GpuToCpu lets the caller provide the completion guarantee. Other
	// buffers must pass the TransferSrc check and synchronize through staging.
	if (Entry.IsReadback())
	{
		if (!Context->CheckExecution(vmaInvalidateAllocation(Allocator, Entry.Allocation, SourceOffset, OutData.size())))
			return false;
		std::memcpy(OutData.data(), static_cast<const std::byte*>(Entry.MappedData) + SourceOffset,
			OutData.size());
		return true;
	}

	return CopyBackThroughStaging(Entry, OutData, SourceOffset);
}

bool FVulkanResourceManager::ReadbackTexture(FRHITextureHandle Handle, std::uint32_t& OutWidth,
	std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8, ERHITextureState CurrentState,
	VkSemaphore Wait, std::uint64_t WaitValue)
{
	OutWidth  = 0;
	OutHeight = 0;
	OutRgba8.clear();

	FVulkanTexture Entry;
	if (!Textures.Get(Handle, Entry))
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "ReadbackTexture on an invalid texture handle ("
			<< Handle.Index << "/" << Handle.Generation << ")");
		return false;
	}
	if (Entry.Image == VK_NULL_HANDLE || Entry.Width == 0 || Entry.Height == 0
		|| UploadCommandPool == VK_NULL_HANDLE)
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "ReadbackTexture rejected an empty texture / missing pool");
		return false;
	}

	if (Entry.SampleCount != ERHISampleCount::Count1)
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "ReadbackTexture requires a single-sample texture");
		return false;
	}

	// Only the tightly packed 4-byte colour formats are capturable: the whole point of this call is an
	// RGBA8 image a human or a multimodal model can look at, and a depth / half-float / single-channel
	// image is not one. The check is an EXPLICIT format list (`R32_SFloat` and `R16G16_SFloat` are also
	// 4 bytes per pixel, so a bytes-per-pixel test would wrongly accept them).
	if (!IsCapturableRgba8Format(Entry.Format))
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "ReadbackTexture rejected format "
			<< static_cast<int>(Entry.Format) << " (RGBA8 / BGRA8 only)");
		return false;
	}
	if (!HasFlag(Entry.Usage, ERHITextureUsage::TransferSrc))
	{
		MAHO_RHI_LOG(Error, "RHI.Resources",
			"ReadbackTexture rejected a texture without ERHITextureUsage::TransferSrc");
		return false;
	}

	// The graphics staging submission joins the requested compute access.
	// Only the copy's own fence needs a host wait.

	const std::uint64_t ByteCount =
		static_cast<std::uint64_t>(Entry.Width) * Entry.Height * 4ull;

	// Finish the only potentially allocating output operation before acquiring
	// staging objects. The resize after a successful transfer stays in capacity.
	if (ByteCount > OutRgba8.max_size()) return false;
	try { OutRgba8.reserve(static_cast<std::size_t>(ByteCount)); }
	catch (...) { return false; }

	// A persistently mapped transfer destination.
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
		MAHO_RHI_LOG(Error, "RHI.Resources", "texture readback staging allocation ("
			<< ByteCount << ") failed");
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
				RecordHostReadBarrier(CommandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT);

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
					VkTimelineSemaphoreSubmitInfo Timeline{};
					constexpr VkPipelineStageFlags WaitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
					if (Wait)
					{
						Timeline.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
						Timeline.waitSemaphoreValueCount = 1;
						Timeline.pWaitSemaphoreValues = &WaitValue;
						SubmitInfo.pNext = &Timeline;
						SubmitInfo.waitSemaphoreCount = 1;
						SubmitInfo.pWaitSemaphores = &Wait;
						SubmitInfo.pWaitDstStageMask = &WaitStage;
					}

					if (SubmitTransfer(SubmitInfo, Staging, StagingAllocation, true)
						&& Context->CheckExecution(vmaInvalidateAllocation(Allocator, StagingAllocation, 0, ByteCount)))
					{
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
		MAHO_RHI_LOG(Error, "RHI.Resources", "ReadbackTexture staging copy failed (" << Entry.Width << "x"
			<< Entry.Height << ")");
	}
	return bSucceeded;
}

FRHITextureHandle FVulkanResourceManager::CreateTexture(const FRHITextureDesc& Desc)
{
	return CreateAliasedTexture({}, 0, Desc);
}

// Only the backend interprets this token. Images and buffers use distinct
// classes to avoid imposing the native buffer/image granularity on the graph.
static ERHIHeapClass MakeHeapClass(std::uint64_t Generation, bool bImage, std::uint32_t Type)
{
	return static_cast<ERHIHeapClass>((Generation << 8) | (bImage ? 0x40u : 0u) | (Type + 1u));
}

FRHIMemoryRequirements FVulkanResourceManager::QueryPlacement(VkBuffer Buffer, VkImage Image) const noexcept
{
	VkMemoryDedicatedRequirements Dedicated{};
	Dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
	VkMemoryRequirements2 Out{};
	Out.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
	Out.pNext = &Dedicated;
	if (Image)
	{
		VkImageMemoryRequirementsInfo2 Info{};
		Info.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2;
		Info.image = Image;
		vkGetImageMemoryRequirements2(Device, &Info, &Out);
	}
	else
	{
		VkBufferMemoryRequirementsInfo2 Info{};
		Info.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2;
		Info.buffer = Buffer;
		vkGetBufferMemoryRequirements2(Device, &Info, &Out);
	}
	const auto& Native = Out.memoryRequirements;
	FRHIMemoryRequirements Result{ Native.size, Native.alignment };
	const auto Compatible = Native.memoryTypeBits & LocalMemoryTypes;
	if (Compatible && !Dedicated.requiresDedicatedAllocation)
	{
		Result.HeapClass = MakeHeapClass(PlacementGeneration, Image != VK_NULL_HANDLE,
			static_cast<std::uint32_t>(std::countr_zero(Compatible)));
	}
	return Result;
}

static bool FitsHeap(const FVulkanAliasingHeap& Heap, std::uint64_t Offset,
	const FRHIMemoryRequirements& Required) noexcept
{
	return Required.HeapClass != ERHIHeapClass::Standalone && Required.HeapClass == Heap.HeapClass
		&& Required.SizeBytes && Offset <= Heap.SizeBytes && Required.SizeBytes <= Heap.SizeBytes - Offset
		&& std::has_single_bit(Required.Alignment)
		&& Heap.BaseOffset % Required.Alignment == 0 && Offset % Required.Alignment == 0;
}

FRHIMemoryRequirements FVulkanResourceManager::GetTextureMemoryRequirements(const FRHITextureDesc& Desc)
{
	FRHIMemoryRequirements Out{};
	std::array<std::uint32_t, 2> SharedFamilies{};
	const auto SharedFamilyCount = GetSharedQueueFamilies(SharedFamilies, CanUseOnCompute(Desc.Usage));
	VkImageCreateInfo ImageInfo{};
	if (Device == VK_NULL_HANDLE || !Context
		|| !PrepareTexture(Desc, *Context, { SharedFamilies.data(), SharedFamilyCount }, ImageInfo))
	{
		return Out;
	}

	VkImage Probe = VK_NULL_HANDLE;
	if (vkCreateImage(Device, &ImageInfo, nullptr, &Probe) != VK_SUCCESS)
	{
		return Out;
	}
	PlacementProbes.fetch_add(1, std::memory_order_relaxed);
	Out = QueryPlacement(VK_NULL_HANDLE, Probe);
	vkDestroyImage(Device, Probe, nullptr);
	if (HasFlag(Desc.Usage, ERHITextureUsage::Transient)) Out.HeapClass = ERHIHeapClass::Standalone;
	return Out;
}

FRHIMemoryRequirements FVulkanResourceManager::GetBufferMemoryRequirements(const FRHIBufferDesc& Desc)
{
	FRHIMemoryRequirements Out{};
	if (Device == VK_NULL_HANDLE || !Context || !IsValidBuffer(Desc, *Context))
	{
		return Out;
	}

	VkBufferCreateInfo BufferInfo{};
	BufferInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	BufferInfo.size        = Desc.SizeBytes;
	BufferInfo.usage       = ToVkBufferUsage(Desc.Usage);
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
	PlacementProbes.fetch_add(1, std::memory_order_relaxed);
	Out = QueryPlacement(Probe, VK_NULL_HANDLE);
	vkDestroyBuffer(Device, Probe, nullptr);
	if (Desc.Memory != ERHIMemoryUsage::GpuOnly) Out.HeapClass = ERHIHeapClass::Standalone;
	return Out;
}

FRHIAliasingHeapHandle FVulkanResourceManager::CreateAliasingHeap(const FRHIMemoryRequirements& Required)
{
	if (!Device || !Allocator || !Required.SizeBytes || !std::has_single_bit(Required.Alignment)
		|| Required.SizeBytes > UINT64_MAX - Required.Alignment) return {};
	const auto Token = static_cast<std::uint64_t>(Required.HeapClass);
	const auto Type = static_cast<std::uint32_t>(Token & 0x3Fu) - 1u;
	if (Type >= 32u || !(LocalMemoryTypes & (1u << Type))
		|| Required.HeapClass != MakeHeapClass(PlacementGeneration, (Token & 0x40u) != 0, Type)) return {};

	VkMemoryRequirements Reqs{};
	Reqs.size = Required.SizeBytes;
	Reqs.alignment = Required.Alignment;
	Reqs.memoryTypeBits = 1u << Type;
	VmaAllocationCreateInfo AllocInfo{};
	AllocInfo.usage = VMA_MEMORY_USAGE_UNKNOWN;
	AllocInfo.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
	AllocInfo.flags = VMA_ALLOCATION_CREATE_CAN_ALIAS_BIT;
	VmaAllocation Allocation = VK_NULL_HANDLE;
	VmaAllocationInfo Info{};
	const VkResult Result = vmaAllocateMemory(Allocator, &Reqs, &AllocInfo, &Allocation, &Info);
	if (Result != VK_SUCCESS || !Allocation) return {};
	if (!Info.deviceMemory || Info.memoryType != Type || Info.offset % Required.Alignment != 0)
	{
		vmaFreeMemory(Allocator, Allocation);
		return {};
	}
	FVulkanAliasingHeap Entry{};
	Entry.Allocation = Allocation;
	Entry.Memory = Info.deviceMemory;
	Entry.BaseOffset = Info.offset;
	Entry.SizeBytes = Required.SizeBytes;
	Entry.HeapClass = Required.HeapClass;
	return Publish(AliasingHeaps, Entry, EDeferredType::AliasingHeap);
}

bool FVulkanResourceManager::DestroyAliasingHeap(FRHIAliasingHeapHandle Handle)
{
	FVulkanAliasingHeap Entry;
	if (!ReserveRetirement()) { return false; }
	if (!AliasingHeaps.Remove(Handle, Entry))
	{
		return false;
	}
	FDeferredDelete Delete{};
	Delete.Type         = EDeferredType::AliasingHeap;
	Delete.AliasingHeap = std::move(Entry);
	PushDeferred(std::move(Delete));
	return true;
}

FRHIBufferHandle FVulkanResourceManager::CreateAliasedBuffer(FRHIAliasingHeapHandle Heap,
	std::uint64_t HeapOffset, const FRHIBufferDesc& Desc)
{
	if (!Heap.IsValid()) { return {}; }
	if (Device == VK_NULL_HANDLE || Allocator == VK_NULL_HANDLE || !Context || !IsValidBuffer(Desc, *Context)
		|| Desc.Memory != ERHIMemoryUsage::GpuOnly)
	{
		return {};
	}

	FVulkanAliasingHeap HeapEntry;
	if (!AliasingHeaps.Get(Heap, HeapEntry) || HeapEntry.Allocation == VK_NULL_HANDLE)
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "CreateAliasedBuffer got stale aliasing heap ("
			<< Heap.Index << "/" << Heap.Generation << ")");
		return {};
	}

	VkBufferCreateInfo BufferInfo{};
	BufferInfo.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	BufferInfo.size        = Desc.SizeBytes;
	BufferInfo.usage       = ToVkBufferUsage(Desc.Usage);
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

	if (!FitsHeap(HeapEntry, HeapOffset, QueryPlacement(Buffer, VK_NULL_HANDLE)))
	{
		vkDestroyBuffer(Device, Buffer, nullptr);
		return {};
	}
	const VkResult BindResult = vmaBindBufferMemory2(Allocator, HeapEntry.Allocation,
		static_cast<VkDeviceSize>(HeapOffset), Buffer, nullptr);
	if (BindResult != VK_SUCCESS)
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "vmaBindBufferMemory2 failed: " << static_cast<int>(BindResult));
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
	Entry.HeapOffset = HeapOffset;
	Entry.HeapLifetime = HeapEntry.Lifetime;
	if (HasFlag(Desc.Usage, ERHIBufferUsage::DeviceAddress))
	{
		VkBufferDeviceAddressInfo AddressInfo{};
		AddressInfo.sType  = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
		AddressInfo.buffer = Buffer;
		Entry.DeviceAddress = vkGetBufferDeviceAddress(Device, &AddressInfo);
	}
	return Publish(Buffers, Entry, EDeferredType::Buffer);
}

FRHITextureHandle FVulkanResourceManager::CreateAliasedTexture(FRHIAliasingHeapHandle Heap,
	std::uint64_t HeapOffset, const FRHITextureDesc& Desc)
{
	std::array<std::uint32_t, 2> SharedFamilies{};
	const auto SharedFamilyCount = GetSharedQueueFamilies(SharedFamilies, CanUseOnCompute(Desc.Usage));
	VkImageCreateInfo ImageInfo{};
	if (Device == VK_NULL_HANDLE || !Context
		|| !PrepareTexture(Desc, *Context, { SharedFamilies.data(), SharedFamilyCount }, ImageInfo))
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "CreateTexture rejected unsupported or invalid descriptor ("
			<< Desc.Width << "x" << Desc.Height << ")");
		return {};
	}

	const bool b3D      = ImageInfo.imageType == VK_IMAGE_TYPE_3D;
	const bool bCube    = Desc.Dimension == ERHITextureDimension::TextureCube;
	const bool b2DArray = Desc.Dimension == ERHITextureDimension::Texture2DArray;
	const auto ArrayLayers = ImageInfo.arrayLayers;
	const auto Format = ImageInfo.format;

	VkImage       Image      = VK_NULL_HANDLE;
	VmaAllocation Allocation = VK_NULL_HANDLE;
	bool          bAliased   = false;
	FVulkanAliasingHeap HeapEntry;
	if (Heap.IsValid())
	{
		if (HasFlag(Desc.Usage, ERHITextureUsage::Transient)
			|| !AliasingHeaps.Get(Heap, HeapEntry) || HeapEntry.Allocation == VK_NULL_HANDLE)
		{
			MAHO_RHI_LOG(Error, "RHI.Resources", "CreateAliasedTexture got stale aliasing heap ("
				<< Heap.Index << "/" << Heap.Generation << ")");
			return {};
		}
		if (vkCreateImage(Device, &ImageInfo, nullptr, &Image) != VK_SUCCESS)
		{
			MAHO_RHI_LOG(Error, "RHI.Resources", "vkCreateImage(aliased " << Desc.Width << "x"
				<< Desc.Height << ") failed");
			return {};
		}
		if (!FitsHeap(HeapEntry, HeapOffset, QueryPlacement(VK_NULL_HANDLE, Image)))
		{
			vkDestroyImage(Device, Image, nullptr);
			return {};
		}
		const VkResult BindResult = vmaBindImageMemory2(Allocator, HeapEntry.Allocation,
			static_cast<VkDeviceSize>(HeapOffset), Image, nullptr);
		if (BindResult != VK_SUCCESS)
		{
			MAHO_RHI_LOG(Error, "RHI.Resources", "vmaBindImageMemory2 failed: "
				<< static_cast<int>(BindResult));
			vkDestroyImage(Device, Image, nullptr);
			return {};
		}
		bAliased = true;
	}
	else
	{
		VmaAllocationCreateInfo AllocationInfo = MakeDeviceLocalAllocation();
		if ((ImageInfo.usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) != 0)
		{
			// Prefer tile memory when available. Let VMA select a compatible type once.
			AllocationInfo.preferredFlags |= VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT;
		}
		const VkResult Result = vmaCreateImage(Allocator, &ImageInfo, &AllocationInfo, &Image, &Allocation, nullptr);
		if (Result != VK_SUCCESS)
		{
			MAHO_RHI_LOG(Error, "RHI.Resources", "vmaCreateImage(" << Desc.Width << "x"
				<< Desc.Height << ", format=" << static_cast<int>(Format) << ") failed: "
				<< static_cast<int>(Result));
			return {};
		}
	}

	FDeferredDelete Created{};
	Created.Type = EDeferredType::Texture;
	auto& Entry = Created.Texture;
	if (HasFlag(Desc.Usage, ERHITextureUsage::Sampled)
		|| HasFlag(Desc.Usage, ERHITextureUsage::TransferSrc)
		|| HasFlag(Desc.Usage, ERHITextureUsage::TransferDst))
	{
		VkFormatProperties Props{};
		vkGetPhysicalDeviceFormatProperties(Context->GetPhysicalDevice(), Format, &Props);
		Entry.FormatFeatures = Props.optimalTilingFeatures;
	}
	Entry.Image = Image;
	Entry.Allocation = Allocation;
	Entry.bAliased = bAliased;
	const auto Rollback = [this](FDeferredDelete* Object) noexcept { ReleaseDeferred(*Object, false); };
	std::unique_ptr<FDeferredDelete, decltype(Rollback)> Owner(&Created, Rollback);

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
			MAHO_RHI_LOG(Error, "RHI.Resources", "vkCreateImageView for " << Desc.Width << "x"
				<< Desc.Height << " texture failed");
			return {};
		}

		Entry.View = View;
		// Sampling a combined depth-stencil image (e.g. D24_UNorm_S8_UInt) in a shader requires a
		// depth-only aspect mask on the sampled VkImageView (Vulkan spec forbids BOTH depth+stencil
		// aspects in a sampled image descriptor).
		if (HasStencilAspect(Desc.Format) && HasFlag(Desc.Usage, ERHITextureUsage::Sampled))
		{
			VkImageViewCreateInfo DepthViewInfo          = ViewInfo;
			DepthViewInfo.subresourceRange.aspectMask    = VK_IMAGE_ASPECT_DEPTH_BIT;
			if (vkCreateImageView(Device, &DepthViewInfo, nullptr, &SampledView) != VK_SUCCESS)
			{
				MAHO_RHI_LOG(Error, "RHI.Resources", "vkCreateImageView(depth sampled) failed");
				return {};
			}
			Entry.SampledView = SampledView;
		}
	}

#if defined(MAHO_TEST_RHI_EXECUTION)
	if (InjectOnce("TextureException")) throw std::bad_alloc{};
#endif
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
	Entry.HeapLifetime = HeapEntry.Lifetime;

	const bool bNeedsStorageViews = HasFlag(Desc.Usage, ERHITextureUsage::Storage)
		&& (ImageInfo.mipLevels > 1 || bCube || b2DArray) && View != VK_NULL_HANDLE;
	if (bNeedsStorageViews)
	{
		auto& MipViews = Entry.StorageMipViews;
		MipViews = std::make_shared<FVulkanStorageMipViews>();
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
				MAHO_RHI_LOG(Error, "RHI.Resources", "vkCreateImageView for storage mip " << Mip << " of "
					<< Desc.Width << "x" << Desc.Height << " failed");
				return {};
			}
			++MipViews->Count;
		}
	}

	// Per-(Mip, Layer) 2D attachment views enable rendering directly to any CSM array slice, cubemap
	// face, or specific mip level (without mutating descriptor pools or locking during parallel record).
	const bool bIsAttachment = HasFlag(Desc.Usage, ERHITextureUsage::ColorAttachment)
		|| HasFlag(Desc.Usage, ERHITextureUsage::DepthStencilAttachment);
	const bool bNeedsSubViews = bIsAttachment && !b3D && (ImageInfo.mipLevels > 1 || ArrayLayers > 1)
		&& View != VK_NULL_HANDLE;
	if (bNeedsSubViews)
	{
		auto& SubViews = Entry.AttachmentSubViews;
		SubViews = std::make_shared<FVulkanAttachmentSubViews>();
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
					SubViews->Views[FlatIdx] = VK_NULL_HANDLE;
					MAHO_RHI_LOG(Error, "RHI.Resources", "vkCreateImageView for attachment sub-view (mip="
						<< Mip << ", layer=" << Layer << ") failed");
					return {};
				}
			}
		}
	}

	(void)Owner.release(); // Publish owns rollback from here.
	return Publish(Textures, Entry, EDeferredType::Texture);
}

bool FVulkanResourceManager::DestroyTexture(FRHITextureHandle Handle)
{
	FVulkanTexture Entry;
	if (!ReserveRetirement()) { return false; }
	if (!Textures.Remove(Handle, Entry))
	{
		MAHO_RHI_LOG(Warn, "RHI.Resources", "DestroyTexture ignored a stale or external swapchain handle ("
			<< Handle.Index << "/" << Handle.Generation << ")");
		return false;
	}

	FDeferredDelete Delete{};
	Delete.Type    = EDeferredType::Texture;
	Delete.Texture = std::move(Entry);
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
	return Publish(Textures, Entry, EDeferredType::Texture);
}

void FVulkanResourceManager::UnregisterExternalSwapchainTexture(FRHITextureHandle Handle)
{
	if (!Handle.IsValid())
	{
		return;
	}
	FVulkanTexture Entry;
	(void)Textures.Remove(Handle, Entry, true);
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
		DDesc.storeOp        = Key.DepthStoreOp;
		DDesc.stencilLoadOp  = Key.bHasStencil ? Key.StencilLoadOp : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		DDesc.stencilStoreOp = Key.bHasStencil ? Key.StencilStoreOp : VK_ATTACHMENT_STORE_OP_DONT_CARE;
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
		MAHO_RHI_LOG(Error, "RHI.Resources", "vkCreateRenderPass(fallback cache) failed (colors="
			<< Key.ColorCount << ", depth=" << static_cast<int>(Key.DepthFormat) << ")");
		return VK_NULL_HANDLE;
	}

	const auto Destroy = [this](VkRenderPass* Handle) noexcept { vkDestroyRenderPass(Device, *Handle, nullptr); };
	std::unique_ptr<VkRenderPass, decltype(Destroy)> Owner(&RenderPass, Destroy);
	const std::lock_guard Lock(RenderPassCacheMutex);
	const auto [It, bInserted] = RenderPassCache.emplace(Key, RenderPass);
	if (!bInserted) return It->second;
	(void)Owner.release();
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
		MAHO_RHI_LOG(Error, "RHI.Resources", "vkCreateFramebuffer(fallback cache) failed ("
			<< Key.Width << "x" << Key.Height << ", views=" << Key.ViewCount << ")");
		return VK_NULL_HANDLE;
	}

	const auto Destroy = [this](VkFramebuffer* Handle) noexcept { vkDestroyFramebuffer(Device, *Handle, nullptr); };
	std::unique_ptr<VkFramebuffer, decltype(Destroy)> Owner(&Framebuffer, Destroy);
	const std::lock_guard Lock(FramebufferCacheMutex);
	const auto [It, bInserted] = FramebufferCache.emplace(Key, Framebuffer);
	if (!bInserted) return It->second;
	(void)Owner.release();
	return Framebuffer;
}

bool FVulkanResourceManager::UploadTextureBlocking(FRHITextureHandle Handle, std::span<const std::byte> PixelData)
{
	FVulkanTexture Destination;
	if (!Textures.Get(Handle, Destination) || !Destination.Image || !UploadCommandPool
		|| Destination.Dimension != ERHITextureDimension::Texture2D || Destination.ArrayLayers != 1
		|| Destination.MipLevels != 1 || Destination.SampleCount != ERHISampleCount::Count1
		|| Destination.Aspect != VK_IMAGE_ASPECT_COLOR_BIT
		|| !HasFlag(Destination.Usage, ERHITextureUsage::TransferDst)
		|| !HasFlag(Destination.Usage, ERHITextureUsage::Sampled))
	{
		return false;
	}
	const auto Needed = GetFormatLinearSize(Destination.Format, Destination.Width, Destination.Height, 1, 1);
	if (Needed == 0 || PixelData.size() != Needed) return false;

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
		MAHO_RHI_LOG(Error, "RHI.Resources", "texture staging allocation (" << PixelData.size() << ") failed");
		return false;
	}

	bool bSucceeded = false;
	if (StagingDetails.pMappedData != nullptr)
	{
		std::memcpy(StagingDetails.pMappedData, PixelData.data(), PixelData.size());
		if (!Context->CheckExecution(vmaFlushAllocation(Allocator, StagingAllocation, 0, PixelData.size())))
		{
			vmaDestroyBuffer(Allocator, Staging, StagingAllocation);
			return false;
		}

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
				// This call replaces the entire image. No other mip or layer can be discarded.
				const auto* DynFns = &Context->DynamicFunctions();
				(void)RecordImageBarrier(CommandBuffer, Destination.Image, Destination.Aspect,
					ERHITextureState::Undefined, ERHITextureState::TransferDst, 0, 1, 0, 1, false, DynFns);

				VkBufferImageCopy Copy{};
				Copy.imageSubresource = VkImageSubresourceLayers{ Destination.Aspect, 0, 0, 1 };
				Copy.imageExtent = VkExtent3D{ Destination.Width, Destination.Height, 1 };
				vkCmdCopyBufferToImage(CommandBuffer, Staging, Destination.Image,
					VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Copy);

				(void)RecordImageBarrier(CommandBuffer, Destination.Image, Destination.Aspect,
					ERHITextureState::TransferDst, ERHITextureState::ShaderRead, 0, 1, 0, 1, false, DynFns);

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
		MAHO_RHI_LOG(Error, "RHI.Resources", "UploadTexture staging copy failed ("
			<< Destination.Width << "x" << Destination.Height << ")");
	}
	return bSucceeded;
}

namespace
{

// Keep the version-1 Vulkan blob format private and byte-compatible.
inline constexpr std::uint32_t KPipelineCacheMagic0      = 0x4D41484Fu; // 'M''A''H''O'
inline constexpr std::uint32_t KPipelineCacheMagic1      = 0x43414348u; // 'C''A''C''H'
inline constexpr std::uint16_t KPipelineCacheVersion     = 1u;
inline constexpr std::uint32_t KPipelineCacheHeaderBytes = 32u;

struct FVulkanPipelineCacheHeader
{
	std::uint32_t Magic0       = KPipelineCacheMagic0;
	std::uint32_t Magic1       = KPipelineCacheMagic1;
	std::uint16_t Version      = KPipelineCacheVersion;
	std::uint16_t HeaderBytes  = static_cast<std::uint16_t>(KPipelineCacheHeaderBytes);
	std::uint32_t VendorId     = 0;
	std::uint32_t DeviceId     = 0;
	std::uint32_t ApiVersion   = 0;
	std::uint32_t PayloadBytes = 0;
	std::uint32_t PayloadCrc32 = 0;
};

static_assert(sizeof(FVulkanPipelineCacheHeader) == KPipelineCacheHeaderBytes,
	"FVulkanPipelineCacheHeader must be exactly 32 bytes");
static_assert(std::is_trivially_copyable_v<FVulkanPipelineCacheHeader>
		&& std::is_standard_layout_v<FVulkanPipelineCacheHeader>,
	"FVulkanPipelineCacheHeader must be trivially copyable and standard layout");

[[nodiscard]] inline std::uint32_t ComputePipelineCacheCrc32(std::span<const std::byte> Bytes) noexcept
{
	std::uint32_t Crc = 0xFFFFFFFFu;
	for (const std::byte Value : Bytes)
	{
		Crc ^= static_cast<std::uint32_t>(Value);
		for (std::uint32_t Bit = 0; Bit < 8u; ++Bit)
		{
			const std::uint32_t Mask = 0u - (Crc & 1u);
			Crc = (Crc >> 1u) ^ (0xEDB88320u & Mask);
		}
	}
	return ~Crc;
}

} // namespace

bool FVulkanResourceManager::LoadPipelineCacheBytes(std::span<const std::byte> CacheBytes)
{
	if (Device == VK_NULL_HANDLE || Context == nullptr
		|| Context->GetPipelineCache() == VK_NULL_HANDLE)
	{
		MAHO_RHI_LOG(Error, "RHI.Resources",
			"LoadPipelineCacheBytes rejected: this device has no VkPipelineCache");
		RejectedLoadCount.fetch_add(1, std::memory_order_relaxed);
		return false;
	}

	// ONE rejection helper, so every refusal below bumps the same counter and logs the same way: a
	// container that does not pass is never partially merged, which is what stops a foreign / torn file
	// from poisoning the live cache.
	const auto Reject = [this](const char* Reason) -> bool
	{
		// Shipping omits the log expression.
		(void)Reason;
		MAHO_RHI_LOG(Error, "RHI.Resources", "LoadPipelineCacheBytes rejected the container: "
			<< Reason << " (the live cache is left untouched)");
		RejectedLoadCount.fetch_add(1, std::memory_order_relaxed);
		return false;
	};

	if (CacheBytes.size() < KPipelineCacheHeaderBytes)
	{
		return Reject("shorter than the 32-byte container header");
	}

	FVulkanPipelineCacheHeader Header{};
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
		MAHO_RHI_LOG(Error, "RHI.Resources",
			"LoadPipelineCacheBytes rejected a container from a DIFFERENT GPU (file "
			<< std::showbase << std::hex << Header.VendorId << ":"
			<< Header.DeviceId << ", this device " << Context->GetVendorId() << ":"
			<< Context->GetDeviceId() << ")");
		RejectedLoadCount.fetch_add(1, std::memory_order_relaxed);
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
			MAHO_RHI_LOG(Error, "RHI.Resources", "vkCreatePipelineCache(initialData = "
				<< Payload.size() << " bytes) failed: " << static_cast<int>(CreateResult));
			RejectedLoadCount.fetch_add(1, std::memory_order_relaxed);
			return false;
		}

		const VkResult MergeResult = vkMergePipelineCaches(Device, Context->GetPipelineCache(), 1,
			&Transient);
		vkDestroyPipelineCache(Device, Transient, nullptr);
		if (MergeResult != VK_SUCCESS)
		{
			MAHO_RHI_LOG(Error, "RHI.Resources", "vkMergePipelineCaches failed: "
				<< static_cast<int>(MergeResult));
			RejectedLoadCount.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
	}

	LastLoadedBytes.store(CacheBytes.size(), std::memory_order_relaxed);
	return true;
}

bool FVulkanResourceManager::SavePipelineCacheBytes(std::vector<std::byte>& OutCacheBytes)
{
	OutCacheBytes.clear();

	if (Device == VK_NULL_HANDLE || Context == nullptr
		|| Context->GetPipelineCache() == VK_NULL_HANDLE)
	{
		MAHO_RHI_LOG(Error, "RHI.Resources",
			"SavePipelineCacheBytes failed: this device has no VkPipelineCache");
		return false;
	}
	const VkPipelineCache Cache = Context->GetPipelineCache();

	std::size_t Size = 0;
	if (vkGetPipelineCacheData(Device, Cache, &Size, nullptr) != VK_SUCCESS)
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "vkGetPipelineCacheData(size) failed");
		return false;
	}

	if (Size > 0xFFFFFFFFu || Size > OutCacheBytes.max_size() - KPipelineCacheHeaderBytes)
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "pipeline cache payload too large (" << Size << " bytes)");
		return false;
	}

	OutCacheBytes.resize(KPipelineCacheHeaderBytes + Size);
	if (Size > 0 && vkGetPipelineCacheData(Device, Cache, &Size,
		OutCacheBytes.data() + KPipelineCacheHeaderBytes) != VK_SUCCESS)
	{
		OutCacheBytes.clear();
		MAHO_RHI_LOG(Error, "RHI.Resources", "vkGetPipelineCacheData(payload) failed");
		return false;
	}
	OutCacheBytes.resize(KPipelineCacheHeaderBytes + Size);

	FVulkanPipelineCacheHeader Header{};
	Header.VendorId     = Context->GetVendorId();
	Header.DeviceId     = Context->GetDeviceId();
	Header.ApiVersion   = Context->GetApiVersion();
	Header.PayloadBytes = static_cast<std::uint32_t>(Size);
	Header.PayloadCrc32 = ComputePipelineCacheCrc32(
		std::span<const std::byte>(OutCacheBytes).subspan(KPipelineCacheHeaderBytes));
	std::memcpy(OutCacheBytes.data(), &Header, sizeof(Header));
	LastSavedBytes.store(OutCacheBytes.size(), std::memory_order_relaxed);
	return true;
}

FRHIPipelineHandle FVulkanResourceManager::CreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc)
{
	if (Device == VK_NULL_HANDLE || Context == nullptr)
	{
		return {};
	}

	const auto& Caps = Context->Capabilities();
	if (!Desc.Targets.IsValid())
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "CreateGraphicsPipeline invalid or empty attachment layout");
		return {};
	}
	if (Desc.Targets.ColorAttachmentCount > Caps.MaxColorAttachments)
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "CreateGraphicsPipeline requested "
			<< Desc.Targets.ColorAttachmentCount << " color attachments (limit="
			<< Caps.MaxColorAttachments << ")");
		return {};
	}
	const bool bHasColor = Desc.Targets.ColorAttachmentCount > 0;
	const bool bHasDepth = Desc.Targets.DepthFormat != ERHIFormat::Unknown;
	const auto ValidStencil = [](const FRHIStencilFaceState& Face) noexcept
	{
		return Face.FailOp <= ERHIStencilOp::DecrementAndWrap
			&& Face.PassOp <= ERHIStencilOp::DecrementAndWrap
			&& Face.DepthFailOp <= ERHIStencilOp::DecrementAndWrap
			&& Face.CompareOp <= ERHICompareOp::Never;
	};
	FVulkanPipeline Entry{};
	if (!ReadStageBindings(Desc.VertexShader, Desc.Layout, *Context, Entry)
		|| (!Desc.FragmentShader.IsOmitted()
			&& !ReadStageBindings(Desc.FragmentShader, Desc.Layout, *Context, Entry)))
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "CreateGraphicsPipeline requires valid, aligned SPIR-V stages matching the layout");
		return {};
	}
	if (!IsValidLayout(Desc.Layout, *Context) || !IsValidSampleCount(Desc.Targets.SampleCount, Caps)
		|| !IsValidVertexInput(Desc, Context->Support().Limits, Entry.RequiredVertexBindings)
		|| Desc.Topology > ERHIPrimitiveTopology::PointList || Desc.CullMode > ERHICullMode::Front
		|| Desc.FrontFace > ERHIFrontFace::Clockwise || Desc.PolygonMode > ERHIPolygonMode::Wireframe
		|| Desc.DepthCompareOp > ERHICompareOp::Never
		|| (Desc.PolygonMode == ERHIPolygonMode::Wireframe && !Caps.bFillModeNonSolid)
		|| (Desc.bDepthClamp && !Caps.bDepthClamp)
		|| (bHasDepth && Desc.bDepthBias && (!std::isfinite(Desc.DepthBiasConstant) || !std::isfinite(Desc.DepthBiasSlope)))
		|| (Desc.bStencilTest && (!HasStencilAspect(Desc.Targets.DepthFormat)
			|| !ValidStencil(Desc.StencilFront) || !ValidStencil(Desc.StencilBack))))
	{
		MAHO_RHI_LOG(Error, "RHI.Resources",
			"CreateGraphicsPipeline invalid or unsupported layout, depth, raster or sample state ('"
			<< Desc.DebugName << "')");
		return {};
	}
	for (std::uint32_t Index = 0; Index < Desc.Targets.ColorAttachmentCount; ++Index)
	{
		const auto Format = Desc.Targets.ColorFormats[Index];
		const auto Blend = Desc.ColorBlendModes[Index];
		if (ToVkFormat(Format) == VK_FORMAT_UNDEFINED
			|| Blend > ERHIBlendModeType::PremultipliedAlpha
			|| (IsIntegerColorFormat(Format) && Blend != ERHIBlendModeType::Opaque)
			|| (!Caps.bIndependentBlend && Blend != Desc.ColorBlendModes[0]))
		{
			MAHO_RHI_LOG(Error, "RHI.Resources",
				"CreateGraphicsPipeline invalid format or unsupported blend at attachment "
				<< Index);
			return {};
		}
	}
	if (Desc.FragmentShader.IsOmitted() && bHasColor)
	{
		// A fragment stage is OPTIONAL only where its outputs are irrelevant (a depth-only pass). A color
		// pipeline with no fragment shader would leave its attachment unwritten, which is never intended.
		MAHO_RHI_LOG(Error, "RHI.Resources",
			"CreateGraphicsPipeline requires a fragment shader unless it is a depth-only pipeline");
		return {};
	}

	auto CreateModule = [this](FRHIShaderBytecode Shader, VkShaderModule& OutModule)
	{
		VkShaderModuleCreateInfo CreateInfo{};
		CreateInfo.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
		CreateInfo.codeSize = Shader.Bytes.size();
		CreateInfo.pCode    = reinterpret_cast<const std::uint32_t*>(Shader.Bytes.data());
		if (vkCreateShaderModule(Device, &CreateInfo, nullptr, &OutModule) == VK_SUCCESS) return true;
		OutModule = VK_NULL_HANDLE;
		return false;
	};

	FPipelineCreation Creation{ Device };
	auto& VertexModule = Creation.First;
	auto& FragmentModule = Creation.Fragment;
	if (!CreateModule(Desc.VertexShader, VertexModule))
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "vertex shader module creation failed");
		return {};
	}
	if (!Desc.FragmentShader.IsOmitted() && !CreateModule(Desc.FragmentShader, FragmentModule))
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "fragment shader module creation failed");
		return {};
	}

	const auto SetLayout = GetSetLayout(Desc.Layout);
	if (SetLayout == VK_NULL_HANDLE)
	{
		return {};
	}

	if (Desc.Layout.bUseBindless && BindlessSetLayout == VK_NULL_HANDLE)
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "CreateGraphicsPipeline('"
			<< Desc.DebugName << "') requested Set 1 Bindless, but Bindless is unavailable on this tier");
		return {};
	}

	VkPushConstantRange PushRange{};
	PushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
	PushRange.offset     = 0;
	PushRange.size       = Desc.Layout.PushConstantBytes;

	const std::array<VkDescriptorSetLayout, 2> PipelineSetLayouts = { SetLayout, BindlessSetLayout };
	VkPipelineLayoutCreateInfo LayoutInfo{};
	LayoutInfo.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	LayoutInfo.setLayoutCount         = Desc.Layout.bUseBindless ? 2u : 1u;
	LayoutInfo.pSetLayouts            = PipelineSetLayouts.data();
	LayoutInfo.pushConstantRangeCount = Desc.Layout.PushConstantBytes > 0 ? 1u : 0u;
	LayoutInfo.pPushConstantRanges    = Desc.Layout.PushConstantBytes > 0 ? &PushRange : nullptr;

	auto& PipelineLayout = Creation.Layout;
	if (vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &PipelineLayout) != VK_SUCCESS)
	{
		PipelineLayout = VK_NULL_HANDLE;
		MAHO_RHI_LOG(Error, "RHI.Resources", "vkCreatePipelineLayout failed");
		return {};
	}

	std::array<VkPipelineShaderStageCreateInfo, 2> Stages{};
	std::uint32_t StageCount = 0;
	{
		VkPipelineShaderStageCreateInfo Stage{};
		Stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		Stage.stage  = VK_SHADER_STAGE_VERTEX_BIT;
		Stage.module = VertexModule;
		Stage.pName  = "main";
		Stages[StageCount++] = Stage;
	}
	if (FragmentModule != VK_NULL_HANDLE)
	{
		VkPipelineShaderStageCreateInfo Stage{};
		Stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		Stage.stage  = VK_SHADER_STAGE_FRAGMENT_BIT;
		Stage.module = FragmentModule;
		Stage.pName  = "main";
		Stages[StageCount++] = Stage;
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
	Multisample.rasterizationSamples = ToVkSampleCount(Desc.Targets.SampleCount);

	const bool bHasStencil = bHasDepth && HasStencilAspect(Desc.Targets.DepthFormat);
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

	const auto BuildBlendAttachment = [](ERHIBlendModeType Mode) noexcept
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
	for (std::uint32_t Index = 0; Index < Desc.Targets.ColorAttachmentCount; ++Index)
	{
		ColorBlendAttachments[Index] = BuildBlendAttachment(Desc.ColorBlendModes[Index]);
		ColorFormatValues[Index]     = ToVkFormat(Desc.Targets.ColorFormats[Index]);
	}

	VkPipelineColorBlendStateCreateInfo ColorBlend{};
	ColorBlend.sType           = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	ColorBlend.attachmentCount = Desc.Targets.ColorAttachmentCount;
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

	const VkFormat DepthFormatValue   = bHasDepth ? ToVkFormat(Desc.Targets.DepthFormat) : VK_FORMAT_UNDEFINED;
	const VkFormat StencilFormatValue = bHasStencil ? DepthFormatValue : VK_FORMAT_UNDEFINED;

	VkPipelineRenderingCreateInfo RenderingCreateInfo{};

	VkGraphicsPipelineCreateInfo PipelineInfo{};
	PipelineInfo.sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	PipelineInfo.stageCount          = StageCount;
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

	const bool bUseDynamicRendering = Context->DynamicFunctions().bUseDynamicRendering;
	VkRenderPass CompatibleRenderPass = VK_NULL_HANDLE;
	if (bUseDynamicRendering)
	{
		RenderingCreateInfo.sType                   = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
		RenderingCreateInfo.colorAttachmentCount    = Desc.Targets.ColorAttachmentCount;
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
		RPKey.ColorCount = Desc.Targets.ColorAttachmentCount;
		for (std::uint32_t I = 0; I < Desc.Targets.ColorAttachmentCount; ++I)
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
		RPKey.Samples        = ToVkSampleCount(Desc.Targets.SampleCount);
		RPKey.bHasStencil    = bHasStencil;
		CompatibleRenderPass = GetOrCreateRenderPass(RPKey);
		if (CompatibleRenderPass == VK_NULL_HANDLE)
		{
			return {};
		}
		PipelineInfo.pNext      = nullptr;
		PipelineInfo.renderPass = CompatibleRenderPass;
		PipelineInfo.subpass    = 0;
	}

	VkPipeline Pipeline = VK_NULL_HANDLE;
	const VkPipelineCache PipelineCache = Context->GetPipelineCache();
	const VkResult Result = vkCreateGraphicsPipelines(Device, PipelineCache, 1, &PipelineInfo,
		nullptr, &Pipeline);

	if (Result != VK_SUCCESS)
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "vkCreateGraphicsPipelines failed: " << static_cast<int>(Result));
		return {};
	}
	CreatedPipelineCount.fetch_add(1, std::memory_order_relaxed);

	Entry.Pipeline                   = Pipeline;
	Entry.Layout                     = std::exchange(PipelineLayout, VK_NULL_HANDLE);
	Entry.SetLayout                  = SetLayout;
	Entry.Bindings = Desc.Layout;
	Entry.bUsesStencil = bUseStencil;
	Entry.Attachments = { ColorFormatValues, DepthFormatValue, Multisample.rasterizationSamples };
	Entry.bWritesDepthStencil = bHasDepth && Desc.WritesDepthStencil();
	return Publish(Pipelines, Entry, EDeferredType::Pipeline);
}

FRHIComputePipelineHandle FVulkanResourceManager::CreateComputePipeline(
	const FRHIComputePipelineDesc& Desc)
{
	if (Device == VK_NULL_HANDLE || Context == nullptr)
	{
		return {};
	}
	FVulkanPipeline Entry{};
	Entry.bCompute = true;
	if (!IsValidLayout(Desc.Layout, *Context)
		|| !ReadStageBindings(Desc.ComputeShader, Desc.Layout, *Context, Entry))
	{
		MAHO_RHI_LOG(Error, "RHI.Resources",
			"CreateComputePipeline requires valid, aligned SPIR-V and a supported layout ('"
			<< Desc.DebugName << "')");
		return {};
	}

	VkShaderModuleCreateInfo ModuleInfo{};
	ModuleInfo.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	ModuleInfo.codeSize = Desc.ComputeShader.Bytes.size();
	ModuleInfo.pCode    = reinterpret_cast<const std::uint32_t*>(Desc.ComputeShader.Bytes.data());

	FPipelineCreation Creation{ Device };
	auto& Module = Creation.First;
	if (vkCreateShaderModule(Device, &ModuleInfo, nullptr, &Module) != VK_SUCCESS)
	{
		Module = VK_NULL_HANDLE;
		MAHO_RHI_LOG(Error, "RHI.Resources", "compute shader module creation failed ('"
			<< Desc.DebugName << "')");
		return {};
	}

	const auto SetLayout = GetSetLayout(Desc.Layout);
	if (SetLayout == VK_NULL_HANDLE)
	{
		return {};
	}

	if (Desc.Layout.bUseBindless && BindlessSetLayout == VK_NULL_HANDLE)
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "CreateComputePipeline('"
			<< Desc.DebugName << "') requested Set 1 Bindless, but Bindless is unavailable on this tier");
		return {};
	}

	VkPushConstantRange PushRange{};
	PushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	PushRange.offset     = 0;
	PushRange.size       = Desc.Layout.PushConstantBytes;

	const std::array<VkDescriptorSetLayout, 2> PipelineSetLayouts = { SetLayout, BindlessSetLayout };
	VkPipelineLayoutCreateInfo LayoutInfo{};
	LayoutInfo.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	LayoutInfo.setLayoutCount         = Desc.Layout.bUseBindless ? 2u : 1u;
	LayoutInfo.pSetLayouts            = PipelineSetLayouts.data();
	LayoutInfo.pushConstantRangeCount = Desc.Layout.PushConstantBytes > 0 ? 1u : 0u;
	LayoutInfo.pPushConstantRanges    = Desc.Layout.PushConstantBytes > 0 ? &PushRange : nullptr;

	auto& PipelineLayout = Creation.Layout;
	if (vkCreatePipelineLayout(Device, &LayoutInfo, nullptr, &PipelineLayout) != VK_SUCCESS)
	{
		PipelineLayout = VK_NULL_HANDLE;
		MAHO_RHI_LOG(Error, "RHI.Resources", "compute vkCreatePipelineLayout failed ('"
			<< Desc.DebugName << "')");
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
	const VkPipelineCache PipelineCache = Context->GetPipelineCache();
	const VkResult Result = vkCreateComputePipelines(Device, PipelineCache, 1, &PipelineInfo,
		nullptr, &Pipeline);

	if (Result != VK_SUCCESS)
	{
		MAHO_RHI_LOG(Error, "RHI.Resources", "vkCreateComputePipelines failed ('" << Desc.DebugName << "'): "
			<< static_cast<int>(Result));
		return {};
	}
	CreatedPipelineCount.fetch_add(1, std::memory_order_relaxed);

	Entry.Pipeline                   = Pipeline;
	Entry.Layout                     = std::exchange(PipelineLayout, VK_NULL_HANDLE);
	Entry.SetLayout                  = SetLayout;
	Entry.Bindings = Desc.Layout;
	return Publish(ComputePipelines, Entry, EDeferredType::ComputePipeline);
}

bool FVulkanResourceManager::DestroyComputePipeline(FRHIComputePipelineHandle Handle)
{
	FVulkanPipeline Entry;
	if (!ReserveRetirement()) { return false; }
	if (!ComputePipelines.Remove(Handle, Entry))
	{
		MAHO_RHI_LOG(Warn, "RHI.Resources", "DestroyComputePipeline ignored a stale handle ("
			<< Handle.Index << "/" << Handle.Generation << ")");
		return false;
	}

	FDeferredDelete Delete{};
	Delete.Type     = EDeferredType::ComputePipeline;
	Delete.Pipeline = std::move(Entry);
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
	if (!ReserveRetirement()) { return false; }
	if (!Pipelines.Remove(Handle, Entry))
	{
		MAHO_RHI_LOG(Warn, "RHI.Resources", "DestroyPipeline ignored a stale handle (" << Handle.Index << "/"
			<< Handle.Generation << ")");
		return false;
	}

	FDeferredDelete Delete{};
	Delete.Type     = EDeferredType::Pipeline;
	Delete.Pipeline = std::move(Entry);
	PushDeferred(std::move(Delete));
	return true;
}

bool FVulkanResourceManager::ReserveRetirement() noexcept
{
	// The RHI thread is the only writer. Reserve before invalidating the
	// handle, so allocation failure leaves ownership in the live pool.
	if (Pending.size() < Pending.capacity()) { return true; }
	try
	{
		std::lock_guard Lock(DeferredMutex);
		Pending.reserve((std::max)(std::size_t{32}, Pending.capacity() * 2));
		return true;
	}
	catch (...)
	{
		if (Context) { (void)Context->CheckExecution(VK_ERROR_OUT_OF_HOST_MEMORY); }
		try
		{
			MAHO_RHI_LOG(Error, "RHI.Resources",
				"Cannot reserve deferred destruction storage, resource retained until device shutdown");
		}
		catch (...) {} // Even diagnostics can run out of host memory.
		return false;
	}
}

void FVulkanResourceManager::PushDeferred(FDeferredDelete&& Entry)
{
	// Admission is serialized with submission. Explicit recording pins cover lists
	// that have not yet been submitted, and the epoch pair covers indirect GPU uses.
	Entry.Frame = SubmittedFrame;
	Entry.Async = SubmittedAsync;
	if (Entry.Frame <= FinishedFrame && Entry.Async <= FinishedAsync && !Entry.Pinned())
	{
		ReleaseDeferred(Entry);
		return;
	}
	std::lock_guard Lock(DeferredMutex);
	Pending.push_back(std::move(Entry));
}

void FVulkanResourceManager::ReleaseDeferred(FDeferredDelete& Entry, bool bPublished)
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
			if (bPublished) BufferDestroys.fetch_add(1, std::memory_order_release);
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
			if (bPublished) TextureDestroys.fetch_add(1, std::memory_order_release);
		}
		break;

	case EDeferredType::AliasingHeap:
		if (Entry.AliasingHeap.Allocation != VK_NULL_HANDLE)
		{
			vmaFreeMemory(Allocator, Entry.AliasingHeap.Allocation);
			if (bPublished) HeapDestroys.fetch_add(1, std::memory_order_release);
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

void FVulkanResourceManager::FlushDeferredDeletes(std::uint64_t CompletedFrame, std::uint64_t CompletedAsync)
{
	FinishedFrame = CompletedFrame;
	FinishedAsync = CompletedAsync;
	if (!RetiredDescriptors.empty())
	{
		std::lock_guard Lock(BindlessMutex);
		std::erase_if(RetiredDescriptors, [this](const FRetiredDescriptor& Descriptor)
		{
			if (Descriptor.Frame > FinishedFrame || Descriptor.Async > FinishedAsync) { return false; }
			BindlessPins[Descriptor.Index].reset();
			BindlessFreeList.push_back(Descriptor.Index);
			return true;
		});
	}

	if (Pending.empty()) { return; }
	std::lock_guard Lock(DeferredMutex);
	// Only visit retired entries. Placed children hold the allocation until the
	// native resource has been destroyed, even if the heap was retired first.
	const auto Drain = [this](bool Heaps)
	{
		std::size_t Retained = 0;
		for (auto& Entry : Pending)
		{
			if ((Entry.Type == EDeferredType::AliasingHeap) == Heaps && Entry.Frame <= FinishedFrame
				&& Entry.Async <= FinishedAsync && !Entry.Pinned())
			{
				ReleaseDeferred(Entry);
				Entry.Buffer.HeapLifetime.reset();
				Entry.Texture.HeapLifetime.reset();
			}
			else
			{
				if (&Entry != &Pending[Retained]) { Pending[Retained] = std::move(Entry); }
				++Retained;
			}
		}
		Pending.resize(Retained);
	};
	Drain(false);
	Drain(true);
	Quarantined = Pending.size();
}

void FVulkanResourceManager::FlushAllDeferredDeletes()
{
	// Only called after a full device drain (or device loss) and command pool shutdown.
	std::lock_guard Lock(DeferredMutex);
	for (auto& Entry : Pending)
	{
		if (Entry.Type != EDeferredType::AliasingHeap) { ReleaseDeferred(Entry); }
	}
	for (auto& Entry : Pending)
	{
		if (Entry.Type == EDeferredType::AliasingHeap) { ReleaseDeferred(Entry); }
	}
	Pending.clear();
	Quarantined = 0;
}

std::size_t FVulkanResourceManager::GetPendingDeleteCount() const
{
	std::lock_guard Lock(DeferredMutex);
	return Pending.size();
}

void FVulkanResourceManager::GetResourceInspectStats(FRHIResourceInspectStats& OutStats) const
{
	OutStats = FRHIResourceInspectStats{};
	// Read destruction first. Seeing a release also observes its earlier creation.
	OutStats.BufferDestroys  = BufferDestroys.load(std::memory_order_acquire);
	OutStats.TextureDestroys = TextureDestroys.load(std::memory_order_acquire);
	OutStats.HeapDestroys    = HeapDestroys.load(std::memory_order_acquire);
	OutStats.BufferCreates   = BufferCreates.load(std::memory_order_relaxed);
	OutStats.TextureCreates  = TextureCreates.load(std::memory_order_relaxed);
	OutStats.HeapCreates     = HeapCreates.load(std::memory_order_relaxed);
	OutStats.PlacementProbes = PlacementProbes.load(std::memory_order_relaxed);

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
			for (std::uint32_t Mip = 0; Mip < T.MipLevels; ++Mip)
			{
				const auto W = (std::max)(1u, T.Width >> Mip);
				const auto H = (std::max)(1u, T.Height >> Mip);
				const auto D = (std::max)(1u, T.Depth >> Mip);
				const auto Bytes = IsDepthFormat(T.Format) ? std::uint64_t{4} * W * H * D * T.ArrayLayers
					: GetFormatLinearSize(T.Format, W, H, D, T.ArrayLayers);
				OutStats.LiveTextureEstBytes += Bytes * static_cast<std::uint32_t>(T.SampleCount);
			}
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
		OutStats.DeferredDestroyPending = Pending.size() - Quarantined;
		OutStats.DeferredDestroyQuarantine = Quarantined;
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
