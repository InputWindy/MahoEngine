// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Implementation of dynamic-capacity unified `MaterialParamSSBO` with per-slot dirty ranges.

#include "MaterialParamBuffer.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <limits>
#include <vector>

namespace Maho::MaterialDetail
{

namespace
{

[[nodiscard]] constexpr std::uint64_t AlignUp16(std::uint64_t V) noexcept
{
	return (V + 15ull) & ~15ull;
}

} // namespace

void FMaterialParamBuffer::ComputeRegionLayout(std::uint32_t Instances, std::uint32_t ParamVec4s,
	std::uint32_t TextureRefs, std::uint64_t& OutHeaderOff, std::uint64_t& OutParamOff,
	std::uint64_t& OutTextureOff, std::uint64_t& OutCustomOff, std::uint64_t& OutTotalBytes) const noexcept
{
	OutHeaderOff  = 0;
	OutParamOff   = AlignUp16(OutHeaderOff + static_cast<std::uint64_t>(Instances) * sizeof(FMaterialGpuHeader));
	OutTextureOff = AlignUp16(OutParamOff + static_cast<std::uint64_t>(ParamVec4s) * sizeof(FVec4));
	OutCustomOff  = AlignUp16(OutTextureOff + static_cast<std::uint64_t>(TextureRefs) * sizeof(std::uint32_t));
	OutTotalBytes = AlignUp16(OutCustomOff + static_cast<std::uint64_t>(Instances) * KMaterialCustomDataVec4Count * sizeof(FVec4));
}

bool FMaterialParamBuffer::Initialize(IRHI* Rhi, std::size_t FramesInFlight,
	std::uint32_t InitialMaxInstances, std::uint32_t InitialMaxParamVec4,
	std::uint32_t InitialMaxTextureRefs, bool bCreateDefaultTextures)
{
	Shutdown(Rhi);

	if (FramesInFlight == 0 || FramesInFlight > KMaxRingSlots) return false;
	SlotCount           = FramesInFlight;
	MaxInstancesValue   = std::max<std::uint32_t>(InitialMaxInstances, 16u);
	MaxParamVec4Value   = std::max<std::uint32_t>(InitialMaxParamVec4, 64u);
	MaxTextureRefsValue = std::max<std::uint32_t>(InitialMaxTextureRefs, 64u);
	ResizeCount         = 0;

	ComputeRegionLayout(MaxInstancesValue, MaxParamVec4Value, MaxTextureRefsValue,
		HeaderOffset, ParamOffset, TextureOffset, CustomOffset, BufferBytes);

	if (BufferBytes / 4u > std::numeric_limits<std::uint32_t>::max()
		|| BufferBytes > Shadow.max_size())
	{
		Shutdown(Rhi);
		return false;
	}
	Shadow.assign(static_cast<std::size_t>(BufferBytes), std::byte{ 0 });
	PerSlotDirty.assign(SlotCount, {});
	for (std::size_t S = 0; S < SlotCount; ++S)
	{
		MarkDirtySlot(S, 0, BufferBytes);
	}

	FreeInstances.clear();
	NextInstance  = 0;
	LiveInstances = 0;
	ParamAllocator.Reset(MaxParamVec4Value);
	TextureAllocator.Reset(MaxTextureRefsValue);

	if (Rhi != nullptr && Rhi->IsInitialized())
	{
		Buffers.resize(SlotCount);
		for (std::size_t S = 0; S < SlotCount; ++S)
		{
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = BufferBytes;
			Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst | ERHIBufferUsage::TransferSrc;
			Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "MaterialParamSSBO";
			Buffers[S]     = Rhi->CreateBuffer(Desc);
			if (!Buffers[S].IsValid())
			{
				Shutdown(Rhi);
				return false;
			}
		}

		if (bCreateDefaultTextures)
		{
			static constexpr std::array<std::array<std::uint8_t, 4>, 4> KDefaults = { {
				{ 255u, 255u, 255u, 255u }, // 0: white
				{ 0u,   0u,   0u,   255u }, // 1: black
				{ 128u, 128u, 255u, 255u }, // 2: flat tangent normal (+Z)
				{ 255u, 128u, 0u,   255u }, // 3: ORM (AO=1, Roughness=0.5, Metallic=0)
			} };
			static constexpr const char* KNames[4] = {
				"Material.DefaultWhite",
				"Material.DefaultBlack",
				"Material.DefaultNormal",
				"Material.DefaultOrm",
			};

			const bool bBindless = Rhi->GetCapabilities().bBindless;
			for (std::uint32_t I = 0; I < 4u; ++I)
			{
				FRHITextureDesc TexDesc{};
				TexDesc.Width     = 1;
				TexDesc.Height    = 1;
				TexDesc.MipLevels = 1;
				TexDesc.Format    = ERHIFormat::R8G8B8A8_UNorm;
				TexDesc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
				TexDesc.DebugName = KNames[I];

				DefaultTextures[I] = Rhi->CreateTexture(TexDesc);
				if (!DefaultTextures[I].IsValid())
				{
					Shutdown(Rhi);
					return false;
				}
				const auto PixelSpan = std::as_bytes(std::span<const std::uint8_t, 4>(KDefaults[I]));
				if (!Rhi->UploadTextureBlocking(DefaultTextures[I], PixelSpan))
				{
					Shutdown(Rhi);
					return false;
				}
				if (bBindless)
				{
					DefaultBindlessSlots[I] = Rhi->RegisterBindlessTexture(
						DefaultTextures[I], ERHISamplerType::LinearRepeat);
					if (DefaultBindlessSlots[I] == KInvalidBindlessIndex)
					{
						Shutdown(Rhi);
						return false;
					}
				}
			}
		}
	}

	return true;
}

void FMaterialParamBuffer::Shutdown(IRHI* Rhi)
{
	if (Rhi != nullptr && Rhi->IsInitialized())
	{
		for (std::uint32_t I = 0; I < 4u; ++I)
		{
			if (DefaultBindlessSlots[I] != KInvalidBindlessIndex)
			{
				Rhi->UnregisterBindlessTexture(DefaultBindlessSlots[I]);
				DefaultBindlessSlots[I] = KInvalidBindlessIndex;
			}
			if (DefaultTextures[I].IsValid())
			{
				Rhi->DestroyTexture(DefaultTextures[I]);
				DefaultTextures[I] = {};
			}
		}
		for (FRHIBufferHandle& Buf : Buffers)
		{
			if (Buf.IsValid())
			{
				Rhi->DestroyBuffer(Buf);
				Buf = {};
			}
		}
	}
	else
	{
		for (std::uint32_t I = 0; I < 4u; ++I)
		{
			DefaultBindlessSlots[I] = KInvalidBindlessIndex;
			DefaultTextures[I]      = {};
		}
	}

	Buffers.clear();
	Shadow.clear();
	PerSlotDirty.clear();
	FreeInstances.clear();
	NextInstance        = 0;
	LiveInstances       = 0;
	MaxInstancesValue   = 0;
	MaxParamVec4Value   = 0;
	MaxTextureRefsValue = 0;
	SlotCount           = 0;
	HeaderOffset        = 0;
	ParamOffset         = 0;
	TextureOffset       = 0;
	CustomOffset        = 0;
	BufferBytes         = 0;
	ParamAllocator.Reset(0);
	TextureAllocator.Reset(0);
}

bool FMaterialParamBuffer::RebuildAndGrow(std::uint32_t NewInstances, std::uint32_t NewParamVec4s,
	std::uint32_t NewTextureRefs, IRHI* Rhi, FRHIDeferredDestroyQueue* DeferredQueue)
{
	std::uint64_t NewHeaderOff  = 0;
	std::uint64_t NewParamOff   = 0;
	std::uint64_t NewTextureOff = 0;
	std::uint64_t NewCustomOff  = 0;
	std::uint64_t NewTotalBytes = 0;
	ComputeRegionLayout(NewInstances, NewParamVec4s, NewTextureRefs,
		NewHeaderOff, NewParamOff, NewTextureOff, NewCustomOff, NewTotalBytes);

	if (NewInstances < MaxInstancesValue || NewParamVec4s < MaxParamVec4Value
		|| NewTextureRefs < MaxTextureRefsValue || NewTotalBytes > Shadow.max_size()
		|| NewTotalBytes / 4u > std::numeric_limits<std::uint32_t>::max()
		|| (!Buffers.empty() && (Rhi == nullptr || !Rhi->IsInitialized()))) return false;

	std::vector<std::byte> NewShadow(static_cast<std::size_t>(NewTotalBytes), std::byte{ 0 });
	if (!Shadow.empty())
	{
		const std::size_t OldHeaderBytes  = static_cast<std::size_t>(MaxInstancesValue) * sizeof(FMaterialGpuHeader);
		const std::size_t OldParamBytes   = static_cast<std::size_t>(MaxParamVec4Value) * sizeof(FVec4);
		const std::size_t OldTextureBytes = static_cast<std::size_t>(MaxTextureRefsValue) * sizeof(std::uint32_t);
		const std::size_t OldCustomBytes  = static_cast<std::size_t>(MaxInstancesValue) * KMaterialCustomDataVec4Count * sizeof(FVec4);

		if (OldHeaderBytes > 0)
			std::memcpy(NewShadow.data() + NewHeaderOff, Shadow.data() + HeaderOffset, OldHeaderBytes);
		if (OldParamBytes > 0)
			std::memcpy(NewShadow.data() + NewParamOff, Shadow.data() + ParamOffset, OldParamBytes);
		if (OldTextureBytes > 0)
			std::memcpy(NewShadow.data() + NewTextureOff, Shadow.data() + TextureOffset, OldTextureBytes);
		if (OldCustomBytes > 0)
			std::memcpy(NewShadow.data() + NewCustomOff, Shadow.data() + CustomOffset, OldCustomBytes);
	}

	if (Rhi != nullptr && Rhi->IsInitialized() && !Buffers.empty())
	{
		std::vector<FRHIBufferHandle> NewBuffers(SlotCount);
		for (std::size_t S = 0; S < SlotCount; ++S)
		{
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = NewTotalBytes;
			Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst | ERHIBufferUsage::TransferSrc;
			Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "MaterialParamSSBO.Resized";
			NewBuffers[S]  = Rhi->CreateBuffer(Desc);
			if (!NewBuffers[S].IsValid())
			{
				for (std::size_t J = 0; J < S; ++J)
				{
					Rhi->DestroyBuffer(NewBuffers[J]);
				}
				return false;
			}
		}

		// Retire old buffers safely through epoch-gated deferred destroy queue.
		const std::uint64_t Epoch = Rhi->GetCurrentFrameEpoch();
		for (FRHIBufferHandle OldBuf : Buffers)
		{
			if (!OldBuf.IsValid())
			{
				continue;
			}
			if (DeferredQueue != nullptr)
			{
				DeferredQueue->EnqueueBuffer(OldBuf, Epoch, *Rhi);
			}
			else
			{
				Rhi->DestroyBuffer(OldBuf);
			}
		}
		Buffers = std::move(NewBuffers);
	}

	Shadow              = std::move(NewShadow);
	MaxInstancesValue   = NewInstances;
	MaxParamVec4Value   = NewParamVec4s;
	MaxTextureRefsValue = NewTextureRefs;
	HeaderOffset        = NewHeaderOff;
	ParamOffset         = NewParamOff;
	TextureOffset       = NewTextureOff;
	CustomOffset        = NewCustomOff;
	BufferBytes         = NewTotalBytes;
	ParamAllocator.Grow(NewParamVec4s);
	TextureAllocator.Grow(NewTextureRefs);
	++ResizeCount;

	for (std::size_t S = 0; S < PerSlotDirty.size(); ++S)
	{
		PerSlotDirty[S].clear();
		MarkDirtySlot(S, 0, BufferBytes);
	}
	return true;
}

std::uint32_t FMaterialParamBuffer::AllocateInstance(IRHI* Rhi, FRHIDeferredDestroyQueue* DeferredQueue)
{
	if (!FreeInstances.empty())
	{
		const std::uint32_t Index = FreeInstances.back();
		FreeInstances.pop_back();
		++LiveInstances;
		return Index;
	}
	if (NextInstance >= MaxInstancesValue)
	{
		const std::uint32_t NewCap = std::max<std::uint32_t>(MaxInstancesValue * 2u, NextInstance + 16u);
		if (!RebuildAndGrow(NewCap, MaxParamVec4Value, MaxTextureRefsValue, Rhi, DeferredQueue))
		{
			return KMaterialInvalidSlot;
		}
	}
	const std::uint32_t Index = NextInstance++;
	++LiveInstances;
	return Index;
}

void FMaterialParamBuffer::ReleaseInstance(std::uint32_t InstanceIndex)
{
	if (InstanceIndex >= MaxInstancesValue)
	{
		return;
	}
	const FMaterialGpuHeader ZeroHeader{};
	WriteHeader(InstanceIndex, ZeroHeader);
	FreeInstances.push_back(InstanceIndex);
	if (LiveInstances > 0u)
	{
		--LiveInstances;
	}
}

std::uint32_t FMaterialParamBuffer::AllocateParamSlice(std::uint32_t Vec4Count, IRHI* Rhi,
	FRHIDeferredDestroyQueue* DeferredQueue)
{
	std::uint32_t Offset = 0;
	if (ParamAllocator.Allocate(Vec4Count, Offset))
	{
		return Offset;
	}
	const std::uint32_t NewCap = std::max<std::uint32_t>(MaxParamVec4Value * 2u,
		MaxParamVec4Value + Vec4Count + 64u);
	if (!RebuildAndGrow(MaxInstancesValue, NewCap, MaxTextureRefsValue, Rhi, DeferredQueue))
	{
		return KMaterialInvalidSlot;
	}
	return ParamAllocator.Allocate(Vec4Count, Offset) ? Offset : KMaterialInvalidSlot;
}

void FMaterialParamBuffer::ReleaseParamSlice(std::uint32_t Offset, std::uint32_t Vec4Count)
{
	ParamAllocator.Free(Offset, Vec4Count);
}

std::uint32_t FMaterialParamBuffer::AllocateTextureSlice(std::uint32_t RefCount, IRHI* Rhi,
	FRHIDeferredDestroyQueue* DeferredQueue)
{
	std::uint32_t Offset = 0;
	if (TextureAllocator.Allocate(RefCount, Offset))
	{
		return Offset;
	}
	const std::uint32_t NewCap = std::max<std::uint32_t>(MaxTextureRefsValue * 2u,
		MaxTextureRefsValue + RefCount + 64u);
	if (!RebuildAndGrow(MaxInstancesValue, MaxParamVec4Value, NewCap, Rhi, DeferredQueue))
	{
		return KMaterialInvalidSlot;
	}
	return TextureAllocator.Allocate(RefCount, Offset) ? Offset : KMaterialInvalidSlot;
}

void FMaterialParamBuffer::ReleaseTextureSlice(std::uint32_t Offset, std::uint32_t RefCount)
{
	TextureAllocator.Free(Offset, RefCount);
}

void FMaterialParamBuffer::WriteHeader(std::uint32_t InstanceIndex, const FMaterialGpuHeader& Header)
{
	if (InstanceIndex >= MaxInstancesValue)
	{
		return;
	}
	const std::uint64_t Offset = HeaderOffset + static_cast<std::uint64_t>(InstanceIndex) * sizeof(FMaterialGpuHeader);
	std::memcpy(Shadow.data() + Offset, &Header, sizeof(Header));
	MarkDirtyAllSlots(Offset, sizeof(Header));
}

void FMaterialParamBuffer::WriteParams(std::uint32_t ParamVec4Offset, std::span<const FVec4> Values)
{
	if (Values.empty() || ParamVec4Offset + Values.size() > MaxParamVec4Value)
	{
		return;
	}
	const std::uint64_t Offset = ParamOffset + static_cast<std::uint64_t>(ParamVec4Offset) * sizeof(FVec4);
	const std::uint64_t Bytes  = static_cast<std::uint64_t>(Values.size()) * sizeof(FVec4);
	std::memcpy(Shadow.data() + Offset, Values.data(), static_cast<std::size_t>(Bytes));
	MarkDirtyAllSlots(Offset, Bytes);
}

void FMaterialParamBuffer::WriteTextureRef(std::uint32_t TextureRefIndex, FMaterialTextureRef Reference)
{
	if (TextureRefIndex >= MaxTextureRefsValue)
	{
		return;
	}
	const std::uint64_t Offset = TextureOffset + static_cast<std::uint64_t>(TextureRefIndex) * sizeof(std::uint32_t);
	std::memcpy(Shadow.data() + Offset, &Reference.Packed, sizeof(Reference.Packed));
	MarkDirtyAllSlots(Offset, sizeof(Reference.Packed));
}

void FMaterialParamBuffer::WriteCustomData(std::uint32_t InstanceIndex, std::span<const FVec4> Values)
{
	if (InstanceIndex >= MaxInstancesValue || Values.empty())
	{
		return;
	}
	const std::size_t   Count  = std::min<std::size_t>(Values.size(), KMaterialCustomDataVec4Count);
	const std::uint64_t Offset = CustomOffset
		+ static_cast<std::uint64_t>(InstanceIndex) * KMaterialCustomDataVec4Count * sizeof(FVec4);
	const std::uint64_t Bytes  = static_cast<std::uint64_t>(Count) * sizeof(FVec4);
	std::memcpy(Shadow.data() + Offset, Values.data(), static_cast<std::size_t>(Bytes));
	MarkDirtyAllSlots(Offset, Bytes);
}

void FMaterialParamBuffer::MarkDirtyAllSlots(std::uint64_t OffsetBytes, std::uint64_t SizeBytes)
{
	for (std::size_t S = 0; S < PerSlotDirty.size(); ++S)
	{
		MarkDirtySlot(S, OffsetBytes, SizeBytes);
	}
}

void FMaterialParamBuffer::MarkDirtySlot(std::size_t Slot, std::uint64_t OffsetBytes, std::uint64_t SizeBytes)
{
	if (SizeBytes == 0 || Slot >= PerSlotDirty.size())
	{
		return;
	}
	auto& Ranges = PerSlotDirty[Slot];
	const std::uint64_t NewEnd = OffsetBytes + SizeBytes;

	for (FMaterialDirtyRange& Existing : Ranges)
	{
		const std::uint64_t ExistingEnd = Existing.OffsetBytes + Existing.SizeBytes;
		if (OffsetBytes <= ExistingEnd && NewEnd >= Existing.OffsetBytes)
		{
			const std::uint64_t MergedStart = std::min(Existing.OffsetBytes, OffsetBytes);
			const std::uint64_t MergedEnd   = std::max(ExistingEnd, NewEnd);
			Existing.OffsetBytes            = MergedStart;
			Existing.SizeBytes              = MergedEnd - MergedStart;
			return;
		}
	}
	Ranges.push_back(FMaterialDirtyRange{ OffsetBytes, SizeBytes });
}

bool FMaterialParamBuffer::FlushDirty(IRHI& Rhi, std::size_t Slot)
{
	if (Slot >= Buffers.size() || !Buffers[Slot].IsValid() || !HasSlot(Slot)) return false;
	auto& Ranges = PerSlotDirty[Slot];
	if (Ranges.empty()) return true;

	// Sort and coalesce overlapping/adjacent ranges before upload.
	std::sort(Ranges.begin(), Ranges.end(),
		[](const FMaterialDirtyRange& A, const FMaterialDirtyRange& B)
		{
			return A.OffsetBytes < B.OffsetBytes;
		});

	std::uint64_t CurStart = Ranges[0].OffsetBytes;
	std::uint64_t CurEnd   = Ranges[0].OffsetBytes + Ranges[0].SizeBytes;

	const auto Commit = [&](std::uint64_t Start, std::uint64_t End)
	{
		if (End > BufferBytes || End <= Start) return false;
		const std::span<const std::byte> Slice(Shadow.data() + Start, static_cast<std::size_t>(End - Start));
		return Rhi.WriteHostBuffer(Buffers[Slot], Slice, Start);
	};

	for (std::size_t I = 1; I < Ranges.size(); ++I)
	{
		const std::uint64_t NextStart = Ranges[I].OffsetBytes;
		const std::uint64_t NextEnd   = NextStart + Ranges[I].SizeBytes;
		if (NextStart <= CurEnd + 64ull)
		{
			CurEnd = std::max(CurEnd, NextEnd);
		}
		else
		{
			if (!Commit(CurStart, CurEnd)) return false;
			CurStart = NextStart;
			CurEnd   = NextEnd;
		}
	}
	if (!Commit(CurStart, CurEnd)) return false;
	Ranges.clear();
	return true;
}

FRHIBufferHandle FMaterialParamBuffer::GetBuffer(std::size_t Slot) const noexcept
{
	if (Slot >= Buffers.size())
	{
		return {};
	}
	return Buffers[Slot];
}

FMaterialGlobalConstants FMaterialParamBuffer::MakeGlobalConstants() const noexcept
{
	FMaterialGlobalConstants C{};
	C.HeaderOffsetWords     = static_cast<std::uint32_t>(HeaderOffset / 4ull);
	C.ParamDataOffsetWords  = static_cast<std::uint32_t>(ParamOffset / 4ull);
	C.TextureRefOffsetWords = static_cast<std::uint32_t>(TextureOffset / 4ull);
	C.CustomDataOffsetWords = static_cast<std::uint32_t>(CustomOffset / 4ull);
	C.MaxInstances          = MaxInstancesValue;
	C.MaxParamVec4          = MaxParamVec4Value;
	C.MaxTextureRefs        = MaxTextureRefsValue;
	C.LayoutMagic           = KMaterialLayoutMagic;
	return C;
}

FRHITextureHandle FMaterialParamBuffer::GetDefaultTexture(std::uint32_t Index) const noexcept
{
	return (Index < 4u) ? DefaultTextures[Index] : FRHITextureHandle{};
}

std::uint32_t FMaterialParamBuffer::GetDefaultBindlessSlot(std::uint32_t Index) const noexcept
{
	return (Index < 4u) ? DefaultBindlessSlots[Index] : KInvalidBindlessIndex;
}

} // namespace Maho::MaterialDetail
