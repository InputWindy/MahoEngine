// Adapted from Maho2 Render (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Flat RDG implementation: serial setup -> derived image & buffer barriers -> parallel worker
///        command recording. Enforces strict error propagation on stale handles and budget exhaustion.

#include "RDGBuilder.h"

#include <Core/Diagnostics/Fatal.h>
#include <Log/ILog.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace Maho::RDG
{

// ── Per-pass setup view ─────────────────────────────────────────────────────────────────────

bool FRDGBuilder::FPassSetup::AddBarrier(FRDGSlotResource& Resource, ERHITextureState DesiredState,
	bool bIsWrite)
{
	const bool bSameState = Resource.TrackedState == DesiredState;
	// Same-state read-after-read needs no barrier, nor does back-to-back attachment rendering
	// within the same attachment state unless it's a StorageWrite UAV hazard (WAW/RAW/WAR).
	// Two consecutive StorageWrite passes (e.g. compute imageStore -> compute imageLoad/imageStore)
	// MUST emit an explicit barrier so the second pass sees the first pass's writes.
	const bool bNeedsSameStateHazard = (DesiredState == ERHITextureState::StorageWrite)
		&& (bIsWrite || Resource.bLastWasWrite);

	if (bSameState && !bNeedsSameStateHazard)
	{
		Resource.bLastWasWrite = bIsWrite;
		return true;
	}

	if (Barriers.Count >= KMaxRDGBarriersPerPass)
	{
		MAHO_LOG_ERROR("RDG", "pass declared more than {} image barriers", KMaxRDGBarriersPerPass);
		bError            = true;
		State.bBuildError = true;
		return false;
	}

	FRDGImageBarrier& Barrier = Barriers.Items[Barriers.Count++];
	Barrier.Texture           = Resource.RHIHandle;
	Barrier.OldState          = Resource.TrackedState;
	Barrier.NewState          = DesiredState;

	Resource.TrackedState  = DesiredState;
	Resource.bLastWasWrite = bIsWrite;
	return true;
}

bool FRDGBuilder::FPassSetup::ReadTexture(FRDGTextureHandle Handle, ERHITextureState DesiredState)
{
	FRDGSlotResource* Resource = State.Resolve(Handle);
	if (Resource == nullptr)
	{
		MAHO_LOG_ERROR("RDG", "ReadTexture got a stale RDG handle ({}/{})", Handle.Index,
			Handle.Generation);
		bError            = true;
		State.bBuildError = true;
		return false;
	}

	(void)TaskBuilderRef.Read(Resource->LedgerToken);

	if (DesiredState == ERHITextureState::Undefined)
	{
		Resource->bLastWasWrite = false;
		return true;
	}
	return AddBarrier(*Resource, DesiredState, false);
}

bool FRDGBuilder::FPassSetup::WriteTexture(FRDGTextureHandle Handle, ERHITextureState DesiredState)
{
	FRDGSlotResource* Resource = State.Resolve(Handle);
	if (Resource == nullptr)
	{
		MAHO_LOG_ERROR("RDG", "WriteTexture got a stale RDG handle ({}/{})", Handle.Index,
			Handle.Generation);
		bError            = true;
		State.bBuildError = true;
		return false;
	}

	(void)TaskBuilderRef.Write(Resource->LedgerToken);

	const ERHITextureState Resolved = (DesiredState == ERHITextureState::Undefined)
		? (IsDepthTextureFormat(Resource->Desc.Format) ? ERHITextureState::DepthStencilAttachment
													   : ERHITextureState::ColorAttachment)
		: DesiredState;
	return AddBarrier(*Resource, Resolved, true);
}

// ── Buffer declarations ────────────────────────────────────────────────────────────────────

bool FRDGBuilder::FPassSetup::AddBufferBarrier(FRDGSlotBuffer& Resource, ERHIBufferState DesiredState,
	bool bIsWrite)
{
	const bool bSameState = Resource.TrackedState == DesiredState;
	// Same-state read-after-read needs no barrier. Any consecutive write or write-after-read /
	// read-after-write on StorageReadWrite or TransferDst MUST emit a barrier.
	const bool bNeedsSameStateHazard = (DesiredState == ERHIBufferState::StorageReadWrite
		|| DesiredState == ERHIBufferState::TransferDst)
		&& (bIsWrite || Resource.bLastWasWrite);

	if (bSameState && !bNeedsSameStateHazard)
	{
		Resource.bLastWasWrite = bIsWrite;
		return true;
	}

	if (BufferBarriers.Count >= KMaxRDGBufferBarriersPerPass)
	{
		MAHO_LOG_ERROR("RDG", "pass declared more than {} buffer barriers", KMaxRDGBufferBarriersPerPass);
		bError            = true;
		State.bBuildError = true;
		return false;
	}

	FRDGBufferBarrier& Barrier = BufferBarriers.Items[BufferBarriers.Count++];
	Barrier.Buffer             = Resource.RHIHandle;
	Barrier.OldState           = Resource.TrackedState;
	Barrier.NewState           = DesiredState;

	Resource.TrackedState  = DesiredState;
	Resource.bLastWasWrite = bIsWrite;
	return true;
}

bool FRDGBuilder::FPassSetup::ReadBuffer(FRDGBufferHandle Handle, ERHIBufferState DesiredState)
{
	FRDGSlotBuffer* Resource = State.Resolve(Handle);
	if (Resource == nullptr)
	{
		MAHO_LOG_ERROR("RDG", "ReadBuffer got a stale RDG buffer handle ({}/{})", Handle.Index,
			Handle.Generation);
		bError            = true;
		State.bBuildError = true;
		return false;
	}

	(void)TaskBuilderRef.Read(Resource->LedgerToken);

	if (DesiredState == ERHIBufferState::Undefined)
	{
		Resource->bLastWasWrite = false;
		return true;
	}
	return AddBufferBarrier(*Resource, DesiredState, false);
}

bool FRDGBuilder::FPassSetup::WriteBuffer(FRDGBufferHandle Handle, ERHIBufferState DesiredState)
{
	FRDGSlotBuffer* Resource = State.Resolve(Handle);
	if (Resource == nullptr)
	{
		MAHO_LOG_ERROR("RDG", "WriteBuffer got a stale RDG buffer handle ({}/{})", Handle.Index,
			Handle.Generation);
		bError            = true;
		State.bBuildError = true;
		return false;
	}

	(void)TaskBuilderRef.Write(Resource->LedgerToken);

	const ERHIBufferState Resolved = (DesiredState == ERHIBufferState::Undefined)
		? ERHIBufferState::StorageReadWrite
		: DesiredState;
	return AddBufferBarrier(*Resource, Resolved, true);
}

// ── Lifetime ───────────────────────────────────────────────────────────────────────────────

bool FRDGBuilder::Initialize(IRHI& InRHI, const FWorkerPool& InPool, std::size_t FramesInFlight)
{
	Shutdown();

	RHI            = &InRHI;
	Pool           = &InPool;
	FrameSlotCount = (FramesInFlight == 0) ? 1 : FramesInFlight;
	if (FrameSlotCount > KMaxRDGFrameSlots)
	{
		FrameSlotCount = KMaxRDGFrameSlots;
	}
	ActiveSlot = 0;

	TimestampQueryCapacity = RHI->GetMaxTimestampQueriesPerSlot();
	TimestampPassCapacity  = TimestampQueryCapacity / 2u;
	bTimestampsEnabled     = TimestampQueryCapacity >= 2u
		&& RHI->GetTimestampPeriodNs() > 0.0
		&& TimestampPassCapacity > 0;
	if (TimestampPassCapacity > static_cast<std::uint32_t>(KMaxRDGPassesPerFrame))
	{
		TimestampPassCapacity = static_cast<std::uint32_t>(KMaxRDGPassesPerFrame);
	}
	return true;
}

void FRDGBuilder::Shutdown()
{
	for (FRDGSlotState& State : Slots)
	{
		for (std::size_t Index = 0; Index < KMaxRDGTexturesPerSlot; ++Index)
		{
			FRDGSlotResource& Resource = State.Resources[Index];
			const bool bIsTransient    = Index >= KMaxRDGNamedTexturesPerSlot
				&& Index < KMaxRDGExternalTextureBase;
			if (RHI != nullptr && bIsTransient && Resource.RHIHandle.IsValid())
			{
				RHI->DestroyTexture(Resource.RHIHandle);
			}
			Resource = FRDGSlotResource{};
		}
		for (std::size_t Index = 0; Index < KMaxRDGBuffersPerSlot; ++Index)
		{
			FRDGSlotBuffer& Buffer  = State.Buffers[Index];
			const bool bIsTransient = Index < KMaxRDGExternalBufferBase;
			if (RHI != nullptr && bIsTransient && Buffer.RHIHandle.IsValid())
			{
				RHI->DestroyBuffer(Buffer.RHIHandle);
			}
			Buffer = FRDGSlotBuffer{};
		}
		State.NamedTargets.fill(FRDGNamedTarget{});
		State.PassCommandHandles.fill(FRHICommandListHandle{});
		State.PassTaskHandles.fill(FTaskHandle{});
		for (std::string& Name : State.PassNames)
		{
			Name.clear();
		}
		for (std::string& Name : State.LastPassNames)
		{
			Name.clear();
		}
		State.LastPassCount        = 0;
		State.NamedTargetCount     = 0;
		State.ExternalCount        = 0;
		State.TransientBufferCount = 0;
		State.ExternalBufferCount  = 0;
		State.ResourceCount        = 0;
		State.PassCount            = 0;
		State.Extent               = FRHIExtent2D{};
		State.FrameNumber          = 0;
		State.AdmissionHandle      = {};
		State.bActive              = false;
		State.bBuildError          = false;
		State.bRecordFailed.store(false, std::memory_order_relaxed);
		State.PresentSource        = {};
	}

	RHI                    = nullptr;
	Pool                   = nullptr;
	TaskSystem             = nullptr;
	NamedTargetUserData    = nullptr;
	NamedTargetResolver    = nullptr;
	FrameSlotCount         = 0;
	ActiveSlot             = 0;
	TransientCreates       = 0;
	TransientReuses        = 0;
	TransientBufferCreates = 0;
	TransientBufferReuses  = 0;
	TimestampQueryCapacity = 0;
	TimestampPassCapacity  = 0;
	bTimestampsEnabled     = false;
}

// ── Frame opening / closing ───────────────────────────────────────────────────────────────

void FRDGBuilder::BeginFrame(FTaskSystem& System, std::size_t Slot, const FRDGFrameDesc& FrameDesc,
	FTaskHandle AdmissionHandle, std::uint64_t FrameNumber)
{
	TaskSystem          = &System;
	ActiveSlot          = (Slot < FrameSlotCount) ? Slot : 0;
	NamedTargetUserData = FrameDesc.NamedTargetUserData;
	NamedTargetResolver = FrameDesc.ResolveNamedTarget;

	FRDGSlotState& State = Slots[ActiveSlot];

	State.LastPassCount = State.PassCount;
	if (State.LastPassCount > static_cast<std::uint32_t>(KMaxRDGPassesPerFrame))
	{
		State.LastPassCount = static_cast<std::uint32_t>(KMaxRDGPassesPerFrame);
	}
	for (std::uint32_t Index = 0; Index < State.LastPassCount; ++Index)
	{
		State.LastPassNames[Index] = State.PassNames[Index];
	}

	State.Extent          = FrameDesc.SwapchainExtent;
	State.FrameNumber     = FrameNumber;
	State.AdmissionHandle = AdmissionHandle;
	State.PassCount       = 0;
	State.bActive         = true;
	State.bBuildError     = false;
	State.bRecordFailed.store(false, std::memory_order_release);
	State.PresentSource   = FRDGTextureHandle{};
	State.PassCommandHandles.fill(FRHICommandListHandle{});
	State.PassTaskHandles.fill(FTaskHandle{});

	for (FRDGSlotResource& Resource : State.Resources)
	{
		++Resource.Generation;
		if (Resource.Generation == 0)
		{
			Resource.Generation = 1;
		}
		Resource.TrackedState  = ERHITextureState::Undefined;
		Resource.bLastWasWrite = false;
		Resource.bActive       = false;
		Resource.bPersistent   = false;
	}

	for (std::size_t Index = 0; Index < KMaxRDGBuffersPerSlot; ++Index)
	{
		FRDGSlotBuffer& Buffer = State.Buffers[Index];
		++Buffer.Generation;
		if (Buffer.Generation == 0)
		{
			Buffer.Generation = 1;
		}
		Buffer.TrackedState  = ERHIBufferState::Undefined;
		Buffer.bLastWasWrite = false;
		Buffer.bActive       = false;
		Buffer.bExternal     = (Index >= KMaxRDGExternalBufferBase);
		if (Buffer.bExternal)
		{
			Buffer.RHIHandle = {};
		}
	}
	State.TransientBufferCount = 0;
	State.ExternalBufferCount  = 0;

	State.NamedTargetCount = 0;
	for (FRDGNamedTarget& Target : State.NamedTargets)
	{
		Target = FRDGNamedTarget{};
	}

	const std::size_t NamedCount = (FrameDesc.NamedTargets.size() > KMaxRDGNamedTexturesPerSlot)
		? KMaxRDGNamedTexturesPerSlot
		: FrameDesc.NamedTargets.size();
	for (std::size_t Index = 0; Index < NamedCount; ++Index)
	{
		State.NamedTargets[Index].Name           = FrameDesc.NamedTargets[Index].Name;
		State.NamedTargets[Index].Texture        = FrameDesc.NamedTargets[Index].Texture;
		State.NamedTargets[Index].Desc           = FrameDesc.NamedTargets[Index].Desc;
		State.NamedTargets[Index].Desc.DebugName = {};
	}
	State.NamedTargetCount = static_cast<std::uint32_t>(NamedCount);
	State.ExternalCount    = 0;
	State.ResourceCount    = static_cast<std::uint32_t>(NamedCount);
}

void FRDGBuilder::EndFrame()
{
	Slots[ActiveSlot].bActive = false;
}

// ── Named persistent targets ─────────────────────────────────────────────────────────────

FRDGTextureHandle FRDGBuilder::ImportRenderTarget(std::string_view Name)
{
	FRDGSlotState& State = Slots[ActiveSlot];
	if (RHI == nullptr || !State.bActive)
	{
		MAHO_LOG_ERROR("RDG", "ImportRenderTarget('{}') outside an open frame", Name);
		return {};
	}

	std::size_t BoundIndex = KMaxRDGNamedTexturesPerSlot;
	for (std::uint32_t Index = 0; Index < State.NamedTargetCount; ++Index)
	{
		if (State.NamedTargets[Index].Name == Name)
		{
			BoundIndex = Index;
			if (State.Resources[Index].bActive)
			{
				return FRDGTextureHandle{ static_cast<std::uint32_t>(Index),
					State.Resources[Index].Generation };
			}
			break;
		}
	}

	FRDGNamedTarget Resolved{};
	bool            bFound = false;
	if (NamedTargetResolver != nullptr)
	{
		bFound = NamedTargetResolver(NamedTargetUserData, Name, Resolved);
	}
	if (!bFound && BoundIndex < KMaxRDGNamedTexturesPerSlot)
	{
		Resolved = State.NamedTargets[BoundIndex];
		bFound   = Resolved.Texture.IsValid();
	}

	if (!bFound || !Resolved.Texture.IsValid())
	{
		MAHO_LOG_ERROR("RDG", "ImportRenderTarget('{}') failed: no render target of that name", Name);
		return {};
	}

	std::size_t Index = BoundIndex;
	if (Index >= KMaxRDGNamedTexturesPerSlot)
	{
		if (State.NamedTargetCount >= KMaxRDGNamedTexturesPerSlot)
		{
			MAHO_LOG_ERROR("RDG", "named target budget exhausted ({}) — '{}' dropped",
				KMaxRDGNamedTexturesPerSlot, Name);
			State.bBuildError = true;
			return {};
		}
		Index                                    = State.NamedTargetCount++;
		State.NamedTargets[Index]                = Resolved;
		State.NamedTargets[Index].Desc.DebugName = {};
		State.ResourceCount                      = static_cast<std::uint32_t>(State.NamedTargetCount);
	}
	else
	{
		State.NamedTargets[Index]                = Resolved;
		State.NamedTargets[Index].Desc.DebugName = {};
	}

	FRDGSlotResource& Resource = State.Resources[Index];
	Resource.RHIHandle         = Resolved.Texture;
	Resource.Desc              = Resolved.Desc;
	Resource.Desc.DebugName    = {};
	Resource.bPersistent       = true;
	Resource.bActive           = true;
	Resource.TrackedState      = ERHITextureState::Undefined;
	Resource.bLastWasWrite     = false;
	return FRDGTextureHandle{ static_cast<std::uint32_t>(Index), Resource.Generation };
}

FRDGTextureHandle FRDGBuilder::ImportExternalTexture(std::string_view Name,
	FRHITextureHandle Texture, const FRHITextureDesc& Desc, ERHITextureState InitialState)
{
	(void)Name;

	FRDGSlotState& State = Slots[ActiveSlot];
	if (RHI == nullptr || !State.bActive)
	{
		MAHO_LOG_ERROR("RDG", "ImportExternalTexture('{}') outside an open frame", Name);
		return {};
	}
	if (!Texture.IsValid())
	{
		MAHO_LOG_ERROR("RDG", "ImportExternalTexture('{}') got an invalid texture handle", Name);
		return {};
	}

	for (std::size_t Index = KMaxRDGExternalTextureBase; Index < KMaxRDGTexturesPerSlot; ++Index)
	{
		FRDGSlotResource& Resource = State.Resources[Index];
		if (Resource.bActive && Resource.RHIHandle == Texture)
		{
			return FRDGTextureHandle{ static_cast<std::uint32_t>(Index), Resource.Generation };
		}
	}

	for (std::size_t Index = KMaxRDGExternalTextureBase; Index < KMaxRDGTexturesPerSlot; ++Index)
	{
		FRDGSlotResource& Resource = State.Resources[Index];
		if (Resource.bActive)
		{
			continue;
		}

		Resource.RHIHandle      = Texture;
		Resource.Desc           = Desc;
		Resource.Desc.DebugName = {};
		Resource.TrackedState   = InitialState;
		Resource.bLastWasWrite  = (InitialState == ERHITextureState::StorageWrite);
		Resource.bPersistent    = true;
		Resource.bActive        = true;
		++Resource.Generation;
		if (Resource.Generation == 0)
		{
			Resource.Generation = 1;
		}
		++State.ExternalCount;
		return FRDGTextureHandle{ static_cast<std::uint32_t>(Index), Resource.Generation };
	}

	MAHO_LOG_ERROR("RDG", "external texture budget exhausted ({} per slot) — '{}' dropped",
		KMaxRDGExternalTexturesPerSlot, Name);
	State.bBuildError = true;
	return {};
}

FRHIExtent2D FRDGBuilder::GetTextureExtent(FRDGTextureHandle Handle) const noexcept
{
	const FRDGSlotResource* Resource = Active().Resolve(Handle);
	return (Resource != nullptr) ? FRHIExtent2D{ Resource->Desc.Width, Resource->Desc.Height } : FRHIExtent2D{};
}

ERHIFormat FRDGBuilder::GetTextureFormat(FRDGTextureHandle Handle) const noexcept
{
	const FRDGSlotResource* Resource = Active().Resolve(Handle);
	return (Resource != nullptr) ? Resource->Desc.Format : ERHIFormat::Unknown;
}

// ── Externally owned buffers ──────────────────────────────────────────────────────────────

FRDGBufferHandle FRDGBuilder::ImportExternalBuffer(std::string_view Name,
	FRHIBufferHandle Buffer, const FRHIBufferDesc& Desc, ERHIBufferState InitialState)
{
	(void)Name;

	FRDGSlotState& State = Slots[ActiveSlot];
	if (RHI == nullptr || !State.bActive)
	{
		MAHO_LOG_ERROR("RDG", "ImportExternalBuffer('{}') outside an open frame", Name);
		return {};
	}
	if (!Buffer.IsValid())
	{
		MAHO_LOG_ERROR("RDG", "ImportExternalBuffer('{}') got an invalid buffer handle", Name);
		return {};
	}

	for (std::size_t Index = KMaxRDGExternalBufferBase; Index < KMaxRDGBuffersPerSlot; ++Index)
	{
		FRDGSlotBuffer& Entry = State.Buffers[Index];
		if (Entry.bActive && Entry.RHIHandle == Buffer)
		{
			return FRDGBufferHandle{ static_cast<std::uint32_t>(Index), Entry.Generation };
		}
	}

	for (std::size_t Index = KMaxRDGExternalBufferBase; Index < KMaxRDGBuffersPerSlot; ++Index)
	{
		FRDGSlotBuffer& Entry = State.Buffers[Index];
		if (Entry.bActive)
		{
			continue;
		}

		Entry.RHIHandle      = Buffer;
		Entry.Desc           = Desc;
		Entry.Desc.DebugName = {};
		Entry.TrackedState   = InitialState;
		Entry.bLastWasWrite  = (InitialState == ERHIBufferState::StorageReadWrite
			|| InitialState == ERHIBufferState::TransferDst);
		Entry.bExternal      = true;
		Entry.bActive        = true;
		++Entry.Generation;
		if (Entry.Generation == 0)
		{
			Entry.Generation = 1;
		}
		++State.ExternalBufferCount;
		return FRDGBufferHandle{ static_cast<std::uint32_t>(Index), Entry.Generation };
	}

	MAHO_LOG_ERROR("RDG", "external buffer budget exhausted ({} per slot) — '{}' dropped",
		KMaxRDGExternalBuffersPerSlot, Name);
	State.bBuildError = true;
	return {};
}

std::uint64_t FRDGBuilder::GetBufferSize(FRDGBufferHandle Handle) const noexcept
{
	const FRDGSlotBuffer* Buffer = Active().Resolve(Handle);
	return (Buffer != nullptr) ? Buffer->Desc.SizeBytes : 0;
}

// ── Transient pool ────────────────────────────────────────────────────────────────────────

bool FRDGBuilder::SameTextureDesc(const FRHITextureDesc& Lhs, const FRHITextureDesc& Rhs) noexcept
{
	return Lhs.Width == Rhs.Width && Lhs.Height == Rhs.Height && Lhs.Depth == Rhs.Depth
		&& Lhs.MipLevels == Rhs.MipLevels && Lhs.Format == Rhs.Format && Lhs.Usage == Rhs.Usage
		&& Lhs.Dimension == Rhs.Dimension;
}

bool FRDGBuilder::SameBufferDesc(const FRHIBufferDesc& Lhs, const FRHIBufferDesc& Rhs) noexcept
{
	return Lhs.SizeBytes == Rhs.SizeBytes && Lhs.Usage == Rhs.Usage && Lhs.Memory == Rhs.Memory;
}

FRDGTextureHandle FRDGBuilder::CreateTransientTexture(const FRHITextureDesc& Desc)
{
	FRDGSlotState& State = Slots[ActiveSlot];
	if (RHI == nullptr || !State.bActive)
	{
		MAHO_LOG_ERROR("RDG", "CreateTransientTexture outside an open frame");
		return {};
	}

	FRHITextureDesc CleanDesc = Desc;
	CleanDesc.DebugName       = {};

	for (std::size_t Index = KMaxRDGNamedTexturesPerSlot; Index < KMaxRDGExternalTextureBase; ++Index)
	{
		FRDGSlotResource& Resource = State.Resources[Index];
		if (Resource.bActive || !Resource.RHIHandle.IsValid())
		{
			continue;
		}
		if (!SameTextureDesc(Resource.Desc, CleanDesc))
		{
			continue;
		}
		Resource.bActive       = true;
		Resource.TrackedState  = ERHITextureState::Undefined;
		Resource.bLastWasWrite = false;
		++TransientReuses;
		return FRDGTextureHandle{ static_cast<std::uint32_t>(Index), Resource.Generation };
	}

	for (std::size_t Index = KMaxRDGNamedTexturesPerSlot; Index < KMaxRDGExternalTextureBase; ++Index)
	{
		FRDGSlotResource& Resource = State.Resources[Index];
		if (Resource.bActive || Resource.bPersistent)
		{
			continue;
		}
		if (Resource.RHIHandle.IsValid())
		{
			RHI->DestroyTexture(Resource.RHIHandle);
			Resource.RHIHandle = {};
		}

		Resource.RHIHandle     = RHI->CreateTexture(CleanDesc);
		Resource.Desc          = CleanDesc;
		Resource.TrackedState  = ERHITextureState::Undefined;
		Resource.bLastWasWrite = false;
		Resource.bActive       = Resource.RHIHandle.IsValid();
		++Resource.Generation;
		if (Resource.Generation == 0)
		{
			Resource.Generation = 1;
		}
		if (!Resource.bActive)
		{
			State.bBuildError = true;
			return {};
		}
		++TransientCreates;
		return FRDGTextureHandle{ static_cast<std::uint32_t>(Index), Resource.Generation };
	}

	MAHO_LOG_ERROR("RDG", "transient texture budget exhausted ({} per slot)",
		KMaxRDGTransientTexturesPerSlot);
	State.bBuildError = true;
	return {};
}

FRDGBufferHandle FRDGBuilder::CreateTransientBuffer(const FRHIBufferDesc& Desc)
{
	FRDGSlotState& State = Slots[ActiveSlot];
	if (RHI == nullptr || !State.bActive)
	{
		MAHO_LOG_ERROR("RDG", "CreateTransientBuffer outside an open frame");
		return {};
	}
	if (Desc.SizeBytes == 0)
	{
		MAHO_LOG_ERROR("RDG", "CreateTransientBuffer rejected a zero-sized descriptor");
		return {};
	}

	FRHIBufferDesc CleanDesc = Desc;
	CleanDesc.DebugName      = {};

	for (std::size_t Index = 0; Index < KMaxRDGExternalBufferBase; ++Index)
	{
		FRDGSlotBuffer& Buffer = State.Buffers[Index];
		if (Buffer.bActive || Buffer.bExternal || !Buffer.RHIHandle.IsValid())
		{
			continue;
		}
		if (!SameBufferDesc(Buffer.Desc, CleanDesc))
		{
			continue;
		}
		Buffer.bActive       = true;
		Buffer.TrackedState  = ERHIBufferState::Undefined;
		Buffer.bLastWasWrite = false;
		++State.TransientBufferCount;
		++TransientBufferReuses;
		return FRDGBufferHandle{ static_cast<std::uint32_t>(Index), Buffer.Generation };
	}

	for (std::size_t Index = 0; Index < KMaxRDGExternalBufferBase; ++Index)
	{
		FRDGSlotBuffer& Buffer = State.Buffers[Index];
		if (Buffer.bActive || Buffer.bExternal)
		{
			continue;
		}
		if (Buffer.RHIHandle.IsValid())
		{
			RHI->DestroyBuffer(Buffer.RHIHandle);
			Buffer.RHIHandle = {};
		}

		Buffer.RHIHandle     = RHI->CreateBuffer(CleanDesc);
		Buffer.Desc          = CleanDesc;
		Buffer.TrackedState  = ERHIBufferState::Undefined;
		Buffer.bLastWasWrite = false;
		Buffer.bActive       = Buffer.RHIHandle.IsValid();
		++Buffer.Generation;
		if (Buffer.Generation == 0)
		{
			Buffer.Generation = 1;
		}
		if (!Buffer.bActive)
		{
			State.bBuildError = true;
			return {};
		}
		++State.TransientBufferCount;
		++TransientBufferCreates;
		return FRDGBufferHandle{ static_cast<std::uint32_t>(Index), Buffer.Generation };
	}

	MAHO_LOG_ERROR("RDG", "transient buffer budget exhausted ({} per slot)",
		KMaxRDGTransientBuffersPerSlot);
	State.bBuildError = true;
	return {};
}

// ── Pass submission ───────────────────────────────────────────────────────────────────────

FTaskHandle FRDGBuilder::AddPass(std::string_view Name,
	TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn)
{
	if (TaskSystem == nullptr || RHI == nullptr || Pool == nullptr)
	{
		MAHO_LOG_ERROR("RDG", "AddPass('{}') outside an open frame", Name);
		return KInvalidTaskHandle;
	}

	FRDGSlotState& State = Slots[ActiveSlot];
	if (!State.bActive)
	{
		MAHO_LOG_ERROR("RDG", "AddPass('{}') outside an open frame", Name);
		return KInvalidTaskHandle;
	}
	if (State.PassCount >= KMaxRDGPassesPerFrame)
	{
		MAHO_LOG_ERROR("RDG", "pass budget exhausted ({}) — '{}' dropped", KMaxRDGPassesPerFrame, Name);
		State.bBuildError = true;
		return KInvalidTaskHandle;
	}

	const std::uint32_t    PassIndex = State.PassCount++;
	State.PassNames[PassIndex].assign(Name);
	const std::size_t      Slot      = ActiveSlot;
	const std::uint64_t    Frame     = State.FrameNumber;
	const FRHIExtent2D     Extent    = State.Extent;
	const FTaskHandle      Admission = State.AdmissionHandle;
	FRDGSlotState*         StatePtr  = &State;
	FRHICommandListHandle* OutSlot   = &State.PassCommandHandles[PassIndex];
	IRHI*                  Rhi       = RHI;
	const FWorkerPool*     WorkerPool = Pool;

	const bool          bTimestamped  = bTimestampsEnabled && PassIndex < TimestampPassCapacity;
	const bool          bResetQueries = bTimestamped && PassIndex == 0;
	const std::uint32_t StartQuery    = 2u * PassIndex;
	const std::uint32_t EndQuery      = 2u * PassIndex + 1u;
	const std::uint32_t QueryCapacity = TimestampQueryCapacity;

	bool bSetupHadError = false;
	const FTaskHandle Handle = TaskSystem->AddTask(Name,
		[StatePtr, OutSlot, Slot, Frame, Extent, Admission, Rhi, WorkerPool, bTimestamped,
			bResetQueries, StartQuery, EndQuery, QueryCapacity, &bSetupHadError,
			Setup = std::move(SetupFn)](FTaskBuilder& TaskBuilder) mutable
		{
			FPassSetup PassSetup(*StatePtr, TaskBuilder);
			FRDGExecuteFn Execute = Setup(PassSetup);
			if (PassSetup.HasError())
			{
				bSetupHadError = true;
				return FTaskCallable{ []() {} };
			}
			if (!Execute)
			{
				return FTaskCallable{ []() {} };
			}

			TaskBuilder.DependsOn(Admission);
			auto PublishedHandle = TaskBuilder.Write(*OutSlot);

			const FRDGPassBarrierList       Barriers       = PassSetup.GetBarriers();
			const FRDGPassBufferBarrierList BufferBarriers = PassSetup.GetBufferBarriers();
			return FTaskCallable{
				[StatePtr, PublishedHandle, Slot, Frame, Extent, Rhi, WorkerPool, Barriers,
					BufferBarriers, bTimestamped, bResetQueries, StartQuery, EndQuery, QueryCapacity,
					Execute = std::move(Execute)]() mutable
				{
					IRHICommandList* CommandList =
						Rhi->AcquireCommandList(Slot, WorkerPool->GetCurrentParallelSlot());
					if (CommandList == nullptr)
					{
						MAHO_LOG_ERROR("RDG",
							"AcquireCommandList returned no list (slot={}, worker={})", Slot,
							WorkerPool->GetCurrentParallelSlot());
						StatePtr->bRecordFailed.store(true, std::memory_order_release);
						return;
					}

					CommandList->Begin();

					if (bResetQueries)
					{
						CommandList->ResetTimestampQueries(0, QueryCapacity);
					}
					if (bTimestamped)
					{
						CommandList->WriteTimestamp(StartQuery, false);
					}

					for (std::uint32_t Index = 0; Index < Barriers.Count; ++Index)
					{
						const FRDGImageBarrier& Barrier = Barriers.Items[Index];
						CommandList->TransitionTexture(Barrier.Texture, Barrier.OldState, Barrier.NewState);
					}
					for (std::uint32_t Index = 0; Index < BufferBarriers.Count; ++Index)
					{
						const FRDGBufferBarrier& Barrier = BufferBarriers.Items[Index];
						CommandList->BufferBarrier(Barrier.Buffer, Barrier.OldState, Barrier.NewState);
					}

					FRDGPassContext Context{ *CommandList, Extent, Slot, Frame,
						&FRDGBuilder::ResolveTexture, StatePtr, &FRDGBuilder::ResolveBuffer };
					Execute(Context);

					if (bTimestamped)
					{
						CommandList->WriteTimestamp(EndQuery, true);
					}

					CommandList->End();
					PublishedHandle.Get() = CommandList->GetHandle();
				} };
		});

	State.PassTaskHandles[PassIndex] = Handle;
	if (bSetupHadError)
	{
		State.bBuildError = true;
		return KInvalidTaskHandle;
	}
	return Handle;
}

bool FRDGBuilder::CollectGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings)
{
	OutTimings.clear();
	if (!bTimestampsEnabled || RHI == nullptr || TimestampQueryCapacity == 0)
	{
		return false;
	}

	const FRDGSlotState& State = Active();
	if (State.LastPassCount == 0)
	{
		return false;
	}

	std::vector<std::uint64_t> Ticks(TimestampQueryCapacity, 0);
	const std::uint32_t        ReadCount = RHI->ReadFrameTimestamps(ActiveSlot,
		std::span<std::uint64_t>(Ticks));
	if (ReadCount == 0)
	{
		return false;
	}

	const double PeriodNs = RHI->GetTimestampPeriodNs();
	if (!(PeriodNs > 0.0))
	{
		return false;
	}

	const std::uint32_t TimedPasses = (std::min)(State.LastPassCount, TimestampPassCapacity);
	for (std::uint32_t PassIndex = 0; PassIndex < TimedPasses; ++PassIndex)
	{
		const std::uint32_t StartQuery = 2u * PassIndex;
		const std::uint32_t EndQuery   = 2u * PassIndex + 1u;
		if (EndQuery >= ReadCount)
		{
			break;
		}

		const std::uint64_t StartTicks = Ticks[StartQuery];
		const std::uint64_t EndTicks   = Ticks[EndQuery];
		if (StartTicks == 0 || EndTicks <= StartTicks)
		{
			continue;
		}

		FRDGPassGpuTiming Timing{};
		Timing.PassName   = State.LastPassNames[PassIndex];
		Timing.DurationMs = static_cast<double>(EndTicks - StartTicks) * PeriodNs / 1.0e6;
		OutTimings.push_back(std::move(Timing));
	}

	return !OutTimings.empty();
}

