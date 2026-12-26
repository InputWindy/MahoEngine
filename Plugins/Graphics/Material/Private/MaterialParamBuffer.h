// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Dynamic-capacity unified `MaterialParamSSBO` ring with per-slot dirty-range coalescing,
///        exact-fit slice allocators for ParamData/TextureRefs, and four reserved 1x1 default textures.
#pragma once

#include <Material/MaterialParamLayout.h>
#include <Material/MaterialTypes.h>
#include <RHI/IRHI.h>
#include <RHI/RHIDeferredDestroy.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho::MaterialDetail
{

struct FMaterialSliceAlloc
{
	std::uint32_t Offset = 0;
	std::uint32_t Count  = 0;
};

/// @brief Free-list suballocator over a linear index space (used for `ParamData` vec4s & `TextureRefs`).
class FLinearSliceAllocator
{
public:
	void Reset(std::uint32_t InCapacity)
	{
		Capacity = InCapacity;
		LiveSlices = 0;
		FreeList.clear();
		if (InCapacity > 0u)
		{
			FreeList.push_back(FMaterialSliceAlloc{ 0u, InCapacity });
		}
	}

	void Grow(std::uint32_t NewCapacity)
	{
		// RebuildAndGrow copies both allocators, even when only one grows.
		// A vector copy need not preserve the spare slots reserved by Allocate.
		ReserveReturns(NewCapacity > Capacity ? 1u : 0u);
		if (NewCapacity <= Capacity)
		{
			return;
		}
		const std::uint32_t Added = NewCapacity - Capacity;
		if (!FreeList.empty() && (FreeList.back().Offset + FreeList.back().Count) == Capacity)
		{
			FreeList.back().Count += Added;
		}
		else
		{
			FreeList.push_back(FMaterialSliceAlloc{ Capacity, Added });
		}
		Capacity = NewCapacity;
	}

	[[nodiscard]] bool Allocate(std::uint32_t Count, std::uint32_t& OutOffset)
	{
		if (Count == 0u)
		{
			OutOffset = 0u;
			return true;
		}
		for (std::size_t I = 0; I < FreeList.size(); ++I)
		{
			if (FreeList[I].Count >= Count)
			{
				ReserveReturns(1u);
				++LiveSlices;
				OutOffset = FreeList[I].Offset;
				FreeList[I].Offset += Count;
				FreeList[I].Count  -= Count;
				if (FreeList[I].Count == 0u)
				{
					FreeList.erase(FreeList.begin() + static_cast<std::ptrdiff_t>(I));
				}
				return true;
			}
		}
		return false;
	}

	void Free(std::uint32_t Offset, std::uint32_t Count) noexcept
	{
		if (Count == 0u)
		{
			return;
		}
		--LiveSlices;
		std::size_t Pos = 0;
		while (Pos < FreeList.size() && FreeList[Pos].Offset < Offset)
		{
			++Pos;
		}
		FreeList.insert(FreeList.begin() + static_cast<std::ptrdiff_t>(Pos),
			FMaterialSliceAlloc{ Offset, Count });
		// Merge with next
		if (Pos + 1u < FreeList.size()
			&& (FreeList[Pos].Offset + FreeList[Pos].Count) == FreeList[Pos + 1u].Offset)
		{
			FreeList[Pos].Count += FreeList[Pos + 1u].Count;
			FreeList.erase(FreeList.begin() + static_cast<std::ptrdiff_t>(Pos + 1u));
		}
		// Merge with previous
		if (Pos > 0u
			&& (FreeList[Pos - 1u].Offset + FreeList[Pos - 1u].Count) == FreeList[Pos].Offset)
		{
			FreeList[Pos - 1u].Count += FreeList[Pos].Count;
			FreeList.erase(FreeList.begin() + static_cast<std::ptrdiff_t>(Pos));
		}
	}

	[[nodiscard]] std::uint32_t GetCapacity() const noexcept { return Capacity; }

private:
	// Returning even a non-adjacent slice must not allocate during rollback.
	void ReserveReturns(std::size_t Extra)
	{
		const auto Needed = FreeList.size() + LiveSlices + Extra;
		if (FreeList.capacity() < Needed)
			FreeList.reserve(std::max(Needed, FreeList.capacity() * 2u));
	}

	std::size_t                      LiveSlices = 0;
	std::uint32_t                    Capacity = 0;
	std::vector<FMaterialSliceAlloc> FreeList;
};

class FMaterialParamBuffer
{
public:
	static constexpr std::size_t KMaxRingSlots = 16;

	FMaterialParamBuffer() = default;
	~FMaterialParamBuffer() = default;
	FMaterialParamBuffer(const FMaterialParamBuffer&)            = delete;
	FMaterialParamBuffer& operator=(const FMaterialParamBuffer&) = delete;

	[[nodiscard]] bool Initialize(IRHI* Rhi, std::size_t FramesInFlight,
		std::uint32_t InitialMaxInstances, std::uint32_t InitialMaxParamVec4,
		std::uint32_t InitialMaxTextureRefs, bool bCreateDefaultTextures);

	void Shutdown(IRHI* Rhi);

	[[nodiscard]] std::uint32_t AllocateInstance(IRHI* Rhi, FRHIDeferredDestroyQueue* DeferredQueue);
	void                        ReleaseInstance(std::uint32_t InstanceIndex);

	[[nodiscard]] std::uint32_t AllocateParamSlice(std::uint32_t Vec4Count, IRHI* Rhi,
		FRHIDeferredDestroyQueue* DeferredQueue);
	void                        ReleaseParamSlice(std::uint32_t Offset, std::uint32_t Vec4Count);

	[[nodiscard]] std::uint32_t AllocateTextureSlice(std::uint32_t RefCount, IRHI* Rhi,
		FRHIDeferredDestroyQueue* DeferredQueue);
	void                        ReleaseTextureSlice(std::uint32_t Offset, std::uint32_t RefCount);

	void WriteHeader(std::uint32_t InstanceIndex, const FMaterialGpuHeader& Header);
	void WriteParams(std::uint32_t ParamVec4Offset, std::span<const FVec4> Values);
	void WriteComponents(std::uint32_t ParamVec4Offset, std::uint32_t Component, std::span<const float> Values);
	void WriteBool(std::uint32_t InstanceIndex, std::uint32_t Bit, bool Value);
	void WriteTextureRef(std::uint32_t TextureRefIndex, FMaterialTextureRef Reference);
	void WriteCustomData(std::uint32_t InstanceIndex, std::span<const FVec4> Values);

	[[nodiscard]] bool HasSlot(std::size_t Slot) const noexcept { return Slot < PerSlotDirty.size(); }
	[[nodiscard]] bool IsDirty(std::size_t Slot) const noexcept { return HasSlot(Slot) && PerSlotDirty[Slot].End != 0; }
	[[nodiscard]] bool FlushDirty(IRHI& Rhi, std::size_t Slot);

	[[nodiscard]] FRHIBufferDesc GetBufferDesc() const noexcept
	{
		return { BufferBytes, ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst | ERHIBufferUsage::TransferSrc,
			ERHIMemoryUsage::CpuToGpu, "MaterialParamSSBO" };
	}
	[[nodiscard]] FRHIBufferHandle         GetBuffer(std::size_t Slot) const noexcept;
	[[nodiscard]] FMaterialGlobalConstants MakeGlobalConstants() const noexcept;
	[[nodiscard]] FRHITextureHandle        GetDefaultTexture(std::uint32_t Index) const noexcept;
	[[nodiscard]] std::uint32_t            GetDefaultBindlessSlot(std::uint32_t Index) const noexcept;

	[[nodiscard]] std::uint32_t GetInstanceCapacity() const noexcept { return MaxInstancesValue; }
	[[nodiscard]] std::uint32_t GetParamVec4Capacity() const noexcept { return MaxParamVec4Value; }
	[[nodiscard]] std::uint32_t GetTextureRefCapacity() const noexcept { return MaxTextureRefsValue; }
	[[nodiscard]] std::uint32_t GetLiveInstanceCount() const noexcept { return LiveInstances; }
	[[nodiscard]] std::uint32_t GetResizeCount() const noexcept { return ResizeCount; }

private:
	void ComputeRegionLayout(std::uint32_t Instances, std::uint32_t ParamVec4s,
		std::uint32_t TextureRefs, std::uint64_t& OutHeaderOff, std::uint64_t& OutParamOff,
		std::uint64_t& OutTextureOff, std::uint64_t& OutCustomOff, std::uint64_t& OutTotalBytes) const noexcept;

	bool RebuildAndGrow(std::uint32_t NewInstances, std::uint32_t NewParamVec4s,
		std::uint32_t NewTextureRefs, IRHI* Rhi, FRHIDeferredDestroyQueue* DeferredQueue);

	void MarkDirtyAllSlots(std::uint64_t OffsetBytes, std::uint64_t SizeBytes);

	// A bit per 64-byte block, one word per 4 KiB. Even an unconsumed slot
	// stays bounded under arbitrary edits, and marking requires no allocation.
	static constexpr std::size_t BlockBytes = 64;
	struct FDirtyBlocks
	{
		explicit FDirtyBlocks(std::size_t Bytes)
			: Words((Bytes - 1) / (BlockBytes * 64) + 1, UINT64_MAX), End(Words.size()) {}
		std::vector<std::uint64_t> Words;
		std::size_t First = 0;
		std::size_t End;
	};

	std::vector<FRHIBufferHandle>                 Buffers;
	std::vector<std::byte>                        Shadow;
	std::vector<FDirtyBlocks>                     PerSlotDirty;
	std::vector<FRHIHostBufferWrite>              Writes; // Scratch for one synchronous batch.

	FRHITextureHandle DefaultTextures[4]      = {};
	std::uint32_t     DefaultBindlessSlots[4] = {
		KInvalidBindlessIndex, KInvalidBindlessIndex, KInvalidBindlessIndex, KInvalidBindlessIndex };

	std::vector<std::uint32_t> FreeInstances;
	std::uint32_t              NextInstance  = 0;
	std::uint32_t              LiveInstances = 0;

	FLinearSliceAllocator ParamAllocator;
	FLinearSliceAllocator TextureAllocator;

	std::uint32_t MaxInstancesValue   = 0;
	std::uint32_t MaxParamVec4Value   = 0;
	std::uint32_t MaxTextureRefsValue = 0;
	std::size_t   SlotCount           = 0;
	std::uint32_t ResizeCount         = 0;

	std::uint64_t HeaderOffset  = 0;
	std::uint64_t ParamOffset   = 0;
	std::uint64_t TextureOffset = 0;
	std::uint64_t CustomOffset  = 0;
	std::uint64_t BufferBytes   = 0;
};

} // namespace Maho::MaterialDetail
