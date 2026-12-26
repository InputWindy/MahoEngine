// Adapted from Maho2 Render (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Two-phase compiled RDG implementation:
///   Phase 1 (`AddPass` / `CreateTransient*` / `Import*`): collects arbitrary-size frame DAG with zero
///           static pass/resource ceilings.
///   Phase 2 (`CompileAndDispatch`):
///     1. Dependency extraction + reverse reachability dead-pass culling;
///     2. Lifespan analysis + intra-frame transient memory aliasing (first-fit interval packing);
///     3. Synchronization2 image/buffer barrier derivation + WAW hazard preservation;
///     4. Multi-queue (Graphics / AsyncCompute) batch partitioning with cross-queue waits;
///     5. Parallel worker command recording on `FTaskSystem` + single `SubmitBatches`.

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

struct FScopedAsyncTaskCounter
{
	std::atomic<std::uint32_t>* Counter = nullptr;

	FScopedAsyncTaskCounter() noexcept = default;
	explicit FScopedAsyncTaskCounter(std::atomic<std::uint32_t>* InCounter) noexcept
		: Counter(InCounter)
	{
		if (Counter != nullptr)
		{
			Counter->fetch_add(1, std::memory_order_acq_rel);
		}
	}
	FScopedAsyncTaskCounter(const FScopedAsyncTaskCounter&) = delete;
	FScopedAsyncTaskCounter& operator=(const FScopedAsyncTaskCounter&) = delete;
	FScopedAsyncTaskCounter(FScopedAsyncTaskCounter&& Other) noexcept
		: Counter(Other.Counter)
	{
		Other.Counter = nullptr;
	}
	FScopedAsyncTaskCounter& operator=(FScopedAsyncTaskCounter&& Other) noexcept
	{
		if (this != &Other)
		{
			Release();
			Counter       = Other.Counter;
			Other.Counter = nullptr;
		}
		return *this;
	}
	~FScopedAsyncTaskCounter() noexcept { Release(); }

	void Release() noexcept
	{
		if (Counter != nullptr)
		{
			Counter->fetch_sub(1, std::memory_order_acq_rel);
			Counter = nullptr;
		}
	}
};

[[nodiscard]] constexpr std::uint64_t AlignUp(std::uint64_t Value, std::uint64_t Alignment) noexcept
{
	if (Alignment <= 1)
	{
		return Value;
	}
	return (Value + Alignment - 1) & ~(Alignment - 1);
}

struct FAliasingSpan
{
	std::uint64_t Begin     = 0;
	std::uint64_t End       = 0;
	std::uint32_t FirstPass = 0;
	std::uint32_t LastPass  = 0;
	std::uint32_t QueueMask = 0;
};

[[nodiscard]] constexpr std::uint32_t QueueBit(ERHIQueueType Queue) noexcept
{
	return 1u << static_cast<std::uint32_t>(Queue);
}

[[nodiscard]] constexpr bool IsSingleQueueMask(std::uint32_t Mask) noexcept
{
	return Mask != 0u && (Mask & (Mask - 1u)) == 0u;
}

[[nodiscard]] constexpr bool IsTextureWriteHazardState(ERHITextureState State) noexcept
{
	return State == ERHITextureState::StorageWrite
		|| State == ERHITextureState::ColorAttachment
		|| State == ERHITextureState::DepthStencilAttachment
		|| State == ERHITextureState::TransferDst;
}

[[nodiscard]] constexpr bool IsBufferWriteHazardState(ERHIBufferState State) noexcept
{
	return State == ERHIBufferState::StorageReadWrite
		|| State == ERHIBufferState::TransferDst;
}

/// @brief Idle frames before an unused fallback pooled texture/buffer is reclaimed.
inline constexpr std::uint64_t KPooledResourceIdleRetireFrames = 64;

[[nodiscard]] bool RangesOverlap(std::uint32_t A0, std::uint32_t A1, std::uint32_t B0,
	std::uint32_t B1) noexcept
{
	return !(A1 < B0 || B1 < A0);
}

