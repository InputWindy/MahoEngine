// Adapted from Maho2 Render (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Two-phase compiled RDG implementation:
///   Phase 1 (`AddPass` / `CreateTransient*` / `Import*`): collects arbitrary-size frame DAG with zero
///           static pass/resource ceilings.
///   Phase 2 (`CompileAndDispatch`):
///     1. Dependency extraction + reverse reachability dead-pass culling;
///     2. Lifespan analysis + VMA intra-frame transient memory aliasing (first-fit interval packing);
///     3. Synchronization2 image/buffer barrier derivation + WAW hazard preservation;
///     4. Multi-queue (Graphics / AsyncCompute) batch partitioning with timeline-semaphore waits;
///     5. Parallel worker command recording on `FTaskSystem` + single `SubmitGraphBatches`.

#include "RDGBuilder.h"

#include <Core/Diagnostics/Fatal.h>
#include <Log/ILog.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace Maho::RDG
{

namespace
{

[[nodiscard]] constexpr std::uint64_t AlignUp(std::uint64_t Value, std::uint64_t Alignment) noexcept
{
	if (Alignment <= 1)
	{
		return Value;
	}
	return (Value + Alignment - 1) & ~(Alignment - 1);
}

void AppendUnique(std::vector<std::uint32_t>& Vec, std::uint32_t Value)
{
	if (std::find(Vec.begin(), Vec.end(), Value) == Vec.end())
	{
		Vec.push_back(Value);
	}
}

struct FAliasingSpan
{
	std::uint64_t Begin     = 0;
	std::uint64_t End       = 0;
	std::uint32_t FirstPass = 0;
	std::uint32_t LastPass  = 0;
};

[[nodiscard]] bool RangesOverlap(std::uint32_t A0, std::uint32_t A1, std::uint32_t B0,
	std::uint32_t B1) noexcept
{
	return !(A1 < B0 || B1 < A0);
}

} // namespace

// ── Per-pass setup view (Phase 1 declaration) ──────────────────────────────────────────────

bool FRDGBuilder::FPassSetup::ReadTexture(FRDGTextureHandle Handle, ERHITextureState DesiredState)
{
	const FRDGTextureNode* Node = State.ResolveTextureNode(Handle);
	if (Node == nullptr)
	{
		MAHO_LOG_ERROR("RDG", "ReadTexture got a stale RDG handle ({}/{})", Handle.Index,
			Handle.Generation);
		bError            = true;
		State.bBuildError = true;
		return false;
	}

	Pass.TextureAccesses.push_back(FRDGTextureAccess{ Handle.Index, DesiredState, false });
	return true;
}

bool FRDGBuilder::FPassSetup::WriteTexture(FRDGTextureHandle Handle, ERHITextureState DesiredState)
{
	const FRDGTextureNode* Node = State.ResolveTextureNode(Handle);
	if (Node == nullptr)
	{
		MAHO_LOG_ERROR("RDG", "WriteTexture got a stale RDG handle ({}/{})", Handle.Index,
			Handle.Generation);
		bError            = true;
		State.bBuildError = true;
		return false;
	}

	const ERHITextureState Resolved = (DesiredState == ERHITextureState::Undefined)
		? (IsDepthTextureFormat(Node->Desc.Format) ? ERHITextureState::DepthStencilAttachment
												   : ERHITextureState::ColorAttachment)
		: DesiredState;
	Pass.TextureAccesses.push_back(FRDGTextureAccess{ Handle.Index, Resolved, true });
	return true;
}

bool FRDGBuilder::FPassSetup::ReadBuffer(FRDGBufferHandle Handle, ERHIBufferState DesiredState)
{
	const FRDGBufferNode* Node = State.ResolveBufferNode(Handle);
	if (Node == nullptr)
	{
		MAHO_LOG_ERROR("RDG", "ReadBuffer got a stale RDG buffer handle ({}/{})", Handle.Index,
			Handle.Generation);
		bError            = true;
		State.bBuildError = true;
		return false;
	}

	Pass.BufferAccesses.push_back(FRDGBufferAccess{ Handle.Index, DesiredState, false });
	return true;
}

bool FRDGBuilder::FPassSetup::WriteBuffer(FRDGBufferHandle Handle, ERHIBufferState DesiredState)
{
	const FRDGBufferNode* Node = State.ResolveBufferNode(Handle);
	if (Node == nullptr)
	{
		MAHO_LOG_ERROR("RDG", "WriteBuffer got a stale RDG buffer handle ({}/{})", Handle.Index,
			Handle.Generation);
		bError            = true;
		State.bBuildError = true;
		return false;
	}

	const ERHIBufferState Resolved = (DesiredState == ERHIBufferState::Undefined)
		? ERHIBufferState::StorageReadWrite
		: DesiredState;
	Pass.BufferAccesses.push_back(FRDGBufferAccess{ Handle.Index, Resolved, true });
	return true;
}

void FRDGBuilder::FPassSetup::SetFlags(ERDGPassFlags Flags) noexcept
{
	Pass.Flags = Pass.Flags | Flags;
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
	LastCompileStats = FRDGCompileStats{};
	return true;
}

void FRDGBuilder::ReleaseSlotFrameAliasedResources(FRDGSlotState& State)
{
	if (RHI != nullptr)
	{
		for (FRHITextureHandle Tex : State.FrameAliasedTextures)
		{
			if (Tex.IsValid())
			{
				RHI->DestroyTexture(Tex);
			}
		}
		for (FRHIBufferHandle Buf : State.FrameAliasedBuffers)
		{
			if (Buf.IsValid())
			{
				RHI->DestroyBuffer(Buf);
			}
		}
	}
	State.FrameAliasedTextures.clear();
	State.FrameAliasedBuffers.clear();
}

void FRDGBuilder::Shutdown()
{
	for (FRDGSlotState& State : Slots)
	{
		ReleaseSlotFrameAliasedResources(State);
		if (RHI != nullptr)
		{
			for (FRDGPooledTexture& Entry : State.PooledTextures)
			{
				if (Entry.Handle.IsValid())
				{
					RHI->DestroyTexture(Entry.Handle);
				}
			}
			for (FRDGPooledBuffer& Entry : State.PooledBuffers)
			{
				if (Entry.Handle.IsValid())
				{
					RHI->DestroyBuffer(Entry.Handle);
				}
			}
			for (FRDGAliasingHeapSlot& Heap : State.AliasingHeaps)
			{
				if (Heap.Handle.IsValid())
				{
					RHI->DestroyAliasingHeap(Heap.Handle);
				}
			}
		}
		State.PooledTextures.clear();
		State.PooledBuffers.clear();
		State.AliasingHeaps.clear();
		State.Textures.clear();
		State.Buffers.clear();
		State.NamedTargets.clear();
		State.Passes.clear();
		State.ExecutedCommandHandles.clear();
		State.ExecutedTaskHandles.clear();
		State.CompiledBatches.clear();
		State.ExecutedPassNames.clear();
		State.LastPassNames.clear();
		State.LastPassCount = 0;
		State.Extent        = FRHIExtent2D{};
		State.FrameNumber   = 0;
		State.AdmissionHandle = {};
		State.bActive       = false;
		State.bBuildError   = false;
		State.bRecordFailed.store(false, std::memory_order_relaxed);
		State.PresentSource = {};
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
	LastCompileStats       = FRDGCompileStats{};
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

	// Wait for the previous frame on this ring slot to retire before recycling its transient resources
	// (the RHI deferred-destroy quarantine guarantees safety even for aliased handles).
	ReleaseSlotFrameAliasedResources(State);
	for (FRDGPooledTexture& Entry : State.PooledTextures)
	{
		Entry.bInUse = false;
	}
	for (FRDGPooledBuffer& Entry : State.PooledBuffers)
	{
		Entry.bInUse = false;
	}

	State.LastPassNames = std::move(State.ExecutedPassNames);
	State.LastPassCount = static_cast<std::uint32_t>(State.LastPassNames.size());
	State.ExecutedPassNames.clear();

	++State.FrameGeneration;
	if (State.FrameGeneration == 0)
	{
		State.FrameGeneration = 1;
	}

	State.Textures.clear();
	State.Buffers.clear();
	State.Passes.clear();
	State.ExecutedCommandHandles.clear();
	State.ExecutedTaskHandles.clear();
	State.CompiledBatches.clear();

	State.NamedTargets.assign(FrameDesc.NamedTargets.begin(), FrameDesc.NamedTargets.end());
	for (FRDGNamedTarget& Target : State.NamedTargets)
	{
		Target.Desc.DebugName = {};
	}

	State.Extent          = FrameDesc.SwapchainExtent;
	State.FrameNumber     = FrameNumber;
	State.AdmissionHandle = AdmissionHandle;
	State.bActive         = true;
	State.bBuildError     = false;
	State.bRecordFailed.store(false, std::memory_order_release);
	State.PresentSource         = FRDGTextureHandle{};
	State.DirectSwapchainTarget = FRDGTextureHandle{};
}

void FRDGBuilder::EndFrame()
{
	Slots[ActiveSlot].bActive = false;
}

void FRDGBuilder::DiscardOpenFrame()
{
	FRDGSlotState& State = Slots[ActiveSlot];
	if (State.DirectSwapchainTarget.IsValid() && RHI != nullptr)
	{
		RHI->ReleaseSwapchainTexture(ActiveSlot);
		State.DirectSwapchainTarget = FRDGTextureHandle{};
	}
	State.Passes.clear();
	State.bActive = false;
}

// ── Named persistent targets & external imports ───────────────────────────────────────────

FRDGTextureHandle FRDGBuilder::ImportRenderTarget(std::string_view Name)
{
	FRDGSlotState& State = Slots[ActiveSlot];
	if (RHI == nullptr || !State.bActive)
	{
		MAHO_LOG_ERROR("RDG", "ImportRenderTarget('{}') outside an open frame", Name);
		return {};
	}

	for (std::uint32_t Index = 0; Index < State.Textures.size(); ++Index)
	{
		if (State.Textures[Index].bExternal && State.Textures[Index].Name == Name)
		{
			return FRDGTextureHandle{ Index, State.Textures[Index].Generation };
		}
	}

	FRDGNamedTarget Resolved{};
	bool            bFound = false;
	if (NamedTargetResolver != nullptr)
	{
		bFound = NamedTargetResolver(NamedTargetUserData, Name, Resolved);
	}
	if (!bFound)
	{
		for (const FRDGNamedTarget& Target : State.NamedTargets)
		{
			if (Target.Name == Name && Target.Texture.IsValid())
			{
				Resolved = Target;
				bFound   = true;
				break;
			}
		}
	}
	if (!bFound || !Resolved.Texture.IsValid())
	{
		MAHO_LOG_ERROR("RDG", "ImportRenderTarget('{}') failed: no render target of that name", Name);
		return {};
	}

	FRDGTextureNode Node{};
	Node.Name           = std::string(Name);
	Node.RHIHandle      = Resolved.Texture;
	Node.Desc           = Resolved.Desc;
	Node.Desc.DebugName = {};
	Node.Generation     = State.FrameGeneration;
	Node.InitialState   = ERHITextureState::Undefined;
	Node.TrackedState   = ERHITextureState::Undefined;
	Node.bExternal      = true;

	const std::uint32_t Index = static_cast<std::uint32_t>(State.Textures.size());
	State.Textures.push_back(std::move(Node));
	return FRDGTextureHandle{ Index, State.FrameGeneration };
}

FRDGTextureHandle FRDGBuilder::ImportExternalTexture(std::string_view Name,
	FRHITextureHandle Texture, const FRHITextureDesc& Desc, ERHITextureState InitialState)
{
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

	for (std::uint32_t Index = 0; Index < State.Textures.size(); ++Index)
	{
		if (State.Textures[Index].bExternal && State.Textures[Index].RHIHandle == Texture)
		{
			return FRDGTextureHandle{ Index, State.Textures[Index].Generation };
		}
	}

	FRDGTextureNode Node{};
	Node.Name           = std::string(Name);
	Node.RHIHandle      = Texture;
	Node.Desc           = Desc;
	Node.Desc.DebugName = {};
	Node.Generation     = State.FrameGeneration;
	Node.InitialState   = InitialState;
	Node.TrackedState   = InitialState;
	Node.bLastWasWrite  = (InitialState == ERHITextureState::StorageWrite);
	Node.bExternal      = true;

	const std::uint32_t Index = static_cast<std::uint32_t>(State.Textures.size());
	State.Textures.push_back(std::move(Node));
	return FRDGTextureHandle{ Index, State.FrameGeneration };
}

FRHIExtent2D FRDGBuilder::GetTextureExtent(FRDGTextureHandle Handle) const noexcept
{
	const FRDGTextureNode* Node = Active().ResolveTextureNode(Handle);
	return (Node != nullptr) ? FRHIExtent2D{ Node->Desc.Width, Node->Desc.Height } : FRHIExtent2D{};
}

ERHIFormat FRDGBuilder::GetTextureFormat(FRDGTextureHandle Handle) const noexcept
{
	const FRDGTextureNode* Node = Active().ResolveTextureNode(Handle);
	return (Node != nullptr) ? Node->Desc.Format : ERHIFormat::Unknown;
}

FRDGBufferHandle FRDGBuilder::ImportExternalBuffer(std::string_view Name,
	FRHIBufferHandle Buffer, const FRHIBufferDesc& Desc, ERHIBufferState InitialState)
{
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

	for (std::uint32_t Index = 0; Index < State.Buffers.size(); ++Index)
	{
		if (State.Buffers[Index].bExternal && State.Buffers[Index].RHIHandle == Buffer)
		{
			return FRDGBufferHandle{ Index, State.Buffers[Index].Generation };
		}
	}

	FRDGBufferNode Node{};
	Node.Name           = std::string(Name);
	Node.RHIHandle      = Buffer;
	Node.Desc           = Desc;
	Node.Desc.DebugName = {};
	Node.Generation     = State.FrameGeneration;
	Node.InitialState   = InitialState;
	Node.TrackedState   = InitialState;
	Node.bLastWasWrite  = (InitialState == ERHIBufferState::StorageReadWrite
		|| InitialState == ERHIBufferState::TransferDst);
	Node.bExternal      = true;

	const std::uint32_t Index = static_cast<std::uint32_t>(State.Buffers.size());
	State.Buffers.push_back(std::move(Node));
	return FRDGBufferHandle{ Index, State.FrameGeneration };
}

std::uint64_t FRDGBuilder::GetBufferSize(FRDGBufferHandle Handle) const noexcept
{
	const FRDGBufferNode* Node = Active().ResolveBufferNode(Handle);
	return (Node != nullptr) ? Node->Desc.SizeBytes : 0;
}

// ── Transient declarations (physical allocation deferred to Phase 2 compile) ──────────────

bool FRDGBuilder::SameTextureDesc(const FRHITextureDesc& Lhs, const FRHITextureDesc& Rhs) noexcept
{
	return Lhs.Width == Rhs.Width && Lhs.Height == Rhs.Height && Lhs.Depth == Rhs.Depth
		&& Lhs.ArrayLayers == Rhs.ArrayLayers && Lhs.MipLevels == Rhs.MipLevels
		&& Lhs.Format == Rhs.Format && Lhs.Usage == Rhs.Usage
		&& Lhs.Dimension == Rhs.Dimension && Lhs.SampleCount == Rhs.SampleCount;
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
	if (Desc.Width == 0 || Desc.Height == 0)
	{
		MAHO_LOG_ERROR("RDG", "CreateTransientTexture rejected zero extent");
		State.bBuildError = true;
		return {};
	}

	FRDGTextureNode Node{};
	Node.Name           = std::string(Desc.DebugName);
	Node.Desc           = Desc;
	Node.Desc.DebugName = {};
	Node.Generation     = State.FrameGeneration;
	Node.InitialState   = ERHITextureState::Undefined;
	Node.TrackedState   = ERHITextureState::Undefined;
	Node.bExternal      = false;

	const std::uint32_t Index = static_cast<std::uint32_t>(State.Textures.size());
	State.Textures.push_back(std::move(Node));
	return FRDGTextureHandle{ Index, State.FrameGeneration };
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
		MAHO_LOG_ERROR("RDG", "CreateTransientBuffer rejected zero-sized descriptor");
		State.bBuildError = true;
		return {};
	}

	FRDGBufferNode Node{};
	Node.Name           = std::string(Desc.DebugName);
	Node.Desc           = Desc;
	Node.Desc.DebugName = {};
	Node.Generation     = State.FrameGeneration;
	Node.InitialState   = ERHIBufferState::Undefined;
	Node.TrackedState   = ERHIBufferState::Undefined;
	Node.bExternal      = false;

	const std::uint32_t Index = static_cast<std::uint32_t>(State.Buffers.size());
	State.Buffers.push_back(std::move(Node));
	return FRDGBufferHandle{ Index, State.FrameGeneration };
}

// ── Phase 1 pass declaration ───────────────────────────────────────────────────────────────

bool FRDGBuilder::AddPass(std::string_view Name,
	TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn, ERDGPassFlags Flags)
{
	if (TaskSystem == nullptr || RHI == nullptr || Pool == nullptr)
	{
		MAHO_LOG_ERROR("RDG", "AddPass('{}') outside an open frame", Name);
		return false;
	}

	FRDGSlotState& State = Slots[ActiveSlot];
	if (!State.bActive)
	{
		MAHO_LOG_ERROR("RDG", "AddPass('{}') outside an open frame", Name);
		return false;
	}

	FRDGPassNode Node{};
	Node.Name  = std::string(Name);
	Node.Flags = Flags;

	FPassSetup SetupView(State, Node);
	if (SetupFn)
	{
		Node.Execute = SetupFn(SetupView);
	}
	if (SetupView.HasError())
	{
		State.bBuildError = true;
		return false;
	}

	// Only assign AsyncCompute queue if the device has a dedicated async queue + timeline semaphore.
	const bool bWantAsync = HasFlag(Node.Flags, ERDGPassFlags::AsyncCompute);
	const bool bCanAsync  = RHI->GetCapabilities().bHasDedicatedAsyncComputeQueue
		&& RHI->GetCapabilities().bTimelineSemaphore;
	Node.Queue = (bWantAsync && bCanAsync) ? ERHIQueueType::AsyncCompute : ERHIQueueType::Graphics;

	State.Passes.push_back(std::move(Node));
	return true;
}

// ── Phase 2 compilation: dependencies + dead-pass culling ──────────────────────────────────

void FRDGBuilder::BuildDependenciesAndCull(FRDGSlotState& State,
	std::vector<std::uint32_t>& OutAlivePasses)
{
	OutAlivePasses.clear();
	const std::uint32_t PassCount = static_cast<std::uint32_t>(State.Passes.size());
	if (PassCount == 0)
	{
		return;
	}

	std::vector<std::uint32_t>              LastTexWriter(State.Textures.size(), UINT32_MAX);
	std::vector<std::vector<std::uint32_t>> LastTexReaders(State.Textures.size());
	std::vector<std::uint32_t>              LastBufWriter(State.Buffers.size(), UINT32_MAX);
	std::vector<std::vector<std::uint32_t>> LastBufReaders(State.Buffers.size());

	// Track which passes are roots (side-effecting outputs that cannot be culled).
	std::vector<bool> bRoot(PassCount, false);

	for (std::uint32_t PassIdx = 0; PassIdx < PassCount; ++PassIdx)
	{
		FRDGPassNode& Pass = State.Passes[PassIdx];
		Pass.Dependencies.clear();
		Pass.bAlive = false;

		if (HasFlag(Pass.Flags, ERDGPassFlags::NeverCull))
		{
			bRoot[PassIdx] = true;
		}
		// A pass with no declared resource writes at all (e.g. an explicit debug/side-effect pass)
		// is kept unless it writes exclusively to dead transient outputs.
		bool bHasAnyWrite     = false;
		bool bWritesExternal  = false;

		for (const FRDGTextureAccess& Acc : Pass.TextureAccesses)
		{
			if (Acc.ResourceIndex >= State.Textures.size())
			{
				continue;
			}
			const FRDGTextureNode& Tex = State.Textures[Acc.ResourceIndex];
			if (Acc.bIsWrite)
			{
				bHasAnyWrite = true;
				if (Tex.bExternal)
				{
					bWritesExternal = true;
				}
				if (LastTexWriter[Acc.ResourceIndex] != UINT32_MAX
					&& LastTexWriter[Acc.ResourceIndex] != PassIdx)
				{
					AppendUnique(Pass.Dependencies, LastTexWriter[Acc.ResourceIndex]);
				}
				for (std::uint32_t Reader : LastTexReaders[Acc.ResourceIndex])
				{
					if (Reader != PassIdx)
					{
						AppendUnique(Pass.Dependencies, Reader);
					}
				}
				LastTexWriter[Acc.ResourceIndex] = PassIdx;
				LastTexReaders[Acc.ResourceIndex].clear();
			}
			else
			{
				if (LastTexWriter[Acc.ResourceIndex] != UINT32_MAX
					&& LastTexWriter[Acc.ResourceIndex] != PassIdx)
				{
					AppendUnique(Pass.Dependencies, LastTexWriter[Acc.ResourceIndex]);
				}
				AppendUnique(LastTexReaders[Acc.ResourceIndex], PassIdx);
			}
		}

		for (const FRDGBufferAccess& Acc : Pass.BufferAccesses)
		{
			if (Acc.ResourceIndex >= State.Buffers.size())
			{
				continue;
			}
			const FRDGBufferNode& Buf = State.Buffers[Acc.ResourceIndex];
			if (Acc.bIsWrite)
			{
				bHasAnyWrite = true;
				if (Buf.bExternal)
				{
					bWritesExternal = true;
				}
				if (LastBufWriter[Acc.ResourceIndex] != UINT32_MAX
					&& LastBufWriter[Acc.ResourceIndex] != PassIdx)
				{
					AppendUnique(Pass.Dependencies, LastBufWriter[Acc.ResourceIndex]);
				}
				for (std::uint32_t Reader : LastBufReaders[Acc.ResourceIndex])
				{
					if (Reader != PassIdx)
					{
						AppendUnique(Pass.Dependencies, Reader);
					}
				}
				LastBufWriter[Acc.ResourceIndex] = PassIdx;
				LastBufReaders[Acc.ResourceIndex].clear();
			}
			else
			{
				if (LastBufWriter[Acc.ResourceIndex] != UINT32_MAX
					&& LastBufWriter[Acc.ResourceIndex] != PassIdx)
				{
					AppendUnique(Pass.Dependencies, LastBufWriter[Acc.ResourceIndex]);
				}
				AppendUnique(LastBufReaders[Acc.ResourceIndex], PassIdx);
			}
		}

		if (bWritesExternal || !bHasAnyWrite)
		{
			bRoot[PassIdx] = true;
		}
	}

	// If a transient texture is designated as PresentSource, its last writer is a root.
	if (State.PresentSource.IsValid() && State.PresentSource.Index < LastTexWriter.size())
	{
		const std::uint32_t Writer = LastTexWriter[State.PresentSource.Index];
		if (Writer != UINT32_MAX)
		{
			bRoot[Writer] = true;
		}
	}

	// Reverse BFS / DFS from roots over `Dependencies` to mark every live pass.
	std::vector<std::uint32_t> Stack;
	Stack.reserve(PassCount);
	for (std::uint32_t PassIdx = 0; PassIdx < PassCount; ++PassIdx)
	{
		if (bRoot[PassIdx])
		{
			State.Passes[PassIdx].bAlive = true;
			Stack.push_back(PassIdx);
		}
	}
	while (!Stack.empty())
	{
		const std::uint32_t Cur = Stack.back();
		Stack.pop_back();
		for (std::uint32_t Dep : State.Passes[Cur].Dependencies)
		{
			if (Dep < PassCount && !State.Passes[Dep].bAlive)
			{
				State.Passes[Dep].bAlive = true;
				Stack.push_back(Dep);
			}
		}
	}

	OutAlivePasses.reserve(PassCount);
	for (std::uint32_t PassIdx = 0; PassIdx < PassCount; ++PassIdx)
	{
		if (State.Passes[PassIdx].bAlive)
		{
			State.Passes[PassIdx].ExecOrder = static_cast<std::uint32_t>(OutAlivePasses.size());
			OutAlivePasses.push_back(PassIdx);
		}
	}
}

// ── Phase 2 compilation: lifespan analysis & VMA intra-frame transient memory aliasing ───────

bool FRDGBuilder::AllocateTransientResources(FRDGSlotState& State,
	std::span<const std::uint32_t> AlivePasses, FRDGCompileStats& OutStats)
{
	// Reset lifespans
	for (FRDGTextureNode& Tex : State.Textures)
	{
		Tex.FirstPass = UINT32_MAX;
		Tex.LastPass  = 0;
	}
	for (FRDGBufferNode& Buf : State.Buffers)
	{
		Buf.FirstPass = UINT32_MAX;
		Buf.LastPass  = 0;
	}

	const std::uint32_t AliveCount = static_cast<std::uint32_t>(AlivePasses.size());
	for (std::uint32_t ExecIdx = 0; ExecIdx < AliveCount; ++ExecIdx)
	{
		const FRDGPassNode& Pass = State.Passes[AlivePasses[ExecIdx]];
		for (const FRDGTextureAccess& Acc : Pass.TextureAccesses)
		{
			FRDGTextureNode& Tex = State.Textures[Acc.ResourceIndex];
			Tex.FirstPass = (std::min)(Tex.FirstPass, ExecIdx);
			Tex.LastPass  = (std::max)(Tex.LastPass, ExecIdx);
		}
		for (const FRDGBufferAccess& Acc : Pass.BufferAccesses)
		{
			FRDGBufferNode& Buf = State.Buffers[Acc.ResourceIndex];
			Buf.FirstPass = (std::min)(Buf.FirstPass, ExecIdx);
			Buf.LastPass  = (std::max)(Buf.LastPass, ExecIdx);
		}
	}
	// PresentSource stays alive through the end of the frame (present blit).
	if (State.PresentSource.IsValid() && State.PresentSource.Index < State.Textures.size())
	{
		FRDGTextureNode& Pres = State.Textures[State.PresentSource.Index];
		if (Pres.FirstPass != UINT32_MAX)
		{
			Pres.LastPass = AliveCount;
		}
	}

	// Collect all live transient resources that are eligible for VMA aliasing (device-local GPU memory).
	struct FAliasItem
	{
		bool          bIsBuffer      = false;
		std::uint32_t Index          = 0;
		std::uint32_t FirstPass      = 0;
		std::uint32_t LastPass       = 0;
		std::uint64_t SizeBytes      = 0;
		std::uint64_t Alignment      = 256;
		std::uint32_t MemoryTypeBits = 0;
		std::uint64_t Offset         = 0;
		std::uint32_t HeapSlot       = UINT32_MAX;
	};

	std::vector<FAliasItem> AliasCandidates;
	std::vector<std::uint32_t> PooledTexCandidates;
	std::vector<std::uint32_t> PooledBufCandidates;

	for (std::uint32_t Idx = 0; Idx < State.Textures.size(); ++Idx)
	{
		FRDGTextureNode& Tex = State.Textures[Idx];
		if (Tex.bExternal || Tex.FirstPass == UINT32_MAX)
		{
			continue; // External or unused (culled) transient texture -> allocate nothing!
		}
		++OutStats.TransientTextureCount;

		// Mobile TBDR on-chip transient attachments (`ERHITextureUsage::Transient`) are backed by
		// `LAZILY_ALLOCATED` memory when supported (zero physical DDR footprint) and therefore stay
		// out of ordinary device-local aliasing heaps.
		if (HasFlag(Tex.Desc.Usage, ERHITextureUsage::Transient))
		{
			PooledTexCandidates.push_back(Idx);
			continue;
		}

		const FRHIMemoryRequirements Reqs = RHI->GetTextureMemoryRequirements(Tex.Desc);
		if (Reqs.SizeBytes > 0 && Reqs.MemoryTypeBits != 0)
		{
			Tex.MemoryBytes    = Reqs.SizeBytes;
			Tex.Alignment      = Reqs.Alignment;
			Tex.MemoryTypeBits = Reqs.MemoryTypeBits;
			OutStats.UnaliasedTransientBytes += Reqs.SizeBytes;
			AliasCandidates.push_back(FAliasItem{
				false, Idx, Tex.FirstPass, Tex.LastPass,
				Reqs.SizeBytes, Reqs.Alignment, Reqs.MemoryTypeBits, 0, UINT32_MAX });
		}
		else
		{
			PooledTexCandidates.push_back(Idx);
		}
	}

	for (std::uint32_t Idx = 0; Idx < State.Buffers.size(); ++Idx)
	{
		FRDGBufferNode& Buf = State.Buffers[Idx];
		if (Buf.bExternal || Buf.FirstPass == UINT32_MAX)
		{
			continue;
		}
		++OutStats.TransientBufferCount;

		if (Buf.Desc.Memory == ERHIMemoryUsage::GpuOnly)
		{
			const FRHIMemoryRequirements Reqs = RHI->GetBufferMemoryRequirements(Buf.Desc);
			if (Reqs.SizeBytes > 0 && Reqs.MemoryTypeBits != 0)
			{
				Buf.MemoryBytes    = Reqs.SizeBytes;
				Buf.Alignment      = Reqs.Alignment;
				Buf.MemoryTypeBits = Reqs.MemoryTypeBits;
				OutStats.UnaliasedTransientBytes += Reqs.SizeBytes;
				AliasCandidates.push_back(FAliasItem{
					true, Idx, Buf.FirstPass, Buf.LastPass,
					Reqs.SizeBytes, Reqs.Alignment, Reqs.MemoryTypeBits, 0, UINT32_MAX });
				continue;
			}
		}
		PooledBufCandidates.push_back(Idx);
	}

	// Group alias candidates into compatible memory-type buckets (keeping buffers and optimal images in
	// separate heaps to avoid `bufferImageGranularity` page-aliasing hazards), pack each bucket with
	// first-fit interval overlap check, and grow per-slot VMA heaps on demand.
	struct FHeapPlan
	{
		bool                        bIsBufferHeap  = false;
		std::uint32_t               MemoryTypeBits = 0;
		std::uint64_t               RequiredBytes  = 0;
		std::vector<FAliasingSpan>  PlacedSpans;
		std::vector<std::size_t>    ItemIndices;
	};
	std::vector<FHeapPlan> Plans;

	// Pack largest resources first for tighter interval packing.
	std::vector<std::size_t> Order(AliasCandidates.size());
	for (std::size_t i = 0; i < Order.size(); ++i)
	{
		Order[i] = i;
	}
	std::stable_sort(Order.begin(), Order.end(), [&](std::size_t A, std::size_t B)
	{
		return AliasCandidates[A].SizeBytes > AliasCandidates[B].SizeBytes;
	});

	for (const std::size_t ItemIdx : Order)
	{
		FAliasItem& Item = AliasCandidates[ItemIdx];
		// Find first plan matching resource kind whose memory-type bits intersect with `Item.MemoryTypeBits`.
		std::size_t PlanIdx = Plans.size();
		for (std::size_t P = 0; P < Plans.size(); ++P)
		{
			if (Plans[P].bIsBufferHeap == Item.bIsBuffer
				&& (Plans[P].MemoryTypeBits & Item.MemoryTypeBits) != 0)
			{
				PlanIdx = P;
				break;
			}
		}
		if (PlanIdx == Plans.size())
		{
			FHeapPlan NewPlan{};
			NewPlan.bIsBufferHeap  = Item.bIsBuffer;
			NewPlan.MemoryTypeBits = Item.MemoryTypeBits;
			Plans.push_back(std::move(NewPlan));
		}

		FHeapPlan& Plan = Plans[PlanIdx];
		Plan.MemoryTypeBits &= Item.MemoryTypeBits;

		// Collect byte ranges already occupied by lifespan-overlapping resources.
		std::vector<std::pair<std::uint64_t, std::uint64_t>> Blocked;
		for (const FAliasingSpan& Span : Plan.PlacedSpans)
		{
			if (RangesOverlap(Item.FirstPass, Item.LastPass, Span.FirstPass, Span.LastPass))
			{
				Blocked.emplace_back(Span.Begin, Span.End);
			}
		}
		std::sort(Blocked.begin(), Blocked.end());

		// First-fit offset search respecting `Item.Alignment`.
		std::uint64_t CandidateOffset = 0;
		for (const auto& [BStart, BEnd] : Blocked)
		{
			CandidateOffset = AlignUp(CandidateOffset, Item.Alignment);
			if (CandidateOffset + Item.SizeBytes <= BStart)
			{
				break;
			}
			if (BEnd > CandidateOffset)
			{
				CandidateOffset = BEnd;
			}
		}
		CandidateOffset = AlignUp(CandidateOffset, Item.Alignment);

		Item.Offset   = CandidateOffset;
		Item.HeapSlot = static_cast<std::uint32_t>(PlanIdx);
		const std::uint64_t EndOffset = CandidateOffset + Item.SizeBytes;
		Plan.PlacedSpans.push_back(FAliasingSpan{ CandidateOffset, EndOffset, Item.FirstPass, Item.LastPass });
		Plan.RequiredBytes = (std::max)(Plan.RequiredBytes, EndOffset);
		Plan.ItemIndices.push_back(ItemIdx);
	}

	// Ensure per-slot persistent VMA heaps cover every plan (reuse existing heaps across frames!).
	for (std::size_t PlanIdx = 0; PlanIdx < Plans.size(); ++PlanIdx)
	{
		const FHeapPlan& Plan = Plans[PlanIdx];
		if (Plan.RequiredBytes == 0)
		{
			continue;
		}
		if (PlanIdx >= State.AliasingHeaps.size())
		{
			State.AliasingHeaps.resize(PlanIdx + 1);
		}
		FRDGAliasingHeapSlot& HeapSlot = State.AliasingHeaps[PlanIdx];
		const bool bCompatible = HeapSlot.Handle.IsValid()
			&& HeapSlot.CapacityBytes >= Plan.RequiredBytes
			&& (HeapSlot.MemoryTypeBits & Plan.MemoryTypeBits) == Plan.MemoryTypeBits;
		if (!bCompatible)
		{
			if (HeapSlot.Handle.IsValid())
			{
				RHI->DestroyAliasingHeap(HeapSlot.Handle);
				HeapSlot = FRDGAliasingHeapSlot{};
			}
			const std::uint64_t AllocSize = AlignUp(Plan.RequiredBytes, 65536);
			HeapSlot.Handle = RHI->CreateAliasingHeap(AllocSize, Plan.MemoryTypeBits);
			if (!HeapSlot.Handle.IsValid())
			{
				MAHO_LOG_ERROR("RDG", "failed to create VMA aliasing heap ({} bytes)", AllocSize);
				State.bBuildError = true;
				return false;
			}
			HeapSlot.CapacityBytes  = AllocSize;
			HeapSlot.MemoryTypeBits = Plan.MemoryTypeBits;
		}
		OutStats.AliasedHeapBytes += Plan.RequiredBytes;

		// Create placed VkImage / VkBuffer handles bound into this heap at their packed offsets.
		for (const std::size_t ItemIdx : Plan.ItemIndices)
		{
			const FAliasItem& Item = AliasCandidates[ItemIdx];
			if (Item.bIsBuffer)
			{
				FRDGBufferNode& Buf = State.Buffers[Item.Index];
				Buf.RHIHandle       = RHI->CreateAliasedBuffer(HeapSlot.Handle, Item.Offset, Buf.Desc);
				if (!Buf.RHIHandle.IsValid())
				{
					State.bBuildError = true;
					return false;
				}
				Buf.bAliased   = true;
				Buf.HeapOffset = Item.Offset;
				Buf.HeapIndex  = static_cast<std::uint32_t>(PlanIdx);
				State.FrameAliasedBuffers.push_back(Buf.RHIHandle);
				if (bCompatible)
				{
					++TransientBufferReuses;
				}
				else
				{
					++TransientBufferCreates;
				}
			}
			else
			{
				FRDGTextureNode& Tex = State.Textures[Item.Index];
				Tex.RHIHandle        = RHI->CreateAliasedTexture(HeapSlot.Handle, Item.Offset, Tex.Desc);
				if (!Tex.RHIHandle.IsValid())
				{
					State.bBuildError = true;
					return false;
				}
				Tex.bAliased   = true;
				Tex.HeapOffset = Item.Offset;
				Tex.HeapIndex  = static_cast<std::uint32_t>(PlanIdx);
				State.FrameAliasedTextures.push_back(Tex.RHIHandle);
				if (bCompatible)
				{
					++TransientReuses;
				}
				else
				{
					++TransientCreates;
				}
			}
		}
	}

	// Fallback pooled allocations (e.g. CpuToGpu / GpuToCpu transient buffers).
	for (const std::uint32_t Idx : PooledTexCandidates)
	{
		FRDGTextureNode& Tex = State.Textures[Idx];
		for (FRDGPooledTexture& Entry : State.PooledTextures)
		{
			if (!Entry.bInUse && Entry.Handle.IsValid() && SameTextureDesc(Entry.Desc, Tex.Desc))
			{
				Entry.bInUse  = true;
				Tex.RHIHandle = Entry.Handle;
				++TransientReuses;
				break;
			}
		}
		if (!Tex.RHIHandle.IsValid())
		{
			Tex.RHIHandle = RHI->CreateTexture(Tex.Desc);
			if (!Tex.RHIHandle.IsValid())
			{
				State.bBuildError = true;
				return false;
			}
			State.PooledTextures.push_back(FRDGPooledTexture{ Tex.RHIHandle, Tex.Desc, true });
			++TransientCreates;
		}
	}

	for (const std::uint32_t Idx : PooledBufCandidates)
	{
		FRDGBufferNode& Buf = State.Buffers[Idx];
		for (FRDGPooledBuffer& Entry : State.PooledBuffers)
		{
			if (!Entry.bInUse && Entry.Handle.IsValid() && SameBufferDesc(Entry.Desc, Buf.Desc))
			{
				Entry.bInUse  = true;
				Buf.RHIHandle = Entry.Handle;
				++TransientBufferReuses;
				break;
			}
		}
		if (!Buf.RHIHandle.IsValid())
		{
			Buf.RHIHandle = RHI->CreateBuffer(Buf.Desc);
			if (!Buf.RHIHandle.IsValid())
			{
				State.bBuildError = true;
				return false;
			}
			State.PooledBuffers.push_back(FRDGPooledBuffer{ Buf.RHIHandle, Buf.Desc, true });
			++TransientBufferCreates;
		}
	}

	return true;
}

// ── Phase 2 compilation: barrier derivation & multi-queue batching ─────────────────────────

void FRDGBuilder::DeriveBarriersAndBatches(FRDGSlotState& State,
	std::span<const std::uint32_t> AlivePasses, FRDGCompileStats& OutStats)
{
	// Reset tracked state to initial state before walking execution order.
	for (FRDGTextureNode& Tex : State.Textures)
	{
		Tex.TrackedState  = Tex.InitialState;
		Tex.bLastWasWrite = (Tex.InitialState == ERHITextureState::StorageWrite);
	}
	for (FRDGBufferNode& Buf : State.Buffers)
	{
		Buf.TrackedState  = Buf.InitialState;
		Buf.bLastWasWrite = (Buf.InitialState == ERHIBufferState::StorageReadWrite
			|| Buf.InitialState == ERHIBufferState::TransferDst);
	}

	State.CompiledBatches.clear();

	for (std::uint32_t ExecIdx = 0; ExecIdx < AlivePasses.size(); ++ExecIdx)
	{
		FRDGPassNode& Pass = State.Passes[AlivePasses[ExecIdx]];
		Pass.ImageBarriers.clear();
		Pass.BufferBarriers.clear();

		for (const FRDGTextureAccess& Acc : Pass.TextureAccesses)
		{
			FRDGTextureNode& Tex = State.Textures[Acc.ResourceIndex];
			if (!Tex.RHIHandle.IsValid())
			{
				continue;
			}
			if (Acc.DesiredState == ERHITextureState::Undefined)
			{
				Tex.bLastWasWrite = Acc.bIsWrite;
				continue;
			}

			const bool bSameState = (Tex.TrackedState == Acc.DesiredState);
			const bool bNeedsSameStateHazard = (Acc.DesiredState == ERHITextureState::StorageWrite)
				&& (Acc.bIsWrite || Tex.bLastWasWrite);
			if (!bSameState || bNeedsSameStateHazard)
			{
				Pass.ImageBarriers.push_back(FRDGImageBarrier{
					Tex.RHIHandle, Tex.TrackedState, Acc.DesiredState });
				Tex.TrackedState = Acc.DesiredState;
			}
			Tex.bLastWasWrite = Acc.bIsWrite;
		}

		for (const FRDGBufferAccess& Acc : Pass.BufferAccesses)
		{
			FRDGBufferNode& Buf = State.Buffers[Acc.ResourceIndex];
			if (!Buf.RHIHandle.IsValid())
			{
				continue;
			}
			if (Acc.DesiredState == ERHIBufferState::Undefined)
			{
				Buf.bLastWasWrite = Acc.bIsWrite;
				continue;
			}

			const bool bSameState = (Buf.TrackedState == Acc.DesiredState);
			const bool bNeedsSameStateHazard = (Acc.DesiredState == ERHIBufferState::StorageReadWrite
				|| Acc.DesiredState == ERHIBufferState::TransferDst)
				&& (Acc.bIsWrite || Buf.bLastWasWrite);
			if (!bSameState || bNeedsSameStateHazard)
			{
				Pass.BufferBarriers.push_back(FRDGBufferBarrier{
					Buf.RHIHandle, Buf.TrackedState, Acc.DesiredState });
				Buf.TrackedState = Acc.DesiredState;
			}
			Buf.bLastWasWrite = Acc.bIsWrite;
		}

		if (Pass.Queue == ERHIQueueType::AsyncCompute)
		{
			++OutStats.AsyncComputePassCount;
		}

		// Partition into contiguous per-queue batches with exact cross-queue timeline waits:
		//   - Consecutive passes on the same queue merge into the current batch unless a dependency
		//     requires waiting on a newer batch from the OTHER queue.
		bool bNeedNewBatch = State.CompiledBatches.empty()
			|| State.CompiledBatches.back().Queue != Pass.Queue;

		std::array<std::uint32_t, 4> CrossQueueWaits{
			FRHISubmitBatch::KInvalidBatchIndex, FRHISubmitBatch::KInvalidBatchIndex,
			FRHISubmitBatch::KInvalidBatchIndex, FRHISubmitBatch::KInvalidBatchIndex };
		std::uint32_t CrossWaitCount = 0;

		for (const std::uint32_t DepPassIdx : Pass.Dependencies)
		{
			const FRDGPassNode& DepPass = State.Passes[DepPassIdx];
			if (!DepPass.bAlive || DepPass.BatchIndex == UINT32_MAX)
			{
				continue;
			}
			if (DepPass.Queue != Pass.Queue)
			{
				bool bDuplicate = false;
				for (std::uint32_t W = 0; W < CrossWaitCount; ++W)
				{
					if (CrossQueueWaits[W] == DepPass.BatchIndex)
					{
						bDuplicate = true;
						break;
					}
				}
				if (!bDuplicate && CrossWaitCount < CrossQueueWaits.size())
				{
					CrossQueueWaits[CrossWaitCount++] = DepPass.BatchIndex;
				}
			}
		}

		// If the current batch on the same queue already started before one of our cross-queue waits,
		// open a fresh batch so earlier independent work in the previous batch isn't unnecessarily stalled.
		if (!bNeedNewBatch && CrossWaitCount > 0)
		{
			const FRDGCompiledBatch& Current = State.CompiledBatches.back();
			for (std::uint32_t W = 0; W < CrossWaitCount; ++W)
			{
				bool bAlreadyWaited = false;
				for (std::uint32_t EW = 0; EW < Current.WaitBatchCount; ++EW)
				{
					if (Current.WaitBatchIndices[EW] == CrossQueueWaits[W])
					{
						bAlreadyWaited = true;
						break;
					}
				}
				if (!bAlreadyWaited)
				{
					bNeedNewBatch = true;
					break;
				}
			}
		}

		if (bNeedNewBatch)
		{
			FRDGCompiledBatch Batch{};
			Batch.Queue            = Pass.Queue;
			Batch.WaitBatchIndices = CrossQueueWaits;
			Batch.WaitBatchCount   = CrossWaitCount;
			State.CompiledBatches.push_back(std::move(Batch));
		}

		const std::uint32_t BatchIdx = static_cast<std::uint32_t>(State.CompiledBatches.size() - 1);
		Pass.BatchIndex = BatchIdx;
		State.CompiledBatches.back().ExecPassIndices.push_back(ExecIdx);
	}

	OutStats.SubmitBatchCount = static_cast<std::uint32_t>(State.CompiledBatches.size());
}

// ── Phase 2 compilation & parallel worker dispatch ─────────────────────────────────────────

bool FRDGBuilder::CompileAndDispatch(FTaskSystem& System, FTaskHandle TimingReadback,
	std::atomic<bool>* SubmitSucceededFlag, FTaskHandle& OutSubmitTaskHandle)
{
	OutSubmitTaskHandle = KInvalidTaskHandle;
	FRDGSlotState& State = Slots[ActiveSlot];
	if (RHI == nullptr || Pool == nullptr || !State.bActive || State.bBuildError)
	{
		return false;
	}

	// If DirectSwapchainTarget was imported, append a lightweight Present transition pass so the
	// swapchain image transitions cleanly to `Present` after all passes finish writing to it.
	// Otherwise, if PresentSource was set, transition it to `TransferSrc` for the present blit.
	if (State.DirectSwapchainTarget.IsValid())
	{
		const FRDGTextureHandle SwapHandle = State.DirectSwapchainTarget;
		if (!AddPass("RDG.DirectSwapchainPresentTransition",
			[SwapHandle](IRDGPassBuilder& Pass) -> FRDGExecuteFn
			{
				if (!Pass.ReadTexture(SwapHandle, ERHITextureState::Present))
				{
					return {};
				}
				return [](const FRDGPassContext&) {};
			},
			ERDGPassFlags::NeverCull))
		{
			return false;
		}
	}
	else if (State.PresentSource.IsValid())
	{
		const FRDGTextureHandle PresentHandle = State.PresentSource;
		if (!AddPass("RDG.PresentTransition",
			[PresentHandle](IRDGPassBuilder& Pass) -> FRDGExecuteFn
			{
				if (!Pass.ReadTexture(PresentHandle, ERHITextureState::TransferSrc))
				{
					return {};
				}
				return [](const FRDGPassContext&) {};
			},
			ERDGPassFlags::NeverCull))
		{
			return false;
		}
	}

	FRDGCompileStats Stats{};
	Stats.DeclaredPassCount = static_cast<std::uint32_t>(State.Passes.size());

	std::vector<std::uint32_t> AlivePasses;
	BuildDependenciesAndCull(State, AlivePasses);
	Stats.ExecutedPassCount = static_cast<std::uint32_t>(AlivePasses.size());
	Stats.CulledPassCount   = Stats.DeclaredPassCount - Stats.ExecutedPassCount;

	if (!AllocateTransientResources(State, AlivePasses, Stats))
	{
		return false;
	}

	DeriveBarriersAndBatches(State, AlivePasses, Stats);
	LastCompileStats = Stats;

	// Prepare per-executed-pass command-list output array (address-stable for the frame's tasks).
	const std::size_t ExecCount = AlivePasses.size();
	State.ExecutedCommandHandles.assign(ExecCount, FRHICommandListHandle{});
	State.ExecutedTaskHandles.assign(ExecCount, KInvalidTaskHandle);
	State.ExecutedPassNames.clear();
	State.ExecutedPassNames.reserve(ExecCount);

	const std::size_t   Slot          = ActiveSlot;
	const std::uint64_t Frame         = State.FrameNumber;
	const FRHIExtent2D  Extent        = State.Extent;
	const FTaskHandle   Admission     = State.AdmissionHandle;
	FRDGSlotState*      StatePtr      = &State;
	IRHI*               Rhi           = RHI;
	const FWorkerPool*  WorkerPool    = Pool;
	const std::uint32_t QueryCapacity = TimestampQueryCapacity;

	// Track which graphics pass index is the first timestamped pass (resets the slot's query pool).
	std::uint32_t GraphicsTimestampIndex = 0;

	for (std::uint32_t ExecIdx = 0; ExecIdx < ExecCount; ++ExecIdx)
	{
		FRDGPassNode& Pass = State.Passes[AlivePasses[ExecIdx]];
		State.ExecutedPassNames.push_back(Pass.Name);

		const bool          bIsAsync       = (Pass.Queue == ERHIQueueType::AsyncCompute);
		const bool          bTimestamped   = !bIsAsync && bTimestampsEnabled
			&& (GraphicsTimestampIndex < TimestampPassCapacity);
		const bool          bResetQueries  = bTimestamped && (GraphicsTimestampIndex == 0);
		const std::uint32_t StartQuery     = bTimestamped ? (2u * GraphicsTimestampIndex) : 0u;
		const std::uint32_t EndQuery       = bTimestamped ? (2u * GraphicsTimestampIndex + 1u) : 0u;
		if (bTimestamped)
		{
			++GraphicsTimestampIndex;
		}

		FRHICommandListHandle* OutSlot = &State.ExecutedCommandHandles[ExecIdx];

		// Gather upstream executed task handles so worker recording respects any CPU-side pass ordering
		// while independent passes execute completely in parallel across workers.
		std::vector<FTaskHandle> DepTasks;
		DepTasks.reserve(Pass.Dependencies.size());
		for (std::uint32_t DepPassIdx : Pass.Dependencies)
		{
			const std::uint32_t DepExecIdx = State.Passes[DepPassIdx].ExecOrder;
			if (DepExecIdx < ExecIdx && State.ExecutedTaskHandles[DepExecIdx].IsValid())
			{
				DepTasks.push_back(State.ExecutedTaskHandles[DepExecIdx]);
			}
		}

		auto ImageBarriers  = std::move(Pass.ImageBarriers);
		auto BufferBarriers = std::move(Pass.BufferBarriers);
		auto ExecuteFn      = std::move(Pass.Execute);

		const FTaskHandle TaskHandle = System.AddTask(Pass.Name,
			[StatePtr, OutSlot, Slot, Frame, Extent, Admission, Rhi, WorkerPool, bIsAsync,
				bTimestamped, bResetQueries, StartQuery, EndQuery, QueryCapacity,
				DepTasks = std::move(DepTasks),
				ImageBarriers = std::move(ImageBarriers),
				BufferBarriers = std::move(BufferBarriers),
				ExecuteFn = std::move(ExecuteFn)](FTaskBuilder& TaskBuilder) mutable
			{
				TaskBuilder.DependsOn(Admission);
				for (const FTaskHandle Dep : DepTasks)
				{
					TaskBuilder.DependsOn(Dep);
				}

				return FTaskCallable{
					[StatePtr, OutSlot, Slot, Frame, Extent, Rhi, WorkerPool, bIsAsync,
						bTimestamped, bResetQueries, StartQuery, EndQuery, QueryCapacity,
						ImageBarriers = std::move(ImageBarriers),
						BufferBarriers = std::move(BufferBarriers),
						ExecuteFn = std::move(ExecuteFn)]() mutable
					{
						IRHICommandList* CommandList = bIsAsync
							? Rhi->AcquireAsyncComputeCommandList(Slot)
							: Rhi->AcquireCommandList(Slot, WorkerPool->GetCurrentParallelSlot());
						if (CommandList == nullptr)
						{
							MAHO_LOG_ERROR("RDG",
								"AcquireCommandList failed (slot={}, async={}, worker={})", Slot,
								bIsAsync, WorkerPool->GetCurrentParallelSlot());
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

						for (const FRDGImageBarrier& Barrier : ImageBarriers)
						{
							CommandList->TransitionTexture(Barrier.Texture, Barrier.OldState, Barrier.NewState);
						}
						for (const FRDGBufferBarrier& Barrier : BufferBarriers)
						{
							CommandList->BufferBarrier(Barrier.Buffer, Barrier.OldState, Barrier.NewState);
						}

						if (ExecuteFn)
						{
							FRDGPassContext Context{ *CommandList, Extent, Slot, Frame,
								&FRDGBuilder::ResolveTexture, StatePtr, &FRDGBuilder::ResolveBuffer };
							ExecuteFn(Context);
						}

						if (bTimestamped)
						{
							CommandList->WriteTimestamp(EndQuery, true);
						}

						CommandList->End();
						*OutSlot = CommandList->GetHandle();
					} };
			});

		State.ExecutedTaskHandles[ExecIdx] = TaskHandle;
	}

	// Resolve PresentSrcTexture RHI handle (empty when DirectSwapchainTarget is active).
	const FRHITextureHandle PresentSrcTexture = (!State.DirectSwapchainTarget.IsValid()
		&& State.PresentSource.IsValid())
		? ResolveTexture(StatePtr, State.PresentSource)
		: FRHITextureHandle{};

	std::vector<FTaskHandle> AllRecordTasks = State.ExecutedTaskHandles;
	auto CompiledBatchesCopy                = State.CompiledBatches;

	OutSubmitTaskHandle = System.AddTask("RDG.SubmitFrame",
		[Rhi, Slot, StatePtr, PresentSrcTexture, Admission, TimingReadback, SubmitSucceededFlag,
			AllRecordTasks = std::move(AllRecordTasks),
			CompiledBatchesCopy = std::move(CompiledBatchesCopy)](FTaskBuilder& TaskBuilder) mutable
		{
			TaskBuilder.DependsOn(Admission);
			if (TimingReadback.IsValid())
			{
				TaskBuilder.DependsOn(TimingReadback);
			}
			for (const FTaskHandle Task : AllRecordTasks)
			{
				if (Task.IsValid())
				{
					TaskBuilder.DependsOn(Task);
				}
			}

			return [Rhi, Slot, StatePtr, PresentSrcTexture, SubmitSucceededFlag,
				CompiledBatchesCopy = std::move(CompiledBatchesCopy)]()
			{
				if (StatePtr->bRecordFailed.load(std::memory_order_acquire))
				{
					MAHO_LOG_ERROR("RDG",
						"aborting SubmitGraphBatches on slot {}: a pass failed to acquire a command list",
						Slot);
					if (SubmitSucceededFlag != nullptr)
					{
						SubmitSucceededFlag->store(false, std::memory_order_release);
					}
					return;
				}

				std::vector<std::vector<FRHICommandListHandle>> BatchHandleStorage(CompiledBatchesCopy.size());
				std::vector<FRHISubmitBatch>                    RhiBatches;
				RhiBatches.reserve(CompiledBatchesCopy.size());

				for (std::size_t B = 0; B < CompiledBatchesCopy.size(); ++B)
				{
					const FRDGCompiledBatch& Src = CompiledBatchesCopy[B];
					auto&                    Dst = BatchHandleStorage[B];
					Dst.reserve(Src.ExecPassIndices.size());
					for (const std::uint32_t ExecIdx : Src.ExecPassIndices)
					{
						if (ExecIdx < StatePtr->ExecutedCommandHandles.size())
						{
							const FRHICommandListHandle H = StatePtr->ExecutedCommandHandles[ExecIdx];
							if (H.IsValid())
							{
								Dst.push_back(H);
							}
						}
					}

					FRHISubmitBatch RhiBatch{};
					RhiBatch.Queue            = Src.Queue;
					RhiBatch.CommandLists     = Dst;
					RhiBatch.WaitBatchIndices = Src.WaitBatchIndices;
					RhiBatch.WaitBatchCount   = Src.WaitBatchCount;
					RhiBatches.push_back(RhiBatch);
				}

				const bool bOk = Rhi->SubmitGraphBatches(Slot, RhiBatches, PresentSrcTexture);
				if (SubmitSucceededFlag != nullptr)
				{
					SubmitSucceededFlag->store(bOk, std::memory_order_release);
				}
				if (!bOk)
				{
					MAHO_LOG_ERROR("RDG", "SubmitGraphBatches failed (slot={}, batches={})", Slot,
						RhiBatches.size());
				}
			};
		});

	return OutSubmitTaskHandle.IsValid();
}

// ── GPU timings & misc accessors ──────────────────────────────────────────────────────────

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
		Timing.PassName   = (PassIndex < State.LastPassNames.size()) ? State.LastPassNames[PassIndex] : std::string{};
		Timing.DurationMs = static_cast<double>(EndTicks - StartTicks) * PeriodNs * 1e-6;
		OutTimings.push_back(std::move(Timing));
	}
	return !OutTimings.empty();
}