// ── Internal accessors ─────────────────────────────────────────────────────────────────────

std::span<const FRHICommandListHandle> FRDGBuilder::GetPassCommandHandles() const noexcept
{
	const FRDGSlotState& State = Active();
	const std::size_t    Count = (State.PassCount < KMaxRDGPassesPerFrame) ? State.PassCount
																		   : KMaxRDGPassesPerFrame;
	return std::span<const FRHICommandListHandle>(State.PassCommandHandles.data(), Count);
}

std::uint32_t FRDGBuilder::GetPassCount() const noexcept
{
	return Active().PassCount;
}

std::string_view FRDGBuilder::GetPassName(std::uint32_t PassIndex) const noexcept
{
	const FRDGSlotState& State = Active();
	return (PassIndex < State.PassCount) ? std::string_view(State.PassNames[PassIndex]) : std::string_view{};
}

FTaskHandle FRDGBuilder::GetPassTaskHandle(std::uint32_t PassIndex) const noexcept
{
	const FRDGSlotState& State = Active();
	return (PassIndex < State.PassCount) ? State.PassTaskHandles[PassIndex] : KInvalidTaskHandle;
}

std::size_t FRDGBuilder::GetTransientTextureCount() const noexcept
{
	const FRDGSlotState& State       = Active();
	std::size_t          ActiveCount = 0;
	for (std::size_t Index = KMaxRDGNamedTexturesPerSlot; Index < KMaxRDGExternalTextureBase; ++Index)
	{
		if (State.Resources[Index].bActive)
		{
			++ActiveCount;
		}
	}
	return ActiveCount;
}