[[nodiscard]] bool ByteRangesOverlap(std::uint64_t A0, std::uint64_t A1, std::uint64_t B0,
	std::uint64_t B1) noexcept
{
	return A0 < B1 && B0 < A1;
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

void FRDGBuilder::FPassSetup::AddCpuClaim(TUniqueFunction<void(FTaskBuilder&)> BindFn)
{
	if (BindFn)
	{
		Pass.CpuClaimBinders.push_back(std::move(BindFn));
	}
}

void FRDGBuilder::FPassSetup::DependsOnCpuTask(FTaskHandle Predecessor)
{
	if (Predecessor.IsValid())
	{
		Pass.CpuPredecessors.push_back(Predecessor);
	}
}

// ── Lifetime ───────────────────────────────────────────────────────────────────────────────

bool FRDGBuilder::Initialize(IRHI& InRHI, const FWorkerPool& InPool, std::size_t FramesInFlight)
{
	if (FramesInFlight == 0 || FramesInFlight > KMaxRDGFrameSlots) return false;
	Shutdown();
	RHI            = &InRHI;
	Pool           = &InPool;
	FrameSlotCount = FramesInFlight;
	ActiveSlot = 0;

	TimestampQueryCapacity = RHI->GetMaxTimestampQueriesPerSlot();
	TimestampPassCapacity  = TimestampQueryCapacity / 2u;
	bTimestampsEnabled     = TimestampQueryCapacity >= 2u
		&& RHI->GetTimestampPeriodNs() > 0.0
		&& TimestampPassCapacity > 0;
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
		State.Passes.clear();
		State.ExecutedCommandHandles.clear();
		State.ExecutedTaskHandles.clear();
		State.CompiledBatches.clear();
		State.BatchCursors.clear();
		State.TimedPassNames.clear();
		State.LastTimedPassNames.clear();
		State.LastTimedPassCount = 0;
		State.Extent        = FRHIExtent2D{};
		State.FrameNumber   = 0;
		State.AdmissionHandle = {};
		State.bActive       = false;
		State.bBuildError   = false;
		State.bRecordFailed.store(false, std::memory_order_relaxed);
		State.PresentSource = {};
		State.DirectSwapchainTarget = {};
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
	const std::lock_guard Lock(SnapshotMutex);
	LastGraphSnapshot = {};
	LastInspectAccesses.clear();
}

// ── Frame opening / closing ───────────────────────────────────────────────────────────────

void FRDGBuilder::BeginFrame(FTaskSystem& System, std::size_t Slot, const FRDGFrameDesc& FrameDesc,
	FTaskHandle AdmissionHandle, std::uint64_t FrameNumber)
{
	TaskSystem          = &System;
	ActiveSlot          = Slot;
	NamedTargetUserData = FrameDesc.NamedTargetUserData;
	NamedTargetResolver = FrameDesc.ResolveNamedTarget;

	FRDGSlotState& State = Slots[ActiveSlot];

	// Release previous round's aliased handles and reap aged unused fallback pooled resources.
	// (The RHI deferred-destroy quarantine guarantees GPU safety even while the previous frame's
	// GPU fence is still retiring inside `RDG.BeginFrameSlot`.)
	ReleaseSlotFrameAliasedResources(State);
	for (auto It = State.PooledTextures.begin(); It != State.PooledTextures.end();)
	{
		It->bInUse = false;
		if (RHI != nullptr && It->Handle.IsValid() && FrameNumber > It->LastUsedFrame
			&& (FrameNumber - It->LastUsedFrame) >= KPooledResourceIdleRetireFrames)
		{
			RHI->DestroyTexture(It->Handle);
			It = State.PooledTextures.erase(It);
		}
		else
		{
			++It;
		}
	}
	for (auto It = State.PooledBuffers.begin(); It != State.PooledBuffers.end();)
	{
		It->bInUse = false;
		if (RHI != nullptr && It->Handle.IsValid() && FrameNumber > It->LastUsedFrame
			&& (FrameNumber - It->LastUsedFrame) >= KPooledResourceIdleRetireFrames)
		{
			RHI->DestroyBuffer(It->Handle);
			It = State.PooledBuffers.erase(It);
		}
		else
		{
			++It;
		}
	}

	State.LastTimedPassNames = std::move(State.TimedPassNames);
	State.LastTimedPassCount = static_cast<std::uint32_t>(State.LastTimedPassNames.size());
	State.TimedPassNames.clear();

	State.FrameGeneration = ++LastGeneration;
	if (State.FrameGeneration == 0) State.FrameGeneration = ++LastGeneration;

	State.Textures.clear();
	State.Buffers.clear();
	State.Passes.clear();
	State.ExecutedCommandHandles.clear();
	State.ExecutedTaskHandles.clear();
	State.CompiledBatches.clear();

	State.Extent          = FrameDesc.SwapchainExtent;
	State.FrameNumber     = FrameNumber;
	State.AdmissionHandle = AdmissionHandle;
	PreviousOutput = FrameDesc.PreviousOutput;
	State.bAllowAsyncCompute = FrameDesc.QueuePolicy == ERDGQueuePolicy::AllowAsyncCompute
		&& RHI->GetCapabilities().bSupportsAsyncComputeBatches;
	State.bActive         = true;
	State.bBuildError     = false;
	State.bRecordFailed.store(false, std::memory_order_release);
	State.PresentSource         = FRDGTextureHandle{};
	State.DirectSwapchainTarget = FRDGTextureHandle{};
}

void FRDGBuilder::EndFrame()
{
	// Live callbacks are owned by their recording jobs. Release culled
	// captures and claim binders now, before a feature can be detached.
	Slots[ActiveSlot].bActive = false;
	Slots[ActiveSlot].Passes.clear();
}

void FRDGBuilder::DiscardOpenFrame()
{
	FRDGSlotState& State = Slots[ActiveSlot];
	State.bActive = false;
	// CPU-claim binding or another late compile step can fail after some
	// recording jobs have been published. They still refer to this slot.
	for (const auto Handle : State.ExecutedTaskHandles)
	{
		if (Handle.IsValid()) TaskSystem->Wait(Handle);
	}
	if (State.DirectSwapchainTarget.IsValid() && RHI != nullptr)
	{
		RHI->ReleaseSwapchainTexture(ActiveSlot);
		State.DirectSwapchainTarget = FRDGTextureHandle{};
	}
	ReleaseSlotFrameAliasedResources(State);
	for (FRDGPooledTexture& Entry : State.PooledTextures)
	{
		Entry.bInUse = false;
	}
	for (FRDGPooledBuffer& Entry : State.PooledBuffers)
	{
		Entry.bInUse = false;
	}
	State.Passes.clear();
}

// ── Named persistent targets & external imports ───────────────────────────────────────────

FRDGTextureHandle FRDGBuilder::ImportRenderTarget(std::string_view Name, ERHITextureState InitialState)
{
	FRDGSlotState& State = Slots[ActiveSlot];
	if (RHI == nullptr || !State.bActive)
	{
		MAHO_LOG_ERROR("RDG", "ImportRenderTarget('{}') outside an open frame", Name);
		return {};
	}

	FRDGNamedTarget Resolved{};
	const auto Found = std::find_if(State.Textures.begin(), State.Textures.end(),
		[Name](const auto& Node) { return Node.bNamedTarget && Node.Name == Name; });
	if (Found != State.Textures.end())
	{
		Resolved = { Found->RHIHandle, Found->Desc };
	}
	else if (!NamedTargetResolver || !NamedTargetResolver(NamedTargetUserData, Name, Resolved))
	{
		return {};
	}

	const auto Handle = ImportExternalTexture(Name, Resolved.Texture, Resolved.Desc, InitialState);
	if (Handle.IsValid())
	{
		auto& Node = State.Textures[Handle.Index];
		if (!Node.bNamedTarget)
		{
			Node.Name = Name;
			Node.bNamedTarget = true;
		}
	}
	return Handle;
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
			auto& Node = State.Textures[Index];
			if (!SameTextureDesc(Node.Desc, Desc)
				|| (InitialState != ERHITextureState::Undefined && Node.InitialState != ERHITextureState::Undefined
					&& InitialState != Node.InitialState))
			{
				State.bBuildError = true;
				return {};
			}
			if (InitialState != ERHITextureState::Undefined)
			{
				Node.InitialState  = InitialState;
				Node.TrackedState  = InitialState;
				Node.bLastWasWrite = IsTextureWriteHazardState(InitialState);
			}
			return FRDGTextureHandle{ Index, State.FrameGeneration };
		}
	}

	FRDGTextureNode Node{};
	Node.Name           = std::string(Name);
	Node.RHIHandle      = Texture;
	Node.Desc           = Desc;
	Node.Desc.DebugName = {};
	Node.InitialState   = InitialState;
	Node.TrackedState   = InitialState;
	Node.bLastWasWrite  = IsTextureWriteHazardState(InitialState);
	Node.bExternal      = true;
	Node.bNamedTarget   = false;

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
			auto& Node = State.Buffers[Index];
			if (!SameBufferDesc(Node.Desc, Desc)
				|| (InitialState != ERHIBufferState::Undefined && Node.InitialState != ERHIBufferState::Undefined
					&& InitialState != Node.InitialState))
			{
				State.bBuildError = true;
				return {};
			}
			if (InitialState != ERHIBufferState::Undefined)
			{
				Node.InitialState  = InitialState;
				Node.TrackedState  = InitialState;
				Node.bLastWasWrite = IsBufferWriteHazardState(InitialState);
			}
			return FRDGBufferHandle{ Index, State.FrameGeneration };
		}
	}

	FRDGBufferNode Node{};
	Node.Name           = std::string(Name);
	Node.RHIHandle      = Buffer;
	Node.Desc           = Desc;
	Node.Desc.DebugName = {};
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