bool FRDGBuilder::SetPresentSource(FRDGTextureHandle Handle) noexcept
{
	if (!Handle.IsValid())
	{
		Active().PresentSource = {};
		return true;
	}
	if (Active().DirectSwapchainTarget.IsValid())
	{
		MAHO_LOG_ERROR("RDG", "SetPresentSource cannot be combined with ImportSwapchainTexture on the same frame");
		return false;
	}
	if (Active().ResolveTextureNode(Handle) == nullptr)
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

FRDGTextureHandle FRDGBuilder::ImportSwapchainTexture()
{
	FRDGSlotState& State = Slots[ActiveSlot];
	if (RHI == nullptr || !State.bActive)
	{
		MAHO_LOG_ERROR("RDG", "ImportSwapchainTexture outside an open frame");
		return {};
	}
	if (State.DirectSwapchainTarget.IsValid())
	{
		return State.DirectSwapchainTarget;
	}
	if (State.PresentSource.IsValid())
	{
		MAHO_LOG_ERROR("RDG", "ImportSwapchainTexture cannot be combined with SetPresentSource on the same frame");
		return {};
	}

	// Ensure `RDG.BeginFrameSlot` has retired the previous frame on this slot before acquiring
	// the swapchain image (guarantees `ImageAvailableSemaphores[Slot]` has no pending operations
	// and avoids racing with `BeginFrameSlot`'s slot-reset housekeeping).
	if (TaskSystem != nullptr && State.AdmissionHandle.IsValid())
	{
		TaskSystem->Wait(State.AdmissionHandle);
	}

	const FRHITextureHandle SwapRHI = RHI->AcquireSwapchainTexture(ActiveSlot);
	if (!SwapRHI.IsValid())
	{
		return {};
	}

	const FRHIExtent2D SwapExtent = RHI->GetSwapchainExtent();
	const ERHIFormat   SwapFormat = RHI->GetSwapchainFormat();
	FRHITextureDesc SwapDesc{};
	SwapDesc.Width  = SwapExtent.Width;
	SwapDesc.Height = SwapExtent.Height;
	SwapDesc.Format = SwapFormat;
	SwapDesc.Usage  = ERHITextureUsage::ColorAttachment;
	SwapDesc.DebugName = "RDG.SwapchainBackbuffer";

	const FRDGTextureHandle Handle = ImportExternalTexture(
		"RDG.SwapchainBackbuffer", SwapRHI, SwapDesc, ERHITextureState::Undefined);
	if (!Handle.IsValid())
	{
		RHI->ReleaseSwapchainTexture(ActiveSlot);
		return {};
	}

	State.DirectSwapchainTarget = Handle;
	State.Extent                = SwapExtent;
	return Handle;
}

FRHIExtent2D FRDGBuilder::GetSwapchainExtent() const noexcept
{
	return Active().Extent;
}

ERHIFormat FRDGBuilder::GetSwapchainFormat() const noexcept
{
	return (RHI != nullptr) ? RHI->GetSwapchainFormat() : ERHIFormat::Unknown;
}

ERHISurfaceTransform FRDGBuilder::GetSwapchainTransform() const noexcept
{
	return (RHI != nullptr) ? RHI->GetSwapchainTransform() : ERHISurfaceTransform::Identity;
}

FRHITextureHandle FRDGBuilder::ResolveTexture(const void* UserData, FRDGTextureHandle Handle) noexcept
{
	const auto* State = static_cast<const FRDGSlotState*>(UserData);
	if (State == nullptr)
	{
		return {};
	}
	const FRDGTextureNode* Node = State->ResolveTextureNode(Handle);
	return (Node != nullptr) ? Node->RHIHandle : FRHITextureHandle{};
}

FRHIBufferHandle FRDGBuilder::ResolveBuffer(const void* UserData, FRDGBufferHandle Handle) noexcept
{
	const auto* State = static_cast<const FRDGSlotState*>(UserData);
	if (State == nullptr)
	{
		return {};
	}
	const FRDGBufferNode* Node = State->ResolveBufferNode(Handle);
	return (Node != nullptr) ? Node->RHIHandle : FRHIBufferHandle{};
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
