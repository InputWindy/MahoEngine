// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Implementation of dynamic-capacity unified `MaterialParamSSBO` with per-slot dirty ranges.

#include "MaterialParamBuffer.h"

#include <algorithm>
#include <bit>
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
	PerSlotDirty.assign(SlotCount, FDirtyBlocks(Shadow.size()));

	FreeInstances.clear();
	FreeInstances.reserve(MaxInstancesValue);
	NextInstance  = 0;
	LiveInstances = 0;
	ParamAllocator.Reset(MaxParamVec4Value);
	TextureAllocator.Reset(MaxTextureRefsValue);

	if (Rhi != nullptr && Rhi->IsInitialized())
	{
		Buffers.resize(SlotCount);
		for (std::size_t S = 0; S < SlotCount; ++S)
		{
			Buffers[S] = Rhi->CreateBuffer(GetBufferDesc());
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
	// Prepare every allocating CPU operation before touching the live ring.
	FreeInstances.reserve(NewInstances);
	auto NewParamAllocator = ParamAllocator;
	auto NewTextureAllocator = TextureAllocator;
	NewParamAllocator.Grow(NewParamVec4s);
	NewTextureAllocator.Grow(NewTextureRefs);
	std::vector<FDirtyBlocks> NewDirty(SlotCount, FDirtyBlocks(NewShadow.size()));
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
		std::vector<FRHIBufferHandle> NewBuffers;
		NewBuffers.reserve(SlotCount);
		try
		{
			auto Desc = GetBufferDesc();
			Desc.SizeBytes = NewTotalBytes;
			for (std::size_t S = 0; S < SlotCount; ++S)
			{
				const auto H = Rhi->CreateBuffer(Desc);
				if (!H.IsValid())
				{
					Rhi->DestroyResources({}, NewBuffers);
					return false;
				}
				NewBuffers.push_back(H);
			}
			if (DeferredQueue) DeferredQueue->EnqueueBuffers(Buffers, Rhi->GetCurrentFrameEpoch(), *Rhi);
			else Rhi->DestroyResources({}, Buffers);
		}
		catch (...)
		{
			Rhi->DestroyResources({}, NewBuffers);
			throw;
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
	ParamAllocator = std::move(NewParamAllocator);
	TextureAllocator = std::move(NewTextureAllocator);
	++ResizeCount;

	PerSlotDirty = std::move(NewDirty);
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
	if (std::memcmp(Shadow.data() + Offset, Values.data(), static_cast<std::size_t>(Bytes)) == 0) return;
	std::memcpy(Shadow.data() + Offset, Values.data(), static_cast<std::size_t>(Bytes));
	MarkDirtyAllSlots(Offset, Bytes);
}

void FMaterialParamBuffer::WriteComponents(std::uint32_t ParamVec4Offset, std::uint32_t Component,
	std::span<const float> Values)
{
	static_assert(sizeof(FVec4) == sizeof(float) * 4);
	if (Component >= 4 || ParamVec4Offset >= MaxParamVec4Value || Values.empty()) return;
	const auto FloatIndex = std::uint64_t{4} * ParamVec4Offset + Component;
	if (Values.size() > std::uint64_t{4} * MaxParamVec4Value - FloatIndex) return;
	const auto Offset = ParamOffset + FloatIndex * sizeof(float);
	if (std::memcmp(Shadow.data() + Offset, Values.data(), Values.size_bytes()) == 0) return;
	std::memcpy(Shadow.data() + Offset, Values.data(), Values.size_bytes());
	MarkDirtyAllSlots(Offset, Values.size_bytes());
}

void FMaterialParamBuffer::WriteBool(std::uint32_t InstanceIndex, std::uint32_t Bit, bool Value)
{
	if (InstanceIndex >= MaxInstancesValue || Bit >= KMaterialMaxBoolParams) return;
	const auto Offset = HeaderOffset + static_cast<std::uint64_t>(InstanceIndex) * sizeof(FMaterialGpuHeader)
		+ offsetof(FMaterialGpuHeader, BoolBits);
	std::uint32_t Old;
	std::memcpy(&Old, Shadow.data() + Offset, sizeof(Old));
	const auto Mask = std::uint32_t{1} << Bit;
	const auto Next = Value ? (Old | Mask) : (Old & ~Mask);
	if (Next == Old) return;
	std::memcpy(Shadow.data() + Offset, &Next, sizeof(Next));
	MarkDirtyAllSlots(Offset, sizeof(Next));
}

void FMaterialParamBuffer::WriteTextureRef(std::uint32_t TextureRefIndex, FMaterialTextureRef Reference)
{
	if (TextureRefIndex >= MaxTextureRefsValue)
	{
		return;
	}
	const std::uint64_t Offset = TextureOffset + static_cast<std::uint64_t>(TextureRefIndex) * sizeof(std::uint32_t);
	if (std::memcmp(Shadow.data() + Offset, &Reference.Packed, sizeof(Reference.Packed)) == 0) return;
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
	if (std::memcmp(Shadow.data() + Offset, Values.data(), static_cast<std::size_t>(Bytes)) == 0) return;
	std::memcpy(Shadow.data() + Offset, Values.data(), static_cast<std::size_t>(Bytes));
	MarkDirtyAllSlots(Offset, Bytes);
}

void FMaterialParamBuffer::MarkDirtyAllSlots(std::uint64_t OffsetBytes, std::uint64_t SizeBytes)
{
	if (!SizeBytes) return;
	const auto First = static_cast<std::size_t>(OffsetBytes / BlockBytes);
	const auto Last = static_cast<std::size_t>((OffsetBytes + SizeBytes - 1) / BlockBytes);
	for (auto& Dirty : PerSlotDirty)
	{
		Dirty.First = std::min(Dirty.First, First / 64);
		Dirty.End = std::max(Dirty.End, Last / 64 + 1);
		for (auto Block = First; Block <= Last; ++Block)
			Dirty.Words[Block / 64] |= std::uint64_t{1} << (Block % 64);
	}
}

bool FMaterialParamBuffer::FlushDirty(IRHI& Rhi, std::size_t Slot)
{
	if (Slot >= Buffers.size() || !Buffers[Slot].IsValid() || !HasSlot(Slot)) return false;
	auto& Dirty = PerSlotDirty[Slot];
	if (!Dirty.End) return true;

	// One driver call per slot. Clear borrowed spans on every exit, and
	// replay all dirty blocks if a partial batch or an allocation fails.
	struct FClearWrites
	{
		std::vector<FRHIHostBufferWrite>& Batch;
		~FClearWrites() { Batch.clear(); }
	} Guard{Writes};
	const auto Append = [&](std::uint64_t Start, std::uint64_t End)
	{
		if (End > BufferBytes || End <= Start) return false;
		Writes.push_back({Buffers[Slot], {Shadow.data() + Start, static_cast<std::size_t>(End - Start)}, Start});
		return true;
	};
	std::uint64_t CurStart = 0, CurEnd = 0;
	for (auto I = Dirty.First; I < Dirty.End; ++I)
	{
		auto Bits = Dirty.Words[I];
		while (Bits)
		{
			const auto First = std::countr_zero(Bits);
			const auto End = First + std::countr_one(Bits >> First);
			const auto Base = static_cast<std::uint64_t>(I) * 64;
			const auto StartByte = (Base + First) * BlockBytes;
			if (!CurEnd || StartByte > CurEnd + BlockBytes)
			{
				if (CurEnd && !Append(CurStart, CurEnd)) return false;
				CurStart = StartByte;
			}
			CurEnd = std::min(BufferBytes, (Base + End) * BlockBytes);
			if (End == 64) break;
			Bits &= UINT64_MAX << End;
		}
	}
	if (!Append(CurStart, CurEnd) || !Rhi.WriteHostBuffers(Writes)) return false;
	std::fill(Dirty.Words.begin() + Dirty.First, Dirty.Words.begin() + Dirty.End, std::uint64_t{0});
	Dirty.First = Dirty.Words.size();
	Dirty.End = 0;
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