bool SameTextureDesc(const FRHITextureDesc& Lhs, const FRHITextureDesc& Rhs) noexcept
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

	if (bInSetup)
	{
		State.bBuildError = true;
		return false;
	}
	struct FSetupGuard
	{
		bool& Active;
		~FSetupGuard() { Active = false; }
	} Guard{ bInSetup };
	bInSetup = true;
	try
	{
		if (SetupFn && !State.bBuildError)
		{
			FRDGPassNode Node{};
			Node.Name  = Name;
			Node.Flags = Flags;
			FPassSetup SetupView(State, Node);
			Node.Execute = SetupFn(SetupView);
			if (!State.bActive) return false;
			if (!SetupView.HasError() && !State.bBuildError)
			{
				// Preserve both sources of requested flags for inspection. Queue records the actual choice.
				if (State.bAllowAsyncCompute && HasFlag(Node.Flags, ERDGPassFlags::AsyncCompute))
				{
					Node.Queue = ERHIQueueType::AsyncCompute;
				}
				State.Passes.push_back(std::move(Node));
				return true;
			}
		}
	}
	catch (...)
	{
		// No partial graph is allowed to reach the recorder after setup failed.
	}
	State.bBuildError = true;
	return false;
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

	// Walk declarations backwards once. Read-only / side-effect passes, external writes
	// and the present output are observable. Writes can be partial, so a live write
	// retains its earlier writers, but never forces a dead reader to run.
	std::vector<bool> NeedTexture(State.Textures.size());
	std::vector<bool> NeedBuffer(State.Buffers.size());
	if (State.PresentSource.IsValid()) NeedTexture[State.PresentSource.Index] = true;
	for (std::size_t Index = PassCount; Index > 0; --Index)
	{
		auto& Pass = State.Passes[Index - 1];
		bool bLive = HasFlag(Pass.Flags, ERDGPassFlags::NeverCull);
		bool bWrites = false;
		const auto CheckWrites = [&](const auto& Accesses, const auto& Nodes, const auto& Needed)
		{
			for (const auto& Access : Accesses)
			{
				if (!Access.bIsWrite) continue;
				bWrites = true;
				if (Needed[Access.ResourceIndex] || Nodes[Access.ResourceIndex].bExternal)
				{
					bLive = true;
					break;
				}
			}
		};
		if (!bLive) CheckWrites(Pass.TextureAccesses, State.Textures, NeedTexture);
		if (!bLive) CheckWrites(Pass.BufferAccesses, State.Buffers, NeedBuffer);
		Pass.bAlive = bLive || !bWrites;
		if (!Pass.bAlive) continue;
		for (const auto& Access : Pass.TextureAccesses) NeedTexture[Access.ResourceIndex] = true;
		for (const auto& Access : Pass.BufferAccesses) NeedBuffer[Access.ResourceIndex] = true;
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

	// Pass 2: Build full execution-order `Dependencies` (RAW + WAW + WAR) strictly over live passes
	// so cross-queue batching & aliasing analysis never see culled passes.
	std::vector<std::uint32_t> LastTexWriter(State.Textures.size(), UINT32_MAX);
	std::vector<std::uint32_t> LastBufWriter(State.Buffers.size(), UINT32_MAX);
	std::vector<std::vector<std::uint32_t>> LastTexReaders(State.Textures.size());
	std::vector<std::vector<std::uint32_t>> LastBufReaders(State.Buffers.size());

	for (FRDGTextureNode& Tex : State.Textures)
	{
		Tex.TrackedState = Tex.InitialState;
	}

	// Deduplicate incoming edges without searching every predecessor again.
	// A layout transition can order access, but never initializes an output.
	bool bBlitReady = !State.PresentSource.IsValid()
		|| State.Textures[State.PresentSource.Index].InitialState != ERHITextureState::Undefined;
	std::vector<std::uint32_t> LastConsumer(PassCount, UINT32_MAX);
	for (const std::uint32_t PassIdx : OutAlivePasses)
	{
		FRDGPassNode& Pass = State.Passes[PassIdx];
		const auto DependOn = [&](std::uint32_t Prior)
		{
			if (Prior != UINT32_MAX && Prior != PassIdx && LastConsumer[Prior] != PassIdx)
			{
				Pass.Dependencies.push_back(Prior);
				LastConsumer[Prior] = PassIdx;
			}
		};
		const auto Track = [&](std::uint32_t& Writer, std::vector<std::uint32_t>& Readers, bool bWrite)
		{
			DependOn(Writer);
			if (bWrite)
			{
				for (const std::uint32_t Reader : Readers)
				{
					DependOn(Reader);
				}
				Writer = PassIdx;
				Readers.clear();
			}
			else if (Readers.empty() || Readers.back() != PassIdx)
			{
				Readers.push_back(PassIdx);
			}
		};

		for (const FRDGTextureAccess& Acc : Pass.TextureAccesses)
		{
			if (Acc.ResourceIndex >= State.Textures.size())
			{
				continue;
			}
			// A layout transition writes the image, even on a read-only pass. It must
			// join all prior readers. Later readers wait for that transition but remain
			// independent of each other until the next layout change or content write.
			if (!bBlitReady && Acc.ResourceIndex == State.PresentSource.Index)
			{
				if (!Acc.bIsWrite)
				{
					State.bBuildError = true;
					return;
				}
				bBlitReady = true;
			}
			auto& Layout = State.Textures[Acc.ResourceIndex].TrackedState;
			if (State.DirectSwapchainTarget.IsValid() && Acc.ResourceIndex == State.DirectSwapchainTarget.Index
				&& (Pass.Queue != ERHIQueueType::Graphics || (Layout == ERHITextureState::Undefined
					&& (!Acc.bIsWrite || Acc.DesiredState != ERHITextureState::ColorAttachment))))
			{
				State.bBuildError = true;
				return;
			}
			const bool bTransition = Acc.DesiredState != ERHITextureState::Undefined && Layout != Acc.DesiredState;
			if (bTransition)
			{
				Layout = Acc.DesiredState;
			}
			Track(LastTexWriter[Acc.ResourceIndex], LastTexReaders[Acc.ResourceIndex], Acc.bIsWrite || bTransition);
		}
		for (const FRDGBufferAccess& Acc : Pass.BufferAccesses)
		{
			if (Acc.ResourceIndex < State.Buffers.size())
			{
				Track(LastBufWriter[Acc.ResourceIndex], LastBufReaders[Acc.ResourceIndex], Acc.bIsWrite);
			}
		}
	}
}

// ── Phase 2 compilation: lifespan analysis & intra-frame transient memory aliasing ───────