bool FRDGBuilder::SetPresentSource(FRDGTextureHandle Handle) noexcept
{
	if (!Handle.IsValid())
	{
		Active().PresentSource = {};
		return true;
	}
	if (Active().Resolve(Handle) == nullptr)
	{
		return false;
	}
	Active().PresentSource = Handle;
	return true;
}

FRDGTextureHandle FRDGBuilder::GetPresentSource() const noexcept
{
	return Active().PresentSource;
}

FRHIExtent2D FRDGBuilder::GetSwapchainExtent() const noexcept
{
	return Active().Extent;
}

FRHITextureHandle FRDGBuilder::ResolveActiveTexture(FRDGTextureHandle Handle) const noexcept
{
	const FRDGSlotResource* Resource = Active().Resolve(Handle);
	return (Resource != nullptr) ? Resource->RHIHandle : FRHITextureHandle{};
}

FRHIBufferHandle FRDGBuilder::ResolveActiveBuffer(FRDGBufferHandle Handle) const noexcept
{
	const FRDGSlotBuffer* Buffer = Active().Resolve(Handle);
	return (Buffer != nullptr) ? Buffer->RHIHandle : FRHIBufferHandle{};
}

FRHITextureHandle FRDGBuilder::ResolveTexture(const void* UserData, FRDGTextureHandle Handle) noexcept
{
	const auto* State = static_cast<const FRDGSlotState*>(UserData);
	if (State == nullptr)
	{
		return {};
	}
	const FRDGSlotResource* Resource = State->Resolve(Handle);
	return (Resource != nullptr) ? Resource->RHIHandle : FRHITextureHandle{};
}

FRHIBufferHandle FRDGBuilder::ResolveBuffer(const void* UserData, FRDGBufferHandle Handle) noexcept
{
	const auto* State = static_cast<const FRDGSlotState*>(UserData);
	if (State == nullptr)
	{
		return {};
	}
	const FRDGSlotBuffer* Buffer = State->Resolve(Handle);
	return (Buffer != nullptr) ? Buffer->RHIHandle : FRHIBufferHandle{};
}

FRDGSlotState& FRDGBuilder::Active()
{
	return Slots[ActiveSlot];
}

const FRDGSlotState& FRDGBuilder::Active() const
{
	return Slots[ActiveSlot];
}

} // namespace Maho::RDG