bool FRDGBuilder::AllocateTransientResources(FRDGSlotState& State,
	std::span<const std::uint32_t> AlivePasses, FRDGCompileStats& OutStats)
{
	// Reset lifespans & queue masks
	for (FRDGTextureNode& Tex : State.Textures)
	{
		Tex.FirstPass             = UINT32_MAX;
		Tex.LastPass              = 0;
		Tex.QueueMask             = 0;
		Tex.bAliased              = false;
		Tex.bNeedsAliasingBarrier = false;
	}
	for (FRDGBufferNode& Buf : State.Buffers)
	{
		Buf.FirstPass             = UINT32_MAX;
		Buf.LastPass              = 0;
		Buf.QueueMask             = 0;
		Buf.bAliased              = false;
		Buf.bNeedsAliasingBarrier = false;
	}

	const std::uint32_t AliveCount = static_cast<std::uint32_t>(AlivePasses.size());
	for (std::uint32_t ExecIdx = 0; ExecIdx < AliveCount; ++ExecIdx)
	{
		const FRDGPassNode& Pass = State.Passes[AlivePasses[ExecIdx]];
		const std::uint32_t QBit = QueueBit(Pass.Queue);
		for (const FRDGTextureAccess& Acc : Pass.TextureAccesses)
		{
			FRDGTextureNode& Tex = State.Textures[Acc.ResourceIndex];
			Tex.FirstPass = (std::min)(Tex.FirstPass, ExecIdx);
			Tex.LastPass  = (std::max)(Tex.LastPass, ExecIdx);
			Tex.QueueMask |= QBit;
		}
		for (const FRDGBufferAccess& Acc : Pass.BufferAccesses)
		{
			FRDGBufferNode& Buf = State.Buffers[Acc.ResourceIndex];
			Buf.FirstPass = (std::min)(Buf.FirstPass, ExecIdx);
			Buf.LastPass  = (std::max)(Buf.LastPass, ExecIdx);
			Buf.QueueMask |= QBit;
		}
	}
	// PresentSource stays alive through the end of the frame (present blit on Graphics queue).
	if (State.PresentSource.IsValid() && State.PresentSource.Index < State.Textures.size())
	{
		FRDGTextureNode& Pres = State.Textures[State.PresentSource.Index];
		if (Pres.FirstPass != UINT32_MAX)
		{
			Pres.LastPass = AliveCount;
			Pres.QueueMask |= QueueBit(ERHIQueueType::Graphics);
		}
	}

	// Collect all live transient resources that are eligible for aliasing (device-local GPU memory).
	struct FAliasItem
	{
		bool          bIsBuffer      = false;
		std::uint32_t Index          = 0;
		std::uint32_t FirstPass      = 0;
		std::uint32_t LastPass       = 0;
		std::uint32_t QueueMask      = 0;
		std::uint64_t SizeBytes      = 0;
		std::uint64_t Alignment      = 256;
		std::uint32_t MemoryTypeBits = 0;
		std::uint64_t Offset         = 0;
		std::uint32_t HeapSlot       = UINT32_MAX;
		bool          bOverlappedPrior = false;
	};

	std::vector<FAliasItem>    AliasCandidates;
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
				false, Idx, Tex.FirstPass, Tex.LastPass, Tex.QueueMask,
				Reqs.SizeBytes, Reqs.Alignment, Reqs.MemoryTypeBits, 0, UINT32_MAX, false });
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
					true, Idx, Buf.FirstPass, Buf.LastPass, Buf.QueueMask,
					Reqs.SizeBytes, Reqs.Alignment, Reqs.MemoryTypeBits, 0, UINT32_MAX, false });
				continue;
			}
		}
		PooledBufCandidates.push_back(Idx);
	}

	// Group alias candidates into compatible memory-type buckets (keeping buffers and optimal images in
	// separate heaps to avoid `bufferImageGranularity` page-aliasing hazards), pack each bucket with
	// first-fit interval overlap check, and grow per-slot heaps on demand.
	struct FHeapPlan
	{
		bool                       bIsBufferHeap  = false;
		std::uint32_t              MemoryTypeBits = 0;
		std::uint64_t              RequiredBytes  = 0;
		std::vector<FAliasingSpan> PlacedSpans;
		std::vector<std::size_t>   ItemIndices;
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

		// Collect byte ranges that cannot be aliased with `Item`:
		//   1. Any resource whose `[FirstPass, LastPass]` interval overlaps `Item`;
		//   2. Any resource on a different or multi-queue mask — because `Graphics` and `AsyncCompute`
		//      execute concurrently on the GPU, linear `ExecIdx` separation does NOT prove GPU temporal
		//      separation across queues. Restricting memory aliasing to pairs strictly on the SAME
		//      single queue guarantees execution order with a single queue aliasing barrier.
		const bool bItemSingleQueue = IsSingleQueueMask(Item.QueueMask);
		std::vector<std::pair<std::uint64_t, std::uint64_t>> Blocked;
		for (const FAliasingSpan& Span : Plan.PlacedSpans)
		{
			const bool bSameSingleQueue = bItemSingleQueue && (Span.QueueMask == Item.QueueMask);
			if (!bSameSingleQueue || RangesOverlap(Item.FirstPass, Item.LastPass, Span.FirstPass, Span.LastPass))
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
		Plan.PlacedSpans.push_back(FAliasingSpan{
			CandidateOffset, EndOffset, Item.FirstPass, Item.LastPass, Item.QueueMask });
		Plan.RequiredBytes = (std::max)(Plan.RequiredBytes, EndOffset);
		Plan.ItemIndices.push_back(ItemIdx);
	}

	// Mark any aliased resource whose byte range overlaps an earlier-lifetime resource in the same
	// heap so `DeriveBarriersAndBatches` emits a memory aliasing barrier before its
	// first use.
	for (const FHeapPlan& Plan : Plans)
	{
		for (const std::size_t IdxA : Plan.ItemIndices)
		{
			FAliasItem& Later = AliasCandidates[IdxA];
			const std::uint64_t LaterBegin = Later.Offset;
			const std::uint64_t LaterEnd   = Later.Offset + Later.SizeBytes;
			for (const std::size_t IdxB : Plan.ItemIndices)
			{
				if (IdxA == IdxB)
				{
					continue;
				}
				const FAliasItem& Earlier = AliasCandidates[IdxB];
				if (Earlier.LastPass < Later.FirstPass
					&& ByteRangesOverlap(Earlier.Offset, Earlier.Offset + Earlier.SizeBytes,
						LaterBegin, LaterEnd))
				{
					Later.bOverlappedPrior = true;
					break;
				}
			}
		}
	}

	// Ensure per-slot persistent heaps cover every plan (reuse existing heaps across frames!).
	// Verify compatibility against the heap's ACTUAL allocated memory type bit (`1u << memoryType`),
	// not just the original requested `MemoryTypeBits` superset.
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
			&& HeapSlot.ActualMemoryTypeMask != 0u
			&& (Plan.MemoryTypeBits & HeapSlot.ActualMemoryTypeMask) != 0u;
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
				MAHO_LOG_ERROR("RDG", "failed to create aliasing heap ({} bytes)", AllocSize);
				State.bBuildError = true;
				return false;
			}
			HeapSlot.CapacityBytes        = AllocSize;
			HeapSlot.ActualMemoryTypeMask = RHI->GetAliasingHeapMemoryTypeMask(HeapSlot.Handle);
		}
		OutStats.AliasedHeapBytes += Plan.RequiredBytes;

		// Create placed texture / buffer handles bound into this heap at their packed offsets.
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
				Buf.bAliased              = true;
				Buf.bNeedsAliasingBarrier = Item.bOverlappedPrior;
				Buf.HeapOffset            = Item.Offset;
				Buf.HeapIndex             = static_cast<std::uint32_t>(PlanIdx);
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
				Tex.bAliased              = true;
				Tex.bNeedsAliasingBarrier = Item.bOverlappedPrior;
				Tex.HeapOffset            = Item.Offset;
				Tex.HeapIndex             = static_cast<std::uint32_t>(PlanIdx);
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

	// Fallback pooled allocations (e.g. CpuToGpu / GpuToCpu transient buffers & TBDR Transient attachments).
	for (const std::uint32_t Idx : PooledTexCandidates)
	{
		FRDGTextureNode& Tex = State.Textures[Idx];
		for (FRDGPooledTexture& Entry : State.PooledTextures)
		{
			if (!Entry.bInUse && Entry.Handle.IsValid() && SameTextureDesc(Entry.Desc, Tex.Desc))
			{
				Entry.bInUse        = true;
				Entry.LastUsedFrame = State.FrameNumber;
				Tex.RHIHandle       = Entry.Handle;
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
			State.PooledTextures.push_back(
				FRDGPooledTexture{ Tex.RHIHandle, Tex.Desc, State.FrameNumber, true });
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
				Entry.bInUse        = true;
				Entry.LastUsedFrame = State.FrameNumber;
				Buf.RHIHandle       = Entry.Handle;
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
			State.PooledBuffers.push_back(
				FRDGPooledBuffer{ Buf.RHIHandle, Buf.Desc, State.FrameNumber, true });
			++TransientBufferCreates;
		}
	}

	return true;
}

// ── Phase 2 compilation: barrier derivation & multi-queue batching ─────────────────────────

void FRDGBuilder::DeriveBarriersAndBatches(FRDGSlotState& State,
	std::span<const std::uint32_t> AlivePasses, FRDGCompileStats& OutStats)
{
	// An image has one layout across queues. Buffer accesses and same-state
	// hazards, however, need the history on the queue recording the barrier.
	// A concurrent read elsewhere cannot replace that local source scope.
	// Keep graphics history in the nodes and pack async history and a stamp
	// for coalescing read + write declarations into a single scratch array.
	struct FLocalAccess
	{
		std::uint32_t  BarrierPass = UINT32_MAX;
		ERHIBufferState AsyncBufferState = ERHIBufferState::Undefined;
		bool            bAsyncWrite = false;
	};
	std::vector<FLocalAccess> History(State.Textures.size() + State.Buffers.size());
	std::size_t Index = 0;
	for (FRDGTextureNode& Tex : State.Textures)
	{
		Tex.TrackedState  = Tex.InitialState;
		Tex.bLastWasWrite = IsTextureWriteHazardState(Tex.InitialState);
		History[Index++].bAsyncWrite = Tex.bLastWasWrite;
	}
	for (FRDGBufferNode& Buf : State.Buffers)
	{
		Buf.TrackedState  = Buf.InitialState;
		Buf.bLastWasWrite = IsBufferWriteHazardState(Buf.InitialState);
		History[Index].AsyncBufferState = Buf.InitialState;
		History[Index++].bAsyncWrite = Buf.bLastWasWrite;
	}

	State.CompiledBatches.clear();
	State.BatchCursors.clear();
	// Track the latest batch index already waited on per queue so consecutive passes on the same
	// queue don't re-wait older batches or silently drop waits beyond 4 entries.
	// A queue may keep appending independent passes until the other queue
	// consumes its signal, or it needs a new wait of its own.
	std::array<std::uint32_t, 2> OpenBatches{ UINT32_MAX, UINT32_MAX };
	std::array<std::uint32_t, 2> QueueMaxWaitedOtherBatch{
		FRHISubmitBatch::KInvalidBatchIndex, FRHISubmitBatch::KInvalidBatchIndex };

	for (std::uint32_t ExecIdx = 0; ExecIdx < AlivePasses.size(); ++ExecIdx)
	{
		FRDGPassNode& Pass = State.Passes[AlivePasses[ExecIdx]];
		Pass.ImageBarriers.clear();
		Pass.BufferBarriers.clear();
		Pass.bNeedsAliasingBarrier = false;
		const bool bAsync = Pass.Queue == ERHIQueueType::AsyncCompute;

		for (const FRDGTextureAccess& Acc : Pass.TextureAccesses)
		{
			FRDGTextureNode& Tex = State.Textures[Acc.ResourceIndex];
			if (!Tex.RHIHandle.IsValid())
			{
				continue;
			}
			if (Tex.bNeedsAliasingBarrier && Tex.FirstPass == ExecIdx)
			{
				Pass.bNeedsAliasingBarrier = true;
				Tex.bNeedsAliasingBarrier  = false;
			}
			auto& Local = History[Acc.ResourceIndex];
			bool& LastWrite = bAsync ? Local.bAsyncWrite : Tex.bLastWasWrite;
			if (Acc.DesiredState == ERHITextureState::Undefined)
			{
				LastWrite = Acc.bIsWrite;
				continue;
			}

			const bool bAlreadyBarriered = Local.BarrierPass == ExecIdx;
			const bool bSameState = (Tex.TrackedState == Acc.DesiredState);
			// Consecutive accesses in the same writable layout (`StorageWrite`, `ColorAttachment`,
			// `DepthStencilAttachment`, `TransferDst`) require a memory barrier whenever a write is
			// involved (WAW / RAW / WAR across separate render/compute/transfer passes).
			const bool bNeedsSameStateHazard = bSameState
				&& IsTextureWriteHazardState(Acc.DesiredState)
				&& (Acc.bIsWrite || LastWrite);
			if (!bSameState || (bNeedsSameStateHazard && !bAlreadyBarriered))
			{
				Pass.ImageBarriers.push_back(FRDGImageBarrier{
					Tex.RHIHandle, Tex.TrackedState, Acc.DesiredState });
				Tex.TrackedState = Acc.DesiredState;
				Local.BarrierPass = ExecIdx;
			}
			LastWrite = Acc.bIsWrite || (bAlreadyBarriered && LastWrite);
		}

		for (const FRDGBufferAccess& Acc : Pass.BufferAccesses)
		{
			FRDGBufferNode& Buf = State.Buffers[Acc.ResourceIndex];
			if (!Buf.RHIHandle.IsValid())
			{
				continue;
			}
			if (Buf.bNeedsAliasingBarrier && Buf.FirstPass == ExecIdx)
			{
				Pass.bNeedsAliasingBarrier = true;
				Buf.bNeedsAliasingBarrier  = false;
			}
			auto& Local = History[State.Textures.size() + Acc.ResourceIndex];
			bool& LastWrite = bAsync ? Local.bAsyncWrite : Buf.bLastWasWrite;
			if (Acc.DesiredState == ERHIBufferState::Undefined)
			{
				LastWrite = Acc.bIsWrite;
				continue;
			}

			const bool bAlreadyBarriered = Local.BarrierPass == ExecIdx;
			auto& TrackedState = bAsync ? Local.AsyncBufferState : Buf.TrackedState;
			const bool bSameState = (TrackedState == Acc.DesiredState);
			const bool bNeedsSameStateHazard = bSameState
				&& IsBufferWriteHazardState(Acc.DesiredState)
				&& (Acc.bIsWrite || LastWrite);
			if (!bSameState || (bNeedsSameStateHazard && !bAlreadyBarriered))
			{
				Pass.BufferBarriers.push_back(FRDGBufferBarrier{
					Buf.RHIHandle, TrackedState, Acc.DesiredState });
				TrackedState = Acc.DesiredState;
				Local.BarrierPass = ExecIdx;
			}
			LastWrite = Acc.bIsWrite || (bAlreadyBarriered && LastWrite);
		}

		if (bAsync)
		{
			++OutStats.AsyncComputePassCount;
		}

		// One ordered stream per queue. The latest required completion covers all earlier
		// dependencies on the same producer queue.
		const std::size_t SelfQueueIdx = static_cast<std::size_t>(Pass.Queue);
		std::uint32_t     RequiredOtherBatch = FRHISubmitBatch::KInvalidBatchIndex;
		for (const std::uint32_t DepPassIdx : Pass.Dependencies)
		{
			const FRDGPassNode& DepPass = State.Passes[DepPassIdx];
			if (!DepPass.bAlive || DepPass.BatchIndex == UINT32_MAX)
			{
				continue;
			}
			if (DepPass.Queue != Pass.Queue)
			{
				if (RequiredOtherBatch == FRHISubmitBatch::KInvalidBatchIndex
					|| DepPass.BatchIndex > RequiredOtherBatch)
				{
					RequiredOtherBatch = DepPass.BatchIndex;
				}
			}
		}

		const std::uint32_t AlreadyWaited = QueueMaxWaitedOtherBatch[SelfQueueIdx];
		const bool bHasNewCrossWait = (RequiredOtherBatch != FRHISubmitBatch::KInvalidBatchIndex)
			&& (AlreadyWaited == FRHISubmitBatch::KInvalidBatchIndex
				|| RequiredOtherBatch > AlreadyWaited);

		auto& Tail = OpenBatches[SelfQueueIdx];
		if (Tail == UINT32_MAX || bHasNewCrossWait)
		{
			FRHISubmitBatch Batch{};
			Batch.Queue = Pass.Queue;
			if (bHasNewCrossWait)
			{
				Batch.WaitBatchIndex                   = RequiredOtherBatch;
				QueueMaxWaitedOtherBatch[SelfQueueIdx] = RequiredOtherBatch;
				auto& ProducerTail = OpenBatches[1 - SelfQueueIdx];
				if (ProducerTail == RequiredOtherBatch)
				{
					ProducerTail = UINT32_MAX;
				}
			}
			Tail = static_cast<std::uint32_t>(State.CompiledBatches.size());
			State.CompiledBatches.push_back(Batch);
			State.BatchCursors.push_back(0);
		}
		Pass.BatchIndex = Tail;
		++State.BatchCursors[Tail];
	}

	OutStats.SubmitBatchCount = static_cast<std::uint32_t>(State.CompiledBatches.size());
}

// ── Phase 2 compilation & parallel worker dispatch ─────────────────────────────────────────

bool FRDGBuilder::CompileAndDispatch(FTaskSystem& System, FTaskHandle TimingReadback, FTaskHandle PreviousSubmit,
	std::atomic<bool>* SubmitSucceededFlag, std::atomic<std::uint32_t>* PendingAsyncCounter,
	FTaskHandle& OutSubmitTaskHandle)
{
	OutSubmitTaskHandle = KInvalidTaskHandle;
	FRDGSlotState& State = Slots[ActiveSlot];
	if (RHI == nullptr || Pool == nullptr || !State.bActive || State.bBuildError)
	{
		return false;
	}

	const bool bDirect = State.DirectSwapchainTarget.IsValid();
	const auto Present = bDirect ? State.DirectSwapchainTarget : State.PresentSource;
	if (Present.IsValid())
	{
		const auto Desired = bDirect ? ERHITextureState::Present : ERHITextureState::TransferSrc;
		if (!AddPass(bDirect ? "RDG.DirectSwapchainPresentTransition" : "RDG.PresentTransition",
			[Present, Desired](IRDGPassBuilder& Pass) -> FRDGExecuteFn
			{
				(void)Pass.ReadTexture(Present, Desired);
				return [](const FRDGPassContext&) {};
			}, ERDGPassFlags::NeverCull)) return false;
	}

	State.bActive = false; // No additional declarations during CPU claim callbacks.
	FRDGCompileStats Stats{};
	Stats.DeclaredPassCount = static_cast<std::uint32_t>(State.Passes.size());

	std::vector<std::uint32_t> AlivePasses;
	BuildDependenciesAndCull(State, AlivePasses);
	if (State.bBuildError) return false;
	Stats.ExecutedPassCount = static_cast<std::uint32_t>(AlivePasses.size());
	Stats.CulledPassCount   = Stats.DeclaredPassCount - Stats.ExecutedPassCount;

	if (!AllocateTransientResources(State, AlivePasses, Stats))
	{
		return false;
	}

	DeriveBarriersAndBatches(State, AlivePasses, Stats);
	if (Present.IsValid())
	{
		// The final transition is a live graphics pass. Name its exact batch so
		// no queue backend needs to infer an output from acquired resources.
		const auto BatchIndex = State.Passes.back().BatchIndex;
		const auto Texture = ResolveTexture(&State, Present);
		if (BatchIndex >= State.CompiledBatches.size() || !Texture.IsValid()) return false;
		State.CompiledBatches[BatchIndex].Present = {
			bDirect ? ERHIPresentMode::Direct : ERHIPresentMode::Blit, Texture };
	}

	// Retain resource indices. Expand access names only if inspection is requested.
	FRDGGraphInspectSnapshot Snap{};
	std::vector<FInspectAccess> Accesses;
	Accesses.reserve(State.Passes.size());
	Snap.FrameNumber = State.FrameNumber;
	Snap.Slot        = ActiveSlot;
	Snap.Extent      = State.Extent;
	Snap.Stats       = Stats;
	Snap.Passes.reserve(State.Passes.size());
	for (std::uint32_t PIdx = 0; PIdx < State.Passes.size(); ++PIdx)
	{
		auto& P = State.Passes[PIdx];
		FRDGPassInspectInfo Info{};
		Info.Name                  = P.Name;
		Info.DeclaredIndex         = PIdx;
		Info.ExecOrder             = P.ExecOrder;
		Info.BatchIndex            = P.BatchIndex;
		Info.Queue                 = P.Queue;
		Info.Flags                 = P.Flags;
		Info.bAlive                = P.bAlive;
		Info.bNeedsAliasingBarrier = P.bNeedsAliasingBarrier;
		Info.ImageBarrierCount     = static_cast<std::uint32_t>(P.ImageBarriers.size());
		Info.BufferBarrierCount    = static_cast<std::uint32_t>(P.BufferBarriers.size());
		Info.Dependencies          = std::move(P.Dependencies);
		for (const auto& Acc : P.TextureAccesses)
		{
			Accesses.push_back({PIdx, Acc.ResourceIndex, Acc.bIsWrite});
		}
		for (const auto& Acc : P.BufferAccesses)
		{
			Accesses.push_back({PIdx, State.Textures.size() + Acc.ResourceIndex, Acc.bIsWrite});
		}
		Snap.Passes.push_back(std::move(Info));
	}
	Snap.Resources.reserve(State.Textures.size() + State.Buffers.size());
	for (const FRDGTextureNode& T : State.Textures)
	{
		FRDGResourceInspectInfo Info{};
		Info.Name       = T.Name;
		Info.bIsTexture = true;
		Info.bExternal  = T.bExternal;
		Info.bAliased   = T.bAliased;
		Info.Width      = T.Desc.Width;
		Info.Height     = T.Desc.Height;
		Info.Format     = T.Desc.Format;
		Info.SizeBytes  = T.MemoryBytes;
		Info.FirstPass  = T.FirstPass;
		Info.LastPass   = T.LastPass;
		Info.HeapIndex  = T.HeapIndex;
		Info.HeapOffset = T.HeapOffset;
		Snap.Resources.push_back(std::move(Info));
	}
	for (const FRDGBufferNode& B : State.Buffers)
	{
		FRDGResourceInspectInfo Info{};
		Info.Name       = B.Name;
		Info.bIsTexture = false;
		Info.bExternal  = B.bExternal;
		Info.bAliased   = B.bAliased;
		Info.SizeBytes  = (B.MemoryBytes > 0) ? B.MemoryBytes : B.Desc.SizeBytes;
		Info.FirstPass  = B.FirstPass;
		Info.LastPass   = B.LastPass;
		Info.HeapIndex  = B.HeapIndex;
		Info.HeapOffset = B.HeapOffset;
		Snap.Resources.push_back(std::move(Info));
	}

	// Prepare per-executed-pass command-list output array (address-stable for the frame's tasks).
	const std::size_t ExecCount = AlivePasses.size();
	// Record straight into the final contiguous batch spans. Each pass owns a distinct
	// handle, and the slot remains intact until its submit task has completed.
	State.ExecutedCommandHandles.assign(ExecCount, FRHICommandListHandle{});
	std::size_t Offset = 0;
	for (std::size_t Batch = 0; Batch < State.CompiledBatches.size(); ++Batch)
	{
		const auto Count = State.BatchCursors[Batch];
		State.BatchCursors[Batch] = Offset;
		State.CompiledBatches[Batch].CommandLists =
			std::span<const FRHICommandListHandle>(State.ExecutedCommandHandles).subspan(Offset, Count);
		Offset += Count;
	}
	State.ExecutedTaskHandles.assign(ExecCount, KInvalidTaskHandle);
	State.TimedPassNames.clear();
	State.TimedPassNames.reserve(ExecCount);

	const std::size_t   Slot          = ActiveSlot;
	const std::uint64_t Frame         = State.FrameNumber;
	const FRHIExtent2D  Extent        = State.Extent;
	const FTaskHandle   Admission     = State.AdmissionHandle;
	FRDGSlotState*      StatePtr      = &State;
	IRHI*               Rhi           = RHI;
	const FWorkerPool*  WorkerPool    = Pool;
	const std::uint32_t QueryCapacity = TimestampQueryCapacity;

	// Track which graphics pass index is the first timestamped pass (resets the slot's query pool).
	// Only passes that actually write timestamps are appended to `State.TimedPassNames`, keeping
	// pass names 1:1 aligned with `GraphicsTimestampIndex` even when AsyncCompute passes exist.
	std::uint32_t GraphicsTimestampIndex = 0;

	for (std::uint32_t ExecIdx = 0; ExecIdx < ExecCount; ++ExecIdx)
	{
		FRDGPassNode& Pass = State.Passes[AlivePasses[ExecIdx]];

		const bool          bIsAsync       = (Pass.Queue == ERHIQueueType::AsyncCompute);
		const bool          bTimestamped   = !bIsAsync && bTimestampsEnabled
			&& (GraphicsTimestampIndex < TimestampPassCapacity);
		const bool          bResetQueries  = bTimestamped && (GraphicsTimestampIndex == 0);
		const std::uint32_t StartQuery     = bTimestamped ? (2u * GraphicsTimestampIndex) : 0u;
		const std::uint32_t EndQuery       = bTimestamped ? (2u * GraphicsTimestampIndex + 1u) : 0u;
		if (bTimestamped)
		{
			State.TimedPassNames.push_back(Pass.Name);
			++GraphicsTimestampIndex;
		}

		FRHICommandListHandle* OutSlot = &State.ExecutedCommandHandles[State.BatchCursors[Pass.BatchIndex]++];

		// GPU dependencies are enforced by barriers & queue submission order, NOT by serializing CPU
		// command recording! Every live pass records into its own isolated per-(Slot, Worker) command
		// buffer in parallel across worker threads, constrained only by `Admission` and any explicit
		// CPU claims/predecessors declared via `IRDGPassBuilder`.
		const bool bNeedsAliasingBarrier = Pass.bNeedsAliasingBarrier;
		auto CpuClaimBinders = std::move(Pass.CpuClaimBinders);
		auto CpuPredecessors = std::move(Pass.CpuPredecessors);
		auto ImageBarriers   = std::move(Pass.ImageBarriers);
		auto BufferBarriers  = std::move(Pass.BufferBarriers);
		auto ExecuteFn       = std::move(Pass.Execute);

		FScopedAsyncTaskCounter PassCounter(PendingAsyncCounter);
		const FTaskHandle TaskHandle = System.AddTask(Pass.Name,
			[StatePtr, OutSlot, Slot, Frame, Extent, Admission, Rhi, WorkerPool, bIsAsync,
				bTimestamped, bResetQueries, StartQuery, EndQuery, QueryCapacity, bNeedsAliasingBarrier,
				PassCounter = std::move(PassCounter),
				CpuClaimBinders = std::move(CpuClaimBinders),
				CpuPredecessors = std::move(CpuPredecessors),
				ImageBarriers = std::move(ImageBarriers),
				BufferBarriers = std::move(BufferBarriers),
				ExecuteFn = std::move(ExecuteFn)](FTaskBuilder& TaskBuilder) mutable
			{
				TaskBuilder.DependsOn(Admission);
				for (auto& Binder : CpuClaimBinders)
				{
					if (Binder)
					{
						Binder(TaskBuilder);
					}
				}
				for (const FTaskHandle Pred : CpuPredecessors)
				{
					TaskBuilder.DependsOn(Pred);
				}

				return FTaskCallable{
					[StatePtr, OutSlot, Slot, Frame, Extent, Rhi, WorkerPool, bIsAsync,
						bTimestamped, bResetQueries, StartQuery, EndQuery, QueryCapacity,
						bNeedsAliasingBarrier,
						PassCounter = std::move(PassCounter),
						ImageBarriers = std::move(ImageBarriers),
						BufferBarriers = std::move(BufferBarriers),
						ExecuteFn = std::move(ExecuteFn)]() mutable
					{
						if (!StatePtr->bAdmitted.load(std::memory_order_acquire)) { return; }
						const std::size_t WorkerSlot = WorkerPool->GetCurrentParallelSlot();
						IRHICommandList* CommandList = Rhi->AcquireCommandList(Slot, WorkerSlot,
							bIsAsync ? ERHIQueueType::AsyncCompute : ERHIQueueType::Graphics);
						if (CommandList == nullptr)
						{
							MAHO_LOG_ERROR("RDG",
								"AcquireCommandList failed (slot={}, async={}, worker={})", Slot,
								bIsAsync, WorkerSlot);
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

						if (bNeedsAliasingBarrier)
						{
							CommandList->MemoryAliasingBarrier();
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
							try
							{
								ExecuteFn(Context);
							}
							catch (...)
							{
								// A rejected pass must not leave this worker's command
								// list open when its ring slot is recycled.
								StatePtr->bRecordFailed.store(true, std::memory_order_release);
								CommandList->End();
								return;
							}
						}

						if (bTimestamped)
						{
							CommandList->WriteTimestamp(EndQuery, true);
						}

						CommandList->End();
						if (!CommandList->IsExecutable())
						{
							StatePtr->bRecordFailed.store(true, std::memory_order_release);
							return;
						}
						*OutSlot = CommandList->GetHandle();
					} };
			});

		if (!TaskHandle.IsValid()) return false;
		State.ExecutedTaskHandles[ExecIdx] = TaskHandle;
		if (State.bBuildError) return false;
	}

	FScopedAsyncTaskCounter SubmitCounter(PendingAsyncCounter);
	OutSubmitTaskHandle = System.AddTask("RDG.SubmitFrame",
		[Rhi, Slot, StatePtr, Admission, TimingReadback, PreviousSubmit, SubmitSucceededFlag,
			SubmitCounter = std::move(SubmitCounter)](FTaskBuilder& TaskBuilder) mutable
		{
			TaskBuilder.DependsOn(Admission);
			// Keep frame submission order even if later CPU recording finishes
			// first. Recording and simulation can still run concurrently.
			if (PreviousSubmit.IsValid()) TaskBuilder.DependsOn(PreviousSubmit);
			if (TimingReadback.IsValid())
			{
				TaskBuilder.DependsOn(TimingReadback);
			}
			for (const FTaskHandle Task : StatePtr->ExecutedTaskHandles)
			{
				if (Task.IsValid())
				{
					TaskBuilder.DependsOn(Task);
				}
			}

			return FTaskCallable{
				[Rhi, Slot, StatePtr, SubmitSucceededFlag,
					SubmitCounter = std::move(SubmitCounter)]()
				{
				// TaskGraph reports thrown jobs and still runs successors. An
				// unwritten handle must abort the entire frame, never submit a
				// subset of passes with incomplete resource transitions.
				if (!StatePtr->bAdmitted.load(std::memory_order_acquire)
					|| StatePtr->bRecordFailed.load(std::memory_order_acquire)
					|| std::any_of(StatePtr->ExecutedCommandHandles.begin(), StatePtr->ExecutedCommandHandles.end(),
						[](FRHICommandListHandle H) { return !H.IsValid(); }))
				{
					MAHO_LOG_ERROR("RDG",
						"aborting SubmitBatches on slot {}: command list acquisition or recording failed",
						Slot);
					if (StatePtr->DirectSwapchainTarget.IsValid()) Rhi->ReleaseSwapchainTexture(Slot);
					if (SubmitSucceededFlag != nullptr)
					{
						SubmitSucceededFlag->store(false, std::memory_order_release);
					}
					return;
				}

				const auto& RhiBatches = StatePtr->CompiledBatches;
				const bool bOk = Rhi->SubmitBatches(Slot, RhiBatches);
				if (SubmitSucceededFlag != nullptr)
				{
					SubmitSucceededFlag->store(bOk, std::memory_order_release);
				}
				if (!bOk)
				{
					if (StatePtr->DirectSwapchainTarget.IsValid()) { Rhi->ReleaseSwapchainTexture(Slot); }
					MAHO_LOG_ERROR("RDG", "SubmitBatches failed (slot={}, batches={})", Slot,
						RhiBatches.size());
				}
				} };
		});

	if (!OutSubmitTaskHandle.IsValid()) return false;
	{
		const std::lock_guard Lock(SnapshotMutex);
		std::swap(LastGraphSnapshot, Snap);
		LastInspectAccesses.swap(Accesses);
	}
	return true;
}

// ── GPU timings & misc accessors ──────────────────────────────────────────────────────────

bool FRDGBuilder::CollectGpuTimings(std::size_t Slot, std::vector<FRDGPassGpuTiming>& OutTimings)
{
	OutTimings.clear();
	if (!bTimestampsEnabled || RHI == nullptr || TimestampQueryCapacity == 0 || Slot >= FrameSlotCount)
	{
		return false;
	}

	// Read strictly from the explicitly captured `Slot` (NEVER `ActiveSlot`, which the main thread
	// advances for Frame N+1 while Frame N's `RDG.ReadGpuTimings` is still running!).
	const FRDGSlotState& State = Slots[Slot];
	if (State.LastTimedPassCount == 0)
	{
		return false;
	}

	std::vector<std::uint64_t> Ticks(TimestampQueryCapacity, 0);
	const std::uint32_t        ReadCount = RHI->ReadFrameTimestamps(Slot,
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

	const std::uint32_t TimedPasses = (std::min)(State.LastTimedPassCount, TimestampPassCapacity);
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
		Timing.PassName = (PassIndex < State.LastTimedPassNames.size())
			? State.LastTimedPassNames[PassIndex]
			: std::string{};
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

bool FRDGBuilder::WaitForSlot()
{
	auto& State = Active();
	if (!State.bActive || !TaskSystem || !State.AdmissionHandle.IsValid()) return false;
	if (!State.bAdmitted.load(std::memory_order_acquire)) TaskSystem->Wait(State.AdmissionHandle);
	return State.bAdmitted.load(std::memory_order_acquire);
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

	if (!WaitForSlot()) return {};
	// Acquisition is part of output order too. A prior blit acquires its
	// image at submit time. Do not let direct drawing overtake it. Only this
	// import waits for the CPU submission task, never for GPU idle.
	if (PreviousOutput.IsValid()) TaskSystem->Wait(PreviousOutput);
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

bool FRDGBuilder::GetLastCompiledGraphSnapshot(FRDGGraphInspectSnapshot& OutSnapshot) const
{
	const std::lock_guard Lock(SnapshotMutex);
	if (!LastGraphSnapshot.FrameNumber)
	{
		OutSnapshot = FRDGGraphInspectSnapshot{};
		return false;
	}
	OutSnapshot = LastGraphSnapshot;
	for (const auto& Access : LastInspectAccesses)
	{
		auto& Pass = OutSnapshot.Passes[Access.Pass];
		auto& Names = Access.bWrite ? Pass.WriteResources : Pass.ReadResources;
		Names.push_back(OutSnapshot.Resources[Access.Resource].Name);
	}
	return true;
}

} // namespace Maho::RDG
