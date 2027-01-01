// Adapted from Maho2 Render (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Two-phase compiled RDG implementation:
///   Phase 1 (`AddPass` / `CreateTransient*` / `Import*`): collects arbitrary-size DAG with zero
///           static pass/resource ceilings.
///   Phase 2 (`CompileAndDispatch`):
///     1. Dependency extraction + reverse reachability dead-pass culling;
///     2. Lifespan analysis + intra-graph transient memory aliasing (first-fit interval packing);
///     3. Image/buffer barrier derivation + WAW hazard preservation;
///     4. Multi-queue (Graphics / AsyncCompute) batch partitioning with cross-queue waits;
///     5. Parallel worker command recording on `FTaskSystem` + single `SubmitBatches`.

#include "RDGBuilder.h"

#include <Core/Diagnostics/Fatal.h>
#include "RDGLog.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <bit>
#include <numeric>
#include <tuple>

namespace Maho::RDG
{

namespace
{

// The recording chunk owns the pass. Only its declared handles are visible.
struct FPassBindings
{
	FRDGSlotState& State;
	const FRDGPassNode& Pass;
	mutable bool bInvalidBinding = false;

	template<typename TAccess, typename TNode, typename THandle>
	[[nodiscard]] auto Resolve(const std::vector<TAccess>& Declared, const std::vector<TNode>& Nodes,
		THandle Handle, decltype(TAccess::DesiredState) Expected = {}) const noexcept -> decltype(TNode::RHIHandle)
	{
		if (Handle.Generation == State.GraphId && Handle.Index < Nodes.size())
		{
			const auto Entry = std::ranges::lower_bound(Declared, Handle.Index, {}, &TAccess::ResourceIndex);
			if (Entry != Declared.end() && Entry->ResourceIndex == Handle.Index
				&& (Expected == decltype(Expected){} || Entry->DesiredState == Expected))
				return Nodes[Handle.Index].RHIHandle;
		}
		bInvalidBinding = true;
		return {};
	}
};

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

/// @brief Driver execution orders before an unused object, heap or requirement is reclaimed.
inline constexpr std::uint64_t KPooledResourceIdleRetireGraphs = 64;

[[nodiscard]] bool RangesOverlap(std::uint32_t A0, std::uint32_t A1, std::uint32_t B0,
	std::uint32_t B1) noexcept
{
	return !(A1 < B0 || B1 < A0);
}

} // namespace

// ── Per-pass setup view (Phase 1 declaration) ──────────────────────────────────────────────

namespace
{
// State describes the whole resource. Validate declared usages even on dead
// passes, before a transition can reach a command list.
constexpr bool SupportsAccess(const FRHITextureDesc& Desc, ERHITextureState State, bool Swapchain)
{
	using T = ERHITextureState;
	using U = ERHITextureUsage;
	if (Swapchain) return State == T::ColorAttachment || State == T::Present;
	if (Desc.Format == ERHIFormat::Unknown) return false;
	const bool Depth = IsDepthTextureFormat(Desc.Format);
	switch (State)
	{
	case T::ColorAttachment:        return !Depth && HasFlag(Desc.Usage, U::ColorAttachment);
	case T::DepthStencilAttachment:
	case T::DepthReadOnly:          return Depth && HasFlag(Desc.Usage, U::DepthStencilAttachment);
	case T::ShaderRead:             return HasFlag(Desc.Usage, U::Sampled);
	case T::StorageWrite:           return !Depth && HasFlag(Desc.Usage, U::Storage);
	case T::TransferSrc:            return HasFlag(Desc.Usage, U::TransferSrc);
	case T::TransferDst:            return HasFlag(Desc.Usage, U::TransferDst);
	default:                        return false;
	}
}

constexpr bool SupportsAccess(ERHIBufferUsage Usage, ERHIBufferState State)
{
	using B = ERHIBufferState;
	using U = ERHIBufferUsage;
	switch (State)
	{
	case B::ShaderRead:
	case B::StorageReadWrite: return HasFlag(Usage, U::Storage);
	case B::VertexInput:      return HasFlag(Usage, U::Vertex);
	case B::IndexInput:       return HasFlag(Usage, U::Index);
	case B::UniformRead:      return HasFlag(Usage, U::Uniform);
	case B::IndirectRead:     return HasFlag(Usage, U::Indirect);
	case B::TransferSrc:      return HasFlag(Usage, U::TransferSrc);
	case B::TransferDst:      return HasFlag(Usage, U::TransferDst);
	default:                  return false;
	}
}

template <typename TState>
bool MergeAccess(std::vector<TRDGAccess<TState>>& Accesses, FRDGDeclaration& Last,
	std::uint32_t PassIndex, std::uint32_t ResourceIndex, TState Desired, bool bWrite)
{
	if (Last.PassIndex == PassIndex)
	{
		auto& Prior = Accesses[Last.AccessIndex];
		if (Prior.DesiredState != Desired)
		{
			// Both read usages have already passed independent format/usage validation.
			// DepthReadOnly includes sampling and attachment reads in either declaration order.
			if constexpr (std::is_same_v<TState, ERHITextureState>)
			{
				if (Prior.bIsWrite || bWrite
					|| !((Prior.DesiredState == TState::DepthReadOnly && Desired == TState::ShaderRead)
						|| (Prior.DesiredState == TState::ShaderRead && Desired == TState::DepthReadOnly))) return false;
				Prior.DesiredState = TState::DepthReadOnly;
			}
			else return false;
		}
		Prior.bIsWrite |= bWrite;
		Prior.bIsRead |= !bWrite;
		return true;
	}
	Accesses.push_back({ ResourceIndex, Desired, bWrite, !bWrite, !bWrite });
	Last = { PassIndex, static_cast<std::uint32_t>(Accesses.size() - 1) };
	return true;
}
} // namespace

bool FGraphRecording::FPassSetup::RejectAccess([[maybe_unused]] const char* Kind, [[maybe_unused]] std::uint32_t Index)
{
	bError = true;
	State.bBuildError = true;
	MAHO_RDG_LOG(ELogLevel::Error, "Pass '" << Pass.Name << "' has an invalid or conflicting "
		<< Kind << " declaration at index " << Index);
	return false;
}

bool FGraphRecording::FPassSetup::DeclareTexture(FRDGTextureHandle Handle, ERHITextureState Desired, bool bWrite)
{
	auto* Node = State.ResolveTextureNode(Handle);
	if (!Node) return RejectAccess("texture handle", Handle.Index);

	using T = ERHITextureState;
	if (bWrite && Desired == T::Undefined)
	{
		Desired = IsDepthTextureFormat(Node->Desc.Format) ? T::DepthStencilAttachment : T::ColorAttachment;
	}
	const bool bAllowed = SupportsAccess(Node->Desc, Desired, Handle == State.DirectSwapchainTarget)
		&& (bWrite ? IsTextureWriteHazardState(Desired) : Desired != T::TransferDst);
	if (!bAllowed || !MergeAccess(Pass.TextureAccesses, Node->Declaration,
		static_cast<std::uint32_t>(State.Passes.size()), Handle.Index, Desired, bWrite))
	{
		return RejectAccess("texture state", Handle.Index);
	}
	return true;
}

bool FGraphRecording::FPassSetup::DeclareBuffer(FRDGBufferHandle Handle, ERHIBufferState Desired, bool bWrite)
{
	auto* Node = State.ResolveBufferNode(Handle);
	if (!Node) return RejectAccess("buffer handle", Handle.Index);

	using B = ERHIBufferState;
	if (bWrite && Desired == B::Undefined) Desired = B::StorageReadWrite;
	const bool bAllowed = SupportsAccess(Node->Desc.Usage, Desired)
		&& (bWrite ? IsBufferWriteHazardState(Desired) : Desired != B::TransferDst);
	if (!bAllowed || !MergeAccess(Pass.BufferAccesses, Node->Declaration,
		static_cast<std::uint32_t>(State.Passes.size()), Handle.Index, Desired, bWrite))
	{
		return RejectAccess("buffer state", Handle.Index);
	}
	return true;
}

bool FGraphRecording::FPassSetup::ReadTexture(FRDGTextureHandle Handle, ERHITextureState DesiredState)
{
	return DeclareTexture(Handle, DesiredState, false);
}

bool FGraphRecording::FPassSetup::WriteTexture(FRDGTextureHandle Handle, ERHITextureState DesiredState)
{
	return DeclareTexture(Handle, DesiredState, true);
}

bool FGraphRecording::FPassSetup::ReadBuffer(FRDGBufferHandle Handle, ERHIBufferState DesiredState)
{
	return DeclareBuffer(Handle, DesiredState, false);
}

bool FGraphRecording::FPassSetup::WriteBuffer(FRDGBufferHandle Handle, ERHIBufferState DesiredState)
{
	return DeclareBuffer(Handle, DesiredState, true);
}

void FGraphRecording::FPassSetup::SetFlags(ERDGPassFlags Flags) noexcept
{
	Pass.Flags = Pass.Flags | Flags;
}

// ── Lifetime ───────────────────────────────────────────────────────────────────────────────

bool FGraphCompiler::Initialize(IRHI& InRHI, const FWorkerPool& InPool, std::size_t InSlotCount)
{
	if (InSlotCount == 0 || InSlotCount > KMaxRDGSlots) return false;
	Shutdown();
	bLostHistory.store(false, std::memory_order_release);
	RHI            = &InRHI;
	Pool           = &InPool;
	ActiveSlot = 0;

	return true;
}

void FGraphCompiler::RetireObjects(FRDGObjectPool& Objects, std::uint64_t Order, bool All)
{
	// Take always consumes a prefix. The tail is therefore the oldest and can
	// be released without moving live entries or allocating during shutdown.
	const auto Trim = [&](auto& Buckets, auto& Count, auto Destroy)
	{
		using THandle = decltype(Buckets.begin()->second.Items.back().Handle);
		std::array<THandle, 256> Batch;
		std::size_t Size = 0;
		for (auto It = Buckets.begin(); It != Buckets.end();)
		{
			auto& Bucket = It->second;
			Bucket.Used = 0;
			auto& Items = Bucket.Items;
			while (!Items.empty())
			{
				const auto& Last = Items.back();
				if (Last.Handle.IsValid())
				{
					if (!All && Order - Last.LastUsed < KPooledResourceIdleRetireGraphs) break;
					Batch[Size++] = Last.Handle;
					++Count;
					if (Size == Batch.size())
					{
						Destroy(std::span{Batch});
						Size = 0;
					}
				}
				Items.pop_back();
			}
			if (Items.empty()) It = Buckets.erase(It);
			else ++It;
		}
		if (Size) Destroy(std::span{Batch}.first(Size));
	};
	Trim(Objects.Textures, Activity.TextureDestroys, [this](auto Handles) { RHI->DestroyResources(Handles, {}); });
	Trim(Objects.Buffers, Activity.BufferDestroys, [this](auto Handles) { RHI->DestroyResources({}, Handles); });
}

void FGraphCompiler::PreparePools(FRDGSlotState& State, std::uint64_t Order, bool All)
{
	RetireObjects(State.Standalone, Order, All);
	for (auto It = State.AliasingHeaps.begin(); It != State.AliasingHeaps.end();)
	{
		const bool Release = All || Order - It->LastUsed >= KPooledResourceIdleRetireGraphs;
		RetireObjects(It->Objects, Order, Release);
		if (Release)
		{
			if (It->Handle.IsValid())
			{
				RHI->DestroyAliasingHeap(It->Handle);
				++Activity.HeapDestroys;
			}
			It = State.AliasingHeaps.erase(It);
		}
		else ++It;
	}
	if (State.AliasingHeaps.empty() && !State.Layout.empty())
	{
		std::vector<FAliasItem>{}.swap(State.Layout);
		std::vector<FHeapPlan>{}.swap(State.Plans);
	}
}

void FGraphCompiler::PublishTransientStats() noexcept
{
	const std::lock_guard Lock(SnapshotMutex);
	Totals.TextureCreates += Activity.TextureCreates;
	Totals.TextureReuses += Activity.TextureReuses;
	Totals.TextureDestroys += Activity.TextureDestroys;
	Totals.BufferCreates += Activity.BufferCreates;
	Totals.BufferReuses += Activity.BufferReuses;
	Totals.BufferDestroys += Activity.BufferDestroys;
	Totals.HeapCreates += Activity.HeapCreates;
	Totals.HeapReuses += Activity.HeapReuses;
	Totals.HeapDestroys += Activity.HeapDestroys;
	Activity = {};
}

void FGraphCompiler::Shutdown()
{
	TextureHistory.clear();
	BufferHistory.clear();
	for (FRDGSlotState& State : Slots)
	{
		PreparePools(State, 0, true);
		State.Textures.clear();
		State.Buffers.clear();
		State.PendingUploads.clear();
		State.Passes.clear();
		State.ReleaseObjects();
		State.ExecutedCommandHandles.clear();
		State.RecordingDone = {};
		State.CompiledBatches.clear();
		State.Publication.reset();
		State.Signals.clear();
		State.Waits.clear();
		State.Prerequisites.clear();
		State.BatchCursors.clear();
		State.TimedPassNames.clear();
		State.LastTimedPassNames.clear();
		State.GpuIntervalCapacity = 0;
		State.Output.Extent        = FRHIExtent2D{};
		State.GraphId       = 0;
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
	ActiveSlot             = 0;
	Activity = {};
	TextureRequirements.clear();
	BufferRequirements.clear();
	const std::lock_guard Lock(SnapshotMutex);
	Totals = {};
	LastGraphSnapshot = {};
	LastInspectAccesses.clear();
}

// ── Graph opening / closing ───────────────────────────────────────────────────────────────

std::uint64_t FGraphCompiler::BeginGraph(FTaskSystem& System, FGraphRecording& Recording,
	FTaskHandle AdmissionHandle, std::uint64_t Order)
{
	TaskSystem = &System;
	ActiveSlot = Recording.Slot;
	auto& Draft = Recording.Data;
	FRDGSlotState& State = Slots[ActiveSlot];

	// No object in this slot is accessed by recording or uploads until
	// RDG.AdmitSlot has joined all queues that used this slot.
	Activity = {};
	const auto TimingSource = State.TimedPassNames.empty() ? 0 : State.GraphId;
	State.LastTimedPassNames.swap(State.TimedPassNames);
	State.TimedPassNames.clear();
	State.GpuIntervalCapacity = Recording.Options.bGpuTimings ? RHI->GetMaxGpuIntervalsPerSlot() : 0;
	static_cast<FRDGGraphData&>(State) = std::move(Draft);
	State.Order = Order;
	State.ExecutedCommandHandles.clear();
	State.RecordingDone = {};
	State.CompiledBatches.clear();
	State.Publication.reset();
	State.Signals.clear();
	State.Waits.clear();
	State.Prerequisites.clear();
	State.AdmissionHandle = AdmissionHandle;
	State.bRecordFailed.store(false, std::memory_order_release);
	Draft.bActive = false;
	return TimingSource;
}

void FGraphCompiler::EndGraph()
{
	PublishTransientStats();
	Slots[ActiveSlot].bActive = false;
	Slots[ActiveSlot].Passes.clear();
}

void FGraphCompiler::DiscardGraph()
{
	PublishTransientStats();
	FRDGSlotState& State = Slots[ActiveSlot];
	State.bActive = false;
	// AddTask may join an already published job before propagating an allocation
	// error. Only the owner of a pending submission may unwind the acquired image.
	if (State.Publication)
	{
		auto Expected = ESubmitStatus::Pending;
		if (!State.Publication->Status.compare_exchange_strong(Expected, ESubmitStatus::Failed))
		{
			State.Passes.clear();
			ReleasePins(ActiveSlot);
			return;
		}
	}
	State.PendingUploads.clear();
	// Dispatch may succeed before publication of the final submission fails.
	if (State.RecordingDone.IsValid()) TaskSystem->Wait(State.RecordingDone);
	if (State.DirectSwapchainTarget.IsValid() && RHI != nullptr
		&& State.Textures[State.DirectSwapchainTarget.Index].RHIHandle.IsValid())
	{
		RHI->ReleaseSwapchainTexture(ActiveSlot);
		State.DirectSwapchainTarget = FRDGTextureHandle{};
	}
	// A failed declaration or recording does not transfer ownership. Valid
	// physical objects remain pooled and are handed out only on the next use.
	ReleasePins(ActiveSlot);
	State.Passes.clear();
	State.ReleaseObjects();
}

// ── Named persistent targets & external imports ───────────────────────────────────────────

FRDGTextureHandle FGraphRecording::ImportRenderTarget(std::string_view Name, ERHITextureState InitialState)
{
	auto& State = Data;
	if (!State.bActive)
	{
		MAHO_RDG_LOG(ELogLevel::Error, "ImportRenderTarget('" << Name << "') outside an open graph");
		return {};
	}

	FRDGNamedTarget Resolved{};
	const auto Found = std::find_if(State.Textures.begin(), State.Textures.end(),
		[Name](const auto& Node) { return Node.bNamedTarget && Node.Name == Name; });
	if (Found != State.Textures.end())
	{
		Resolved = { Found->RHIHandle, Found->Desc, Found->TargetPin };
	}
	else if (!NamedTargetResolver || !NamedTargetResolver(NamedTargetUserData, Slot, Name, Resolved))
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
			Node.TargetPin = std::move(Resolved.Pin);
		}
	}
	return Handle;
}

FRDGTextureHandle FGraphRecording::ImportExternalTexture(std::string_view Name,
	FRHITextureHandle Texture, const FRHITextureDesc& Desc, ERHITextureState InitialState)
{
	auto& State = Data;
	if (!State.bActive)
	{
		MAHO_RDG_LOG(ELogLevel::Error, "ImportExternalTexture('" << Name << "') outside an open graph");
		return {};
	}
	if (!Texture.IsValid())
	{
		MAHO_RDG_LOG(ELogLevel::Error, "ImportExternalTexture('" << Name << "') got an invalid texture handle");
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
			}
			return FRDGTextureHandle{ Index, State.GraphId };
		}
	}

	FRDGTextureNode Node{};
	Node.Name           = std::string(Name);
	Node.RHIHandle      = Texture;
	Node.Desc           = Desc;
	Node.Desc.DebugName = {};
	Node.InitialState   = InitialState;
	Node.bExternal      = true;
	Node.bNamedTarget   = false;

	const std::uint32_t Index = static_cast<std::uint32_t>(State.Textures.size());
	State.Textures.push_back(std::move(Node));
	return FRDGTextureHandle{ Index, State.GraphId };
}

std::optional<FRHITextureDesc> FGraphRecording::GetTextureDesc(FRDGTextureHandle Handle) const noexcept
{
	const FRDGTextureNode* Node = Active().ResolveTextureNode(Handle);
	if (!Node) return std::nullopt;
	auto Desc = Node->Desc;
	Desc.DebugName = {};
	return Desc;
}

FRDGBufferHandle FGraphRecording::ImportExternalBuffer(std::string_view Name,
	FRHIBufferHandle Buffer, const FRHIBufferDesc& Desc, ERHIBufferState InitialState)
{
	auto& State = Data;
	if (!State.bActive)
	{
		MAHO_RDG_LOG(ELogLevel::Error, "ImportExternalBuffer('" << Name << "') outside an open graph");
		return {};
	}
	if (!Buffer.IsValid())
	{
		MAHO_RDG_LOG(ELogLevel::Error, "ImportExternalBuffer('" << Name << "') got an invalid buffer handle");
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
			}
			return FRDGBufferHandle{ Index, State.GraphId };
		}
	}

	FRDGBufferNode Node{};
	Node.Name           = std::string(Name);
	Node.RHIHandle      = Buffer;
	Node.Desc           = Desc;
	Node.Desc.DebugName = {};
	Node.InitialState   = InitialState;
	Node.bExternal      = true;

	const std::uint32_t Index = static_cast<std::uint32_t>(State.Buffers.size());
	State.Buffers.push_back(std::move(Node));
	return FRDGBufferHandle{ Index, State.GraphId };
}

std::uint64_t FGraphRecording::GetBufferSize(FRDGBufferHandle Handle) const noexcept
{
	const FRDGBufferNode* Node = Active().ResolveBufferNode(Handle);
	return (Node != nullptr) ? Node->Desc.SizeBytes : 0;
}

FRDGBufferWrites FGraphRecording::GetBufferWrites(FRDGBufferHandle Handle) const noexcept
{
	const auto& State = Active();
	const auto* Node = State.ResolveBufferNode(Handle);
	if (!Node || Node->Declaration.PassIndex == UINT32_MAX) return {};
	// Only queried at producer boundaries. Avoid counters on every pass and
	// buffer in graphs that do not inspect declarations.
	FRDGBufferWrites Result{};
	bool First = true;
	for (const auto& Pass : State.Passes)
	{
		for (const auto& Access : Pass.BufferAccesses)
		{
			if (Access.ResourceIndex != Handle.Index) continue;
			if (First) Result.WriteFirst = Access.bIsWrite && !Access.bReadFirst;
			Result.PassCount += Access.bIsWrite;
			First = false;
			break;
		}
		if (Pass.DeclaredIndex == Node->Declaration.PassIndex) break;
	}
	return Result;
}

// ── Transient declarations (physical allocation deferred to Phase 2 compile) ──────────────

bool SameTextureDesc(const FRHITextureDesc& Lhs, const FRHITextureDesc& Rhs) noexcept
{
	return ResourceKey(Lhs) == ResourceKey(Rhs);
}

bool SameBufferDesc(const FRHIBufferDesc& Lhs, const FRHIBufferDesc& Rhs) noexcept
{
	return ResourceKey(Lhs) == ResourceKey(Rhs);
}

FRDGTextureHandle FGraphRecording::CreateTransientTexture(const FRHITextureDesc& Desc)
{
	auto& State = Data;
	if (!State.bActive)
	{
		MAHO_RDG_LOG(ELogLevel::Error, "CreateTransientTexture outside an open graph");
		return {};
	}
	if (Desc.Width == 0 || Desc.Height == 0)
	{
		MAHO_RDG_LOG(ELogLevel::Error, "CreateTransientTexture rejected zero extent");
		State.bBuildError = true;
		return {};
	}

	FRDGTextureNode Node{};
	Node.Name           = std::string(Desc.DebugName);
	Node.Desc           = Desc;
	Node.Desc.DebugName = {};
	Node.InitialState   = ERHITextureState::Undefined;
	Node.bExternal      = false;

	const std::uint32_t Index = static_cast<std::uint32_t>(State.Textures.size());
	State.Textures.push_back(std::move(Node));
	return FRDGTextureHandle{ Index, State.GraphId };
}

FRDGBufferHandle FGraphRecording::CreateTransientBuffer(const FRHIBufferDesc& Desc,
	std::span<const std::byte> InitialData)
{
	auto& State = Data;
	if (!State.bActive)
	{
		MAHO_RDG_LOG(ELogLevel::Error, "CreateTransientBuffer outside an open graph");
		return {};
	}
	if (!Desc.SizeBytes || InitialData.size() > Desc.SizeBytes
		|| (!InitialData.empty() && Desc.Memory != ERHIMemoryUsage::CpuToGpu))
	{
		MAHO_RDG_LOG(ELogLevel::Error, "CreateTransientBuffer rejected buffer size or initial data");
		State.bBuildError = true;
		return {};
	}

	FRDGBufferNode Node{};
	Node.Name           = std::string(Desc.DebugName);
	Node.Desc           = Desc;
	Node.Desc.DebugName = {};
	Node.InitialState   = ERHIBufferState::Undefined;
	Node.bExternal      = false;

	const std::uint32_t Index = static_cast<std::uint32_t>(State.Buffers.size());
	try
	{
		State.Buffers.push_back(std::move(Node));
		if (!InitialData.empty())
		{
			State.PendingUploads.push_back({Index, {InitialData.begin(), InitialData.end()}});
		}
	}
	catch (...)
	{
		State.bBuildError = true;
		return {};
	}
	return FRDGBufferHandle{ Index, State.GraphId };
}

// ── Phase 1 pass declaration ───────────────────────────────────────────────────────────────

const void* FGraphRecording::AllocObject(TUniqueFunction<Detail::FRDGObject()> Construct) noexcept
{
	if (!Data.bActive || Data.bBuildError) return nullptr;
	if (bConstructing)
	{
		Data.bBuildError = true;
		return nullptr;
	}

	FDeclarationScope Guard{*this, bConstructing};
	bConstructing = true;
	try
	{
		auto Object = Construct();
		if (!Data.bActive || Data.bBuildError) return nullptr;
		if (Object)
		{
			const auto* Address = Data.Objects.emplace_back(std::move(Object)).get();
			if (ObjectIndex) ObjectIndex->insert(Address);
			else if (Data.Objects.size() > LinearLookupLimit)
			{
				auto Index = std::make_unique<std::unordered_set<const void*>>();
				Index->reserve(Data.Objects.size() * 2);
				for (const auto& Entry : Data.Objects) Index->insert(Entry.get());
				ObjectIndex = std::move(Index);
			}
			return Address;
		}
	}
	catch (...)
	{
		// The local owner also covers insertion failure after construction.
	}
	Data.bBuildError = true;
	return nullptr;
}

bool FGraphRecording::AddPass(std::string_view Name,
	TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn, ERDGPassFlags Flags)
{
	auto& State = Data;
	if (!State.bActive)
	{
		MAHO_RDG_LOG(ELogLevel::Error, "AddPass('" << Name << "') outside an open graph");
		return false;
	}

	if (bInSetup || bConstructing)
	{
		State.bBuildError = true;
		return false;
	}
	FDeclarationScope Guard{*this, bInSetup};
	bInSetup = true;
	// Destroy the setup capture before the scope releases snapshots on cancellation.
	auto Setup = std::move(SetupFn);
	try
	{
		if (Setup && !State.bBuildError)
		{
			FRDGPassNode Node{};
			Node.Name  = Name;
			Node.DeclaredIndex = static_cast<std::uint32_t>(State.Passes.size());
			Node.Flags = Flags;
			FPassSetup SetupView(State, Node);
			Node.Execute = Setup(SetupView);
			if (!State.bActive) return false;
			if (Node.Execute && !SetupView.HasError() && !State.bBuildError)
			{
				// Preserve both sources of requested flags for inspection. Queue records the actual choice.
				if (State.bAllowAsyncCompute && HasFlag(Node.Flags, ERDGPassFlags::AsyncCompute))
				{
					// SetFlags can be called after the declarations. Check the final queue.
					using T = ERHITextureState;
					using B = ERHIBufferState;
					if (std::ranges::any_of(Node.TextureAccesses, [](const auto& A)
						{
							return A.DesiredState == T::ColorAttachment || A.DesiredState == T::DepthStencilAttachment
								|| A.DesiredState == T::DepthReadOnly || A.DesiredState == T::Present;
						})
						|| std::ranges::any_of(Node.BufferAccesses, [](const auto& A)
						{
							return A.DesiredState == B::VertexInput || A.DesiredState == B::IndexInput;
						}))
					{
						State.bBuildError = true;
						return false;
					}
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

// Ordered submission bounds the history to one accepted baseline plus at
// most one speculative version per slot. A failed reader contributes no
// queue point and cannot erase an earlier successful reader on that queue.
void FRDGResourceHistory::Resolve(std::uint32_t Current)
{
	if (Generation != Current)
	{
		Versions.clear();
		bLastAccessFailed = false;
		Generation = Current;
		return;
	}
	std::size_t Kept = 0;
	bool Pending = false;
	for (std::size_t I = 0; I < Versions.size(); ++I)
	{
		auto& V = Versions[I];
		const auto Status = V.Submission->Status.load(std::memory_order_acquire);
		if (Status == ESubmitStatus::Failed)
		{
			if (I + 1 == Versions.size()) bLastAccessFailed = true;
			continue;
		}
		// A submit can finish while scanning. Only fold a confirmed prefix.
		Pending |= Status != ESubmitStatus::Accepted;
		if (!Pending && Kept)
		{
			const auto& Base = Versions.front();
			for (std::size_t Q = 0; Q < V.LastAccess.size(); ++Q)
			{
				if (!(V.TouchedQueues & (1u << Q)))
				{
					V.BufferStates[Q] = Base.BufferStates[Q];
					V.Writes[Q] = Base.Writes[Q];
				}
				if (V.Producer != V.Submission && !V.LastAccess[Q]) V.LastAccess[Q] = Base.LastAccess[Q];
			}
			V.TouchedQueues |= Base.TouchedQueues;
			Versions.front() = std::move(V);
			continue;
		}
		if (I != Kept) Versions[Kept] = std::move(V);
		++Kept;
	}
	Versions.resize(Kept);
}

FRDGResourceVersion& FRDGResourceHistory::Edit(const FSubmission& Status)
{
	if (!Versions.empty() && Versions.back().Submission == Status) return Versions.back();
	auto& V = Versions.emplace_back();
	bLastAccessFailed = false;
	V.Submission = Status;
	if (Versions.size() > 1)
	{
		const auto& Prior = Versions[Versions.size() - 2];
		V.Layout = Prior.Layout;
		V.Producer = Prior.Producer;
		V.LastWriter = Prior.LastWriter;
	}
	return V;
}

void FGraphCompiler::ImportHistory(FRDGSlotState& State)
{
	// These maps are only touched by the driver. Physical handle generations
	// invalidate old records when the backend recycles an index.
	for (auto& Node : State.Textures)
	{
		if (!Node.bExternal || !Node.RHIHandle.IsValid()) continue;
		if (State.DirectSwapchainTarget.IsValid()
			&& &Node == &State.Textures[State.DirectSwapchainTarget.Index]) continue;
		auto& History = TextureHistory[Node.RHIHandle.Index];
		History.Resolve(Node.RHIHandle.Generation);
		Node.History = &History;
		if (!History.Versions.empty()) Node.InitialState = History.Versions.back().Layout;
		else if (Node.InitialState != ERHITextureState::Undefined && !SupportsAccess(Node.Desc, Node.InitialState, false))
		{
			State.bBuildError = true;
			return;
		}
	}
	for (auto& Node : State.Buffers)
	{
		if (!Node.bExternal || !Node.RHIHandle.IsValid()) continue;
		auto& History = BufferHistory[Node.RHIHandle.Index];
		History.Resolve(Node.RHIHandle.Generation);
		Node.History = &History;
		if (!History.Versions.empty()) Node.InitialState = History.InitialBufferState;
		else
		{
			if (Node.InitialState != ERHIBufferState::Undefined && !SupportsAccess(Node.Desc.Usage, Node.InitialState))
			{
				State.bBuildError = true;
				return;
			}
			History.InitialBufferState = Node.InitialState;
		}
	}
}

namespace
{
// Select a batch only after the pass's external waits are known. Collect
// publication destinations until the selected batch has a signal to share.
struct FPassPublication
{
	struct FDestination { FRDGResourceVersion* Version; bool Write; };
	std::vector<FDestination> Destinations;
	// A mandatory wait covers all earlier points on the same remote queue.
	// An unconfirmed reader may disappear and must never stand in for another.
	std::array<const FRDGQueueSignal*, 2> Covered{};
	std::array<std::vector<std::size_t>, 2> Readers;
	std::size_t FirstWait = 0;

	bool Collect(FRDGSlotState& State, const FRDGPassNode& Pass, bool MultiQueue, bool LocalJoin)
	{
		Destinations.clear();
		FirstWait = State.Waits.size();
		const auto Queue = static_cast<std::size_t>(Pass.Queue);
		const auto Other = 1 - Queue;
		auto Wait = [&](const std::shared_ptr<FRDGQueueSignal>& Source, bool Reader)
		{
			// A join with a batch in this graph already follows every older
			// submission on the opposite queue. Content validity is independent.
			if (LocalJoin || !Source || Source->Submission == State.Publication) return;
			auto& Known = Covered[Queue];
			if (Known && Known->Sequence >= Source->Sequence) return;
			// Track at most one frontier per pending submission. If a signal also
			// supplies mandatory data, strengthen its first wait in place.
			const bool Optional = Reader && Source->Submission->Status.load(std::memory_order_acquire)
				!= ESubmitStatus::Accepted;
			auto& Pending = Readers[Queue];
			auto It = std::ranges::find_if(Pending, [&](std::size_t I)
			{
				return State.Waits[I].Source->Submission == Source->Submission;
			});
			if (It != Pending.end())
			{
				auto& Prior = State.Waits[*It];
				if (Prior.Source->Sequence >= Source->Sequence)
				{
					if (!Optional)
					{
						Known = Prior.Source.get();
						Prior.bReader = false;
					}
					return;
				}
			}
			if (!Optional) Known = Source.get();
			else if (It != Pending.end()) *It = State.Waits.size();
			else Pending.push_back(State.Waits.size());
			State.Waits.push_back({UINT32_MAX, Source, Reader});
		};
		auto Edit = [&](FRDGResourceHistory& History) -> FRDGResourceVersion&
		{
			if (!History.Versions.empty() && History.Versions.back().Submission != State.Publication)
			{
				const auto& Prior = History.Versions.back().Producer;
				if (Prior && Prior->Status.load(std::memory_order_acquire) != ESubmitStatus::Accepted
					&& std::ranges::find(State.Prerequisites, Prior) == State.Prerequisites.end())
					State.Prerequisites.push_back(Prior);
			}
			return History.Edit(State.Publication);
		};
		auto Access = [&](FRDGResourceHistory& History, FRDGResourceVersion& Version, bool Write)
		{
			Version.TouchedQueues |= QueueBit(Pass.Queue);
			const bool JoinReaders = Write && Version.Producer != State.Publication;
			if (Write) Version.Producer = State.Publication;
			if (!MultiQueue) return;
			// A new writer joins the most recent successful remote reader.
			// Until submission, any speculative reader could be that reader.
			// The preceding writer has already joined all earlier accesses.
			if (JoinReaders)
			{
				for (std::size_t I = History.Versions.size() - 1; I > 0; --I)
				{
					const auto& Prior = History.Versions[I - 1];
					const bool Reader = Prior.Producer != Prior.Submission;
					Wait(Prior.LastAccess[Other], Reader);
					if (!Reader) break;
				}
			}
			else if (!Write)
			{
				Wait(Version.LastWriter[Other], false);
			}
			Destinations.push_back({&Version, Write});
		};
		for (const auto& A : Pass.TextureAccesses)
		{
			auto& T = State.Textures[A.ResourceIndex];
			if (!T.History) continue;
			const bool First = T.History->Versions.empty();
			auto& Version = Edit(*T.History);
			if (First) Version.Layout = T.InitialState;
			Access(*T.History, Version, A.bIsWrite || Version.Layout != A.DesiredState);
			Version.Layout = A.DesiredState;
			Version.Writes[Queue] = A.bIsWrite;
		}
		for (const auto& A : Pass.BufferAccesses)
		{
			auto& B = State.Buffers[A.ResourceIndex];
			if (!B.History) continue;
			auto& Version = Edit(*B.History);
			Access(*B.History, Version, A.bIsWrite);
			Version.BufferStates[Queue] = A.DesiredState;
			Version.Writes[Queue] = A.bIsWrite;
		}
		return FirstWait != State.Waits.size();
	}

	void Publish(FRDGSlotState& State, const FRDGPassNode& Pass)
	{
		if (Destinations.empty()) return;
		const auto Batch = Pass.BatchIndex;
		for (auto I = FirstWait; I < State.Waits.size(); ++I) State.Waits[I].Batch = Batch;
		auto& Signal = State.Signals[Batch];
		if (!Signal)
		{
			Signal = std::make_shared<FRDGQueueSignal>();
			Signal->Sequence = {State.Order, Batch};
			Signal->Submission = State.Publication;
			State.CompiledBatches[Batch].bExportPoint = true;
		}
		const auto Queue = static_cast<std::size_t>(Pass.Queue);
		for (const auto& [Version, Write] : Destinations)
		{
			if (Write)
			{
				Version->LastWriter = {};
				Version->LastAccess = {};
				Version->LastWriter[Queue] = Signal;
			}
			Version->LastAccess[Queue] = Signal;
		}
	}
};
} // namespace

bool FRDGSlotState::ResolveWaits() noexcept
{
	// Submit tasks are CPU ordered. At this point the precise GPU points of
	// prior accepted submissions exist. A failed producer invalidates dependent
	// plans, without withholding unrelated work or waiting for the device.
	for (const auto& Required : Prerequisites)
		if (Required->Status.load(std::memory_order_acquire) != ESubmitStatus::Accepted) return false;
	for (const auto& Wait : Waits)
	{
		const auto Status = Wait.Source->Submission->Status.load(std::memory_order_acquire);
		if (Wait.bReader && Status == ESubmitStatus::Failed) continue;
		if (Status != ESubmitStatus::Accepted) return false;
		const auto& Point = Wait.Source->Point;
		auto& Batch = CompiledBatches[Wait.Batch];
		if (!Point.IsValid() || Point.Queue == Batch.Queue) return false;
		if (Point.Value > Batch.WaitFor.Value) Batch.WaitFor = Point;
	}
	return true;
}

void FGraphCompiler::BuildDependenciesAndCull(FRDGSlotState& State,
	std::vector<std::uint32_t>& OutAlivePasses)
{
	OutAlivePasses.clear();
	const std::uint32_t PassCount = static_cast<std::uint32_t>(State.Passes.size());
	if (PassCount == 0)
	{
		return;
	}

	// Walk declarations backwards once. Explicit side effects, external writes
	// and the present output are observable. Writes can be partial, so a live write
	// retains its earlier writers, but never forces a dead reader to run.
	std::vector<bool> NeedTexture(State.Textures.size());
	std::vector<bool> NeedBuffer(State.Buffers.size());
	if (State.PresentSource.IsValid()) NeedTexture[State.PresentSource.Index] = true;
	for (std::size_t Index = PassCount; Index > 0; --Index)
	{
		auto& Pass = State.Passes[Index - 1];
		const auto WritesNeeded = [](const auto& Accesses, const auto& Nodes, const auto& Needed)
		{
			return std::any_of(Accesses.begin(), Accesses.end(), [&](const auto& Access)
			{
				return Access.bIsWrite && (Needed[Access.ResourceIndex] || Nodes[Access.ResourceIndex].bExternal);
			});
		};
		Pass.bAlive = HasFlag(Pass.Flags, ERDGPassFlags::NeverCull)
			|| WritesNeeded(Pass.TextureAccesses, State.Textures, NeedTexture)
			|| WritesNeeded(Pass.BufferAccesses, State.Buffers, NeedBuffer);
		if (!Pass.bAlive) continue;
		for (const auto& Access : Pass.TextureAccesses) NeedTexture[Access.ResourceIndex] = true;
		for (const auto& Access : Pass.BufferAccesses) NeedBuffer[Access.ResourceIndex] = true;
	}

	OutAlivePasses.reserve(PassCount);
	for (std::uint32_t PassIdx = 0; PassIdx < PassCount; ++PassIdx)
	{
		if (State.Passes[PassIdx].bAlive)
		{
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
			else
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
				if (Acc.bReadFirst)
				{
					State.bBuildError = true;
					return;
				}
				bBlitReady = true;
			}
			auto& Layout = State.Textures[Acc.ResourceIndex].TrackedState;
			if (State.DirectSwapchainTarget.IsValid() && Acc.ResourceIndex == State.DirectSwapchainTarget.Index
				&& (Pass.Queue != ERHIQueueType::Graphics || (Layout == ERHITextureState::Undefined
					&& (Acc.bReadFirst || Acc.DesiredState != ERHITextureState::ColorAttachment))))
			{
				State.bBuildError = true;
				return;
			}
			const bool bTransition = Layout != Acc.DesiredState;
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

// ── Phase 2 compilation: lifespan analysis & intra-graph transient memory aliasing ───────

namespace
{
bool PlanPlacement(std::vector<FAliasItem>& Items, std::vector<FHeapPlan>& Plans)
{
	// Largest first, with deterministic declaration order for ties. Maintain offset
	// order once instead of sorting a fresh copy of every conflicting span for each item.
	std::vector<std::size_t> Indices(Items.size());
	std::iota(Indices.begin(), Indices.end(), std::size_t{});
	std::stable_sort(Indices.begin(), Indices.end(), [&](auto A, auto B)
	{
		return Items[A].Required.SizeBytes > Items[B].Required.SizeBytes;
	});
	for (const auto Index : Indices)
	{
		auto& Item = Items[Index];
		const auto& Req = Item.Required;
		auto Plan = std::find_if(Plans.begin(), Plans.end(), [&](const auto& Existing)
		{
			return Existing.Required.HeapClass == Req.HeapClass;
		});
		if (Plan == Plans.end())
		{
			Plans.push_back({{0, 1, Req.HeapClass}, {}});
			Plan = Plans.end() - 1;
		}
		auto& Ordered = Plan->ByOffset;
		for (auto Prior : Ordered)
		{
			const auto* Span = &Items[Prior];
			if (Span->Offset >= Item.Offset && Req.SizeBytes <= Span->Offset - Item.Offset) break;
			if (IsSingleQueueMask(Item.QueueMask) && Item.QueueMask == Span->QueueMask
				&& !RangesOverlap(Item.FirstPass, Item.LastPass, Span->FirstPass, Span->LastPass)) continue;
			const auto End = Span->Offset + Span->Required.SizeBytes;
			if (End <= Item.Offset) continue;
			const auto Mask = Req.Alignment - 1;
			if (End > UINT64_MAX - Mask) return false;
			Item.Offset = (End + Mask) & ~Mask;
		}
		if (Item.Offset > UINT64_MAX - Req.SizeBytes) return false;
		const auto End = Item.Offset + Req.SizeBytes;
		Plan->Required.SizeBytes = (std::max)(Plan->Required.SizeBytes, End);
		Plan->Required.Alignment = (std::max)(Plan->Required.Alignment, Req.Alignment);
		// Placement order follows size, not time. Mark the later user of shared bytes.
		for (auto Prior : Ordered)
		{
			auto* Span = &Items[Prior];
			if (Span->Offset >= End) break;
			if (Span->Offset + Span->Required.SizeBytes <= Item.Offset) continue;
			(Item.FirstPass > Span->LastPass ? Item : *Span).bOverlappedPrior = true;
		}
		const auto Position = std::upper_bound(Ordered.begin(), Ordered.end(), Item.Offset,
			[&](std::uint64_t Offset, auto Prior) { return Offset < Items[Prior].Offset; });
		Ordered.insert(Position, Index);
	}
	return true;
}

// Never retain a pointer into the bucket vector across insertions. Map nodes
// are stable, and the ordinal is unique even for coincident alias placements.
template<class THandle>
struct TPendingPlacement
{
	TRDGObjectBucket<THandle>* Bucket;
	std::size_t Ordinal;
	THandle* Output;
	void Publish(THandle Handle) const noexcept
	{
		Bucket->Items[Ordinal].Handle = Handle;
		*Output = Handle;
	}
};
} // namespace

bool FGraphCompiler::AllocateTransientResources(FRDGSlotState& State,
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
	// PresentSource stays alive through the end of the graph (present blit on Graphics queue).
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
	PreparePools(State, State.Order, false);
	// Probing a placement may itself allocate a temporary backend object.
	// Cache successful queries only, for this device session and descriptor.
	const auto Expired = [&State](const auto& Pair)
	{
		return State.Order - Pair.second.LastUsed >= KPooledResourceIdleRetireGraphs;
	};
	std::erase_if(TextureRequirements, Expired);
	std::erase_if(BufferRequirements, Expired);
	std::vector<FAliasItem> AliasCandidates;
	std::vector<std::uint32_t> PooledTexCandidates;
	std::vector<std::uint32_t> PooledBufCandidates;
	const auto Collect = [&](auto& Nodes, auto& Cache, auto& Pooled, auto Query,
		std::uint32_t& Count, bool bIsBuffer)
	{
		for (std::uint32_t Idx = 0; Idx < Nodes.size(); ++Idx)
		{
			auto& Node = Nodes[Idx];
			if (Node.bExternal || Node.FirstPass == UINT32_MAX) continue;
			++Count;
			const auto Key = ResourceKey(Node.Desc);
			auto It = Cache.find(Key);
			if (It == Cache.end())
			{
				++OutStats.PlacementQueryCount;
				const auto Required = (RHI->*Query)(Node.Desc);
				if (!Required.SizeBytes || !std::has_single_bit(Required.Alignment)) return false;
				It = Cache.emplace(Key, FRDGPlacementRequirement{Required, State.Order}).first;
			}
			It->second.LastUsed = State.Order;
			const auto& Required = It->second.Memory;
			Node.MemoryBytes = Required.SizeBytes;
			// Host accesses can outlive a GPU pass interval. All initialized inputs
			// coexist before submission, even on a backend that permits placing them.
			if (Required.HeapClass == ERHIHeapClass::Standalone
				|| (bIsBuffer && State.Buffers[Idx].Desc.Memory != ERHIMemoryUsage::GpuOnly))
			{
				Pooled.push_back(Idx);
				continue;
			}
			OutStats.UnaliasedTransientBytes += Required.SizeBytes;
			AliasCandidates.push_back({bIsBuffer, Idx, Node.FirstPass, Node.LastPass, Node.QueueMask, Required});
		}
		return true;
	};
	if (!Collect(State.Textures, TextureRequirements, PooledTexCandidates, &IRHI::GetTextureMemoryRequirements,
			OutStats.TransientTextureCount, false)
		|| !Collect(State.Buffers, BufferRequirements, PooledBufCandidates, &IRHI::GetBufferMemoryRequirements,
			OutStats.TransientBufferCount, true)) return false;

	if (!AliasCandidates.empty())
	{
		const auto Matches = [](const auto& A, const auto& B) { return A.SamePlacementInput(B); };
		OutStats.bReusedPlacementPlan = std::equal(AliasCandidates.begin(), AliasCandidates.end(),
			State.Layout.begin(), State.Layout.end(), Matches);
		if (!OutStats.bReusedPlacementPlan)
		{
			// Preserve the previous plan until the replacement is complete.
			std::vector<FHeapPlan> Plans;
			if (!PlanPlacement(AliasCandidates, Plans)) return false;
			State.Layout.swap(AliasCandidates);
			State.Plans.swap(Plans);
		}
		if (!BindPlacedResources(State, OutStats)) return false;
	}

	// Standalone allocations use the same per-slot ownership and eviction policy.
	const auto BindStandalone = [&](auto& Nodes, const auto& Candidates, auto& Buckets,
		auto Create, auto& Creates, auto& Reuses)
	{
		for (auto Idx : Candidates)
		{
			auto& Node = Nodes[Idx];
			auto& Entry = Buckets[{0, ResourceKey(Node.Desc)}].Take(State.Order);
			if (!Entry.Handle.IsValid())
			{
				Entry.Handle = (RHI->ResourceAccess().*Create)(Node.Desc);
				if (!Entry.Handle.IsValid()) return false;
				++Creates;
			}
			else ++Reuses;
			Node.RHIHandle = Entry.Handle;
		}
		return true;
	};
	if (!BindStandalone(State.Textures, PooledTexCandidates, State.Standalone.Textures,
			&IRHI::CreateTexture, Activity.TextureCreates, Activity.TextureReuses)
		|| !BindStandalone(State.Buffers, PooledBufCandidates, State.Standalone.Buffers,
			&IRHI::CreateBuffer, Activity.BufferCreates, Activity.BufferReuses)) return false;
	OutStats.Transient = Activity;
	return true;
}

bool FGraphCompiler::BindPlacedResources(FRDGSlotState& State, FRDGCompileStats& Stats)
{
	std::vector<FRHITexturePlacement> Textures;
	std::vector<FRHIBufferPlacement> Buffers;
	std::vector<TPendingPlacement<FRHITextureHandle>> PendingTextures;
	std::vector<TPendingPlacement<FRHIBufferHandle>> PendingBuffers;
	for (std::size_t PlanIndex = 0; PlanIndex < State.Plans.size(); ++PlanIndex)
	{
		const auto& Plan = State.Plans[PlanIndex];
		const auto& Required = Plan.Required;
		// Heap classes are opaque. The order of first use can change between graphs.
		auto It = std::find_if(State.AliasingHeaps.begin(), State.AliasingHeaps.end(), [&](const auto& Heap)
		{
			return Heap.Capacity.HeapClass == Required.HeapClass;
		});
		if (It == State.AliasingHeaps.end())
		{
			State.AliasingHeaps.emplace_back();
			It = State.AliasingHeaps.end() - 1;
			It->Capacity.HeapClass = Required.HeapClass;
		}
		auto& Heap = *It;
		Heap.LastUsed = State.Order;
		if (!Heap.Handle.IsValid() || Heap.Capacity.SizeBytes < Required.SizeBytes
			|| Heap.Capacity.Alignment < Required.Alignment)
		{
			const auto Replacement = RHI->CreateAliasingHeap(Required);
			if (!Replacement.IsValid()) return false;
			++Activity.HeapCreates;
			const auto Old = std::exchange(Heap.Handle, Replacement);
			Heap.Capacity = Required;
			if (Old.IsValid())
			{
				RetireObjects(Heap.Objects, State.Order, true);
				RHI->DestroyAliasingHeap(Old);
				++Activity.HeapDestroys;
			}
		}
		else ++Activity.HeapReuses;
		Stats.AliasedHeapBytes += Required.SizeBytes;

		Textures.clear();
		Buffers.clear();
		PendingTextures.clear();
		PendingBuffers.clear();
		for (const auto Index : Plan.ByOffset)
		{
			const auto& Item = State.Layout[Index];
			const auto Bind = [&](auto& Node, auto& Buckets, auto& Missing, auto& Pending, auto& Reuses)
			{
				Node.bAliased = true;
				Node.bNeedsAliasingBarrier = Item.bOverlappedPrior;
				Node.HeapOffset = Item.Offset;
				Node.HeapIndex = static_cast<std::uint32_t>(PlanIndex);
				auto& Bucket = Buckets[{Item.Offset, ResourceKey(Node.Desc)}];
				auto& Entry = Bucket.Take(State.Order);
				if (Entry.Handle.IsValid())
				{
					Node.RHIHandle = Entry.Handle;
					++Reuses;
					return;
				}
				Missing.push_back({Item.Offset, Node.Desc, {}});
				Pending.push_back({&Bucket, Bucket.Used - 1, &Node.RHIHandle});
			};
			if (Item.bIsBuffer)
				Bind(State.Buffers[Item.Index], Heap.Objects.Buffers, Buffers, PendingBuffers, Activity.BufferReuses);
			else
				Bind(State.Textures[Item.Index], Heap.Objects.Textures, Textures, PendingTextures, Activity.TextureReuses);
		}
		if (Textures.empty() && Buffers.empty()) continue;
		// All bookkeeping now exists. On failure RHI rolls back the entire
		// batch. Empty reservations are removed at the next use of this slot.
		if (!RHI->CreateAliasedResources(Heap.Handle, Textures, Buffers)) return false;
		for (std::size_t I = 0; I < Textures.size(); ++I) PendingTextures[I].Publish(Textures[I].Handle);
		for (std::size_t I = 0; I < Buffers.size(); ++I) PendingBuffers[I].Publish(Buffers[I].Handle);
		Activity.TextureCreates += Textures.size();
		Activity.BufferCreates += Buffers.size();
	}
	return true;
}

// ── Phase 2 compilation: barrier derivation & multi-queue batching ─────────────────────────

void FGraphCompiler::DeriveBarriersAndBatches(FRDGSlotState& State,
	std::span<const std::uint32_t> AlivePasses, FRDGCompileStats& OutStats)
{
	// An image has one layout across queues. Buffer accesses and same-state
	// hazards, however, need the history on the queue recording the barrier.
	// A concurrent read elsewhere cannot replace that local source scope.
	for (FRDGTextureNode& Tex : State.Textures)
	{
		Tex.TrackedState = Tex.InitialState;
		Tex.LastWrite.fill(IsTextureWriteHazardState(Tex.InitialState));
		if (!Tex.History) continue;
		for (const auto& V : Tex.History->Versions)
		{
			// A speculative reader may never execute its same-layout barrier.
			if (V.Producer != V.Submission && V.Submission->Status.load(std::memory_order_acquire) != ESubmitStatus::Accepted)
				continue;
			for (std::size_t Q = 0; Q < Tex.LastWrite.size(); ++Q)
				if (V.TouchedQueues & (1u << Q)) Tex.LastWrite[Q] = V.Writes[Q];
		}
	}
	for (FRDGBufferNode& Buf : State.Buffers)
	{
		Buf.TrackedStates.fill(Buf.InitialState);
		Buf.LastWrite.fill(IsBufferWriteHazardState(Buf.InitialState));
		if (!Buf.History) continue;
		for (const auto& V : Buf.History->Versions)
		{
			const bool Optional = V.Producer != V.Submission
				&& V.Submission->Status.load(std::memory_order_acquire) != ESubmitStatus::Accepted;
			for (std::size_t Q = 0; Q < Buf.TrackedStates.size(); ++Q)
			{
				if (!(V.TouchedQueues & (1u << Q))) continue;
				if (Optional)
				{
					// Buffer states are access scopes, not layouts. Keep the
					// previous source too in case this reader fails to submit.
					Buf.PendingReadScopes[Q] |= 1u << static_cast<unsigned>(V.BufferStates[Q]);
					continue;
				}
				Buf.PendingReadScopes[Q] = 0;
				Buf.TrackedStates[Q] = V.BufferStates[Q];
				Buf.LastWrite[Q] = V.Writes[Q];
			}
		}
	}

	State.CompiledBatches.clear();
	State.BatchCursors.clear();
	// Track the latest batch index already waited on per queue so consecutive passes on the same
	// queue don't re-wait older batches or silently drop waits beyond 4 entries.
	// A queue may keep appending independent passes until the other queue
	// consumes its signal, or it needs a new wait of its own.
	FPassPublication Publication;
	const bool MultiQueue = RHI->GetCapabilities().bSupportsAsyncComputeBatches;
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
		const std::size_t SelfQueueIdx = static_cast<std::size_t>(Pass.Queue);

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
			auto& LastWrite = Tex.LastWrite[SelfQueueIdx];
			auto& TrackedState = Tex.TrackedState;
			if (TrackedState != Acc.DesiredState
				|| (IsTextureWriteHazardState(Acc.DesiredState) && (Acc.bIsWrite || LastWrite)))
			{
				Pass.ImageBarriers.push_back({ Tex.RHIHandle, TrackedState, Acc.DesiredState });
				TrackedState = Acc.DesiredState;
			}
			LastWrite = Acc.bIsWrite;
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
			auto& LastWrite = Buf.LastWrite[SelfQueueIdx];
			auto& TrackedState = Buf.TrackedStates[SelfQueueIdx];
			auto Readers = std::exchange(Buf.PendingReadScopes[SelfQueueIdx], 0u);
			while (Readers)
			{
				const auto Source = static_cast<ERHIBufferState>(std::countr_zero(Readers));
				Readers &= Readers - 1;
				if (Source != TrackedState && (Source != Acc.DesiredState || Acc.bIsWrite))
					Pass.BufferBarriers.push_back({ Buf.RHIHandle, Source, Acc.DesiredState });
			}
			if (TrackedState != Acc.DesiredState
				|| (IsBufferWriteHazardState(Acc.DesiredState) && (Acc.bIsWrite || LastWrite)))
			{
				Pass.BufferBarriers.push_back({ Buf.RHIHandle, TrackedState, Acc.DesiredState });
				TrackedState = Acc.DesiredState;
			}
			LastWrite = Acc.bIsWrite;
		}

		if (bAsync)
		{
			++OutStats.AsyncComputePassCount;
		}

		// One ordered stream per queue. The latest required completion covers all earlier
		// dependencies on the same producer queue.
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

		const bool ExternalWait = Publication.Collect(State, Pass, MultiQueue,
			bHasNewCrossWait || AlreadyWaited != FRHISubmitBatch::KInvalidBatchIndex);
		if (ExternalWait) ++OutStats.CrossGraphWaitBatchCount;
		auto& Tail = OpenBatches[SelfQueueIdx];
		if (Tail == UINT32_MAX || bHasNewCrossWait || ExternalWait)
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
			State.Signals.emplace_back();
		}
		Pass.BatchIndex = Tail;
		Publication.Publish(State, Pass);
		++State.BatchCursors[Tail];
	}

	OutStats.SubmitBatchCount = static_cast<std::uint32_t>(State.CompiledBatches.size());
}

// ── Phase 2 compilation & parallel worker dispatch ─────────────────────────────────────────

namespace
{
// One worker owns this command list until End. Output positions, barriers
// and timestamps are fixed by the driver before any chunk becomes runnable.
FRHICommandListHandle RecordPass(IRHI& Rhi, FRDGSlotState& State, const FRDGPassNode& Pass,
	std::size_t Slot, std::size_t WorkerSlot, std::uint32_t IntervalCount) noexcept
{
	IRHICommandList* List = nullptr;
	bool Open = false;
	const auto Fail = [&](ERHIRecordingError Error) noexcept
	{
		// The join covers all chunks. Exactly one recorder writes the details,
		// and the result is invisible to consumers until the submit task publishes it.
		if (!State.bRecordFailed.exchange(true, std::memory_order_relaxed))
			State.Publication->Failure = {ERDGFailureStage::Recording, Pass.DeclaredIndex, Error};
		return FRHICommandListHandle{};
	};
	try
	{
		List = Rhi.AcquireCommandList(Slot, WorkerSlot, Pass.Queue);
		if (!List) return Fail(ERHIRecordingError::BackendFailure);
		List->Begin();
		Open = true;

		if (Pass.Interval == 0) List->ResetGpuIntervals(IntervalCount);
		if (Pass.Interval != UINT32_MAX)
			List->WriteGpuTimestamp(Pass.Interval, ERHITimestampPoint::Begin);
		if (Pass.bNeedsAliasingBarrier) List->MemoryAliasingBarrier();
		for (const auto& Barrier : Pass.ImageBarriers)
			List->TransitionTexture(Barrier.Texture, Barrier.OldState, Barrier.NewState);
		for (const auto& Barrier : Pass.BufferBarriers)
			List->BufferBarrier(Barrier.Buffer, Barrier.OldState, Barrier.NewState);

		const FPassBindings Bindings{State, Pass};
		Pass.Execute({List->PassCommands(), State.Output.Extent, Slot, State.GraphId,
			&FGraphCompiler::ResolveTexture, &Bindings, &FGraphCompiler::ResolveBuffer});

		if (Pass.Interval != UINT32_MAX)
			List->WriteGpuTimestamp(Pass.Interval, ERHITimestampPoint::End);
		Open = false;
		const auto Result = List->End();
		if (Bindings.bInvalidBinding) return Fail(ERHIRecordingError::InvalidArgument);
		return Result.Executable ? Result.Handle : Fail(Result.Error);
	}
	catch (...)
	{
		// A failed callback must leave the list closed before this slot can be recycled.
		if (Open)
		{
			try { (void)List->End(); }
			catch (...) {}
		}
	}
	const auto Error = List ? List->GetRecordingResult().Error : ERHIRecordingError::BackendFailure;
	return Fail(Error == ERHIRecordingError::None ? ERHIRecordingError::BackendFailure : Error);
}
} // namespace

bool FGraphCompiler::CompileAndDispatch(FTaskSystem& System, FGraphRecording& Draft,
	FTaskHandle TimingReadback, FTaskHandle PreviousOutput, FTaskHandle PreviousSubmit,
	const FSubmission& Status, std::atomic<std::uint32_t>* PendingAsyncCounter,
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
	State.bActive = false;
	FRDGCompileStats Stats{};
	Stats.DeclaredPassCount = static_cast<std::uint32_t>(State.Passes.size());

	std::vector<std::uint32_t> AlivePasses;
	ImportHistory(State);
	if (State.bBuildError) return false;
	BuildDependenciesAndCull(State, AlivePasses);
	if (State.bBuildError) return false;
	Stats.ExecutedPassCount = static_cast<std::uint32_t>(AlivePasses.size());
	Stats.CulledPassCount   = Stats.DeclaredPassCount - Stats.ExecutedPassCount;

	// The driver specializes only surviving raster passes. No pipeline creation
	// or cache access from graph construction or the recording workers.
	for (const auto Index : AlivePasses)
	{
		auto& Pass = State.Passes[Index];
		if (!Pass.Execute.PrepareForRecording())
		{
			MAHO_RDG_LOG(ELogLevel::Error, "Cannot prepare graphics pipeline for pass '" << Pass.Name << "'");
			return false;
		}
	}

	if (!AllocateTransientResources(State, AlivePasses, Stats))
	{
		return false;
	}

	// Culling, PSO preparation and placement use descriptors only. Join the
	// selected slot at the first CPU write or direct image acquisition.
	if (!Draft.Preparations.empty() || bDirect)
	{
		System.Wait(State.AdmissionHandle);
		if (!State.bAdmitted.load(std::memory_order_acquire)) return false;
		for (auto& Prepare : Draft.Preparations)
			if (!Prepare() || State.bBuildError) return false;
		Draft.Preparations.clear();
		if (bDirect && !AcquireOutput(PreviousOutput)) return false;
	}

	State.Publication = Status;
	DeriveBarriersAndBatches(State, AlivePasses, Stats);
	Stats.TimedPassCount = (std::min)(State.GpuIntervalCapacity,
		Stats.ExecutedPassCount - Stats.AsyncComputePassCount);
	if (Present.IsValid())
	{
		// The final transition is a live graphics pass. Name its exact batch so
		// no queue backend needs to infer an output from acquired resources.
		const auto BatchIndex = State.Passes.back().BatchIndex;
		const auto* Node = State.ResolveTextureNode(Present);
		const auto Texture = Node ? Node->RHIHandle : FRHITextureHandle{};
		if (BatchIndex >= State.CompiledBatches.size() || !Texture.IsValid()) return false;
		State.CompiledBatches[BatchIndex].Present = {
			bDirect ? ERHIPresentMode::Direct : ERHIPresentMode::Blit, Texture };
	}

	// Retain resource indices. Expand access names only if inspection is requested.
	FRDGGraphInspectSnapshot Snap{};
	std::vector<FInspectAccess> Accesses;
	Accesses.reserve(State.Passes.size());
	Snap.GraphId = State.GraphId;
	Snap.Slot        = ActiveSlot;
	Snap.Extent      = State.Output.Extent;
	Snap.Stats       = Stats;
	Snap.Passes.reserve(State.Passes.size());
	std::uint32_t ExecOrder = 0;
	for (std::uint32_t PIdx = 0; PIdx < State.Passes.size(); ++PIdx)
	{
		auto& P = State.Passes[PIdx];
		FRDGPassInspectInfo Info{};
		Info.Name                  = std::move(P.Name);
		Info.DeclaredIndex         = PIdx;
		Info.ExecOrder             = P.bAlive ? ExecOrder++ : UINT32_MAX;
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
			Accesses.push_back({ Acc.ResourceIndex, PIdx, Acc.bIsRead, Acc.bIsWrite });
		}
		for (const auto& Acc : P.BufferAccesses)
		{
			Accesses.push_back({ State.Textures.size() + Acc.ResourceIndex, PIdx, Acc.bIsRead, Acc.bIsWrite });
		}
		Snap.Passes.push_back(std::move(Info));
	}
	Snap.Resources.reserve(State.Textures.size() + State.Buffers.size());
	for (FRDGTextureNode& T : State.Textures)
	{
		FRDGResourceInspectInfo Info{};
		Info.Name       = std::move(T.Name);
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
	for (FRDGBufferNode& B : State.Buffers)
	{
		FRDGResourceInspectInfo Info{};
		Info.Name       = std::move(B.Name);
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

	// Prepare per-executed-pass command-list output array (address-stable for the graph's tasks).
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
	const auto IntervalCount = Stats.TimedPassCount;
	State.TimedPassNames.reserve(IntervalCount);
	const std::size_t Slot = ActiveSlot;
	const FTaskHandle Admission = State.AdmissionHandle;
	FRDGSlotState* StatePtr = &State;
	IRHI* Rhi = RHI;

	// Dependency indices and the diagnostic snapshot use declaration order.
	// Only after all of those reads can the live passes be compacted in place.
	std::erase_if(State.Passes, [](const auto& Pass) { return !Pass.bAlive; });
	for (auto& Pass : State.Passes)
	{
		Pass.CommandIndex = State.BatchCursors[Pass.BatchIndex]++;
		if (Pass.Queue == ERHIQueueType::Graphics && State.TimedPassNames.size() < IntervalCount)
		{
			Pass.Interval = static_cast<std::uint32_t>(State.TimedPassNames.size());
			State.TimedPassNames.push_back(Snap.Passes[Pass.DeclaredIndex].Name);
		}
		std::ranges::sort(Pass.TextureAccesses, {}, &FRDGTextureAccess::ResourceIndex);
		std::ranges::sort(Pass.BufferAccesses, {}, &FRDGBufferAccess::ResourceIndex);
	}
	if (State.bBuildError) return false;

	if (ExecCount)
	{
		// Bound scheduling overhead on large graphs while leaving several
		// chunks per worker to balance passes of unequal cost.
		const std::size_t Workers = (std::max)(std::size_t{1}, static_cast<std::size_t>(Pool->GetWorkerCount()));
		const std::size_t Grain = 1 + (ExecCount - 1) / (4 * Workers);
		State.RecordingDone = System.ParallelFor("RDG.Record", ExecCount, Grain,
			[&](FTaskBuilder& Task)
			{
				Task.DependsOn(Admission);
				// ParallelFor shares the move-only owner across all chunks. Its
				// lifetime covers the callbacks, including partial dispatch failure.
				return [Counter = FScopedAsyncTaskCounter(PendingAsyncCounter),
					Passes = std::move(State.Passes), StatePtr, Slot, Rhi, WorkerPool = Pool, IntervalCount]
					(std::size_t Begin, std::size_t End)
				{
					if (!StatePtr->bAdmitted.load(std::memory_order_acquire)) return;
					const auto WorkerSlot = WorkerPool->GetCurrentParallelSlot();
					for (auto Index = Begin; Index < End; ++Index)
					{
						const auto& Pass = Passes[Index];
						StatePtr->ExecutedCommandHandles[Pass.CommandIndex] =
							RecordPass(*Rhi, *StatePtr, Pass, Slot, WorkerSlot, IntervalCount);
					}
				};
			});
		if (!State.RecordingDone.IsValid()) return false;
	}

	FScopedAsyncTaskCounter SubmitCounter(PendingAsyncCounter);
	OutSubmitTaskHandle = System.AddTask("RDG.SubmitGraph",
		[this, Rhi, Slot, StatePtr, Admission, TimingReadback, PreviousSubmit,
			Uploads = std::move(State.PendingUploads),
			SubmitCounter = std::move(SubmitCounter)](FTaskBuilder& TaskBuilder) mutable
		{
			// An empty graph still has to finish admission. Other graphs wait
			// for the single recording join, which already depends on admission.
			TaskBuilder.DependsOn(StatePtr->RecordingDone.IsValid() ? StatePtr->RecordingDone : Admission);
			if (PreviousSubmit.IsValid()) TaskBuilder.DependsOn(PreviousSubmit);
			if (TimingReadback.IsValid()) TaskBuilder.DependsOn(TimingReadback);

			return FTaskCallable{
				[this, Rhi, Slot, StatePtr, Uploads = std::move(Uploads),
					SubmitCounter = std::move(SubmitCounter)]()
				{
				// The recording join covers every chunk and its captured pass list.
				// Empty graphs take the same path. GPU work never dereferences snapshots.
				StatePtr->ReleaseObjects();
				// A failed recording, missing task result or failed host write cancels
				// the entire graph. Never submit a subset with incomplete transitions.
				const auto& RhiBatches = StatePtr->CompiledBatches;
				auto& Result = *StatePtr->Publication;
				// AddTask may have to join this job before propagating an
				// exception. Its actual result still wins over draft cancellation.
				Result.Scheduled();
				using Stage = ERDGFailureStage;
				auto& Failure = Result.Failure;
				if (!StatePtr->bAdmitted.load(std::memory_order_acquire))
					Failure.Stage = Stage::Admission;
				else if (Failure.Stage == Stage::None && (HasLostHistory() || !StatePtr->ResolveWaits()))
					Failure.Stage = Stage::Dependency;
				else if (Failure.Stage == Stage::None && std::ranges::any_of(StatePtr->ExecutedCommandHandles,
					[](FRHICommandListHandle H) { return !H.IsValid(); }))
					Failure.Stage = Stage::Recording;

				if (Failure.Stage == Stage::None)
				{
					try
					{
						Failure.Stage = Stage::Upload;
						auto& Writes = StatePtr->HostWrites;
						Writes.reserve(Uploads.size());
						for (const auto& Upload : Uploads)
						{
							const auto& Node = StatePtr->Buffers[Upload.Index];
							if (Node.FirstPass != UINT32_MAX) Writes.push_back({Node.RHIHandle, Upload.Data});
						}
						if (Writes.empty() || Rhi->WriteHostBuffers(Writes))
						{
							Failure.Stage = Stage::Submission;
							auto& Points = StatePtr->ExportedPoints;
							Points.resize(std::ranges::any_of(RhiBatches, &FRHISubmitBatch::bExportPoint)
								? RhiBatches.size() : 0);
							// A throwing backend cannot prove that no commands reached the GPU.
							Result.DeviceResult.Status = ERHISubmitStatus::Failed;
							Result.DeviceResult = Rhi->SubmitBatches(Slot, RhiBatches, Points);
							if (Result.DeviceResult)
							{
								for (std::size_t I = 0; I < Points.size(); ++I)
									if (const auto& Signal = StatePtr->Signals[I]) Signal->Point = Points[I];
								Failure.Stage = Stage::None;
							}
						}
					}
					catch (...) {} // The active stage identifies the failing device call.
					StatePtr->HostWrites.clear();
				}
				const bool Accepted = Failure.Stage == Stage::None;
				// Submission jobs are ordered, including jobs already scheduled
				// before this failure. Never publish an unprovable rollback.
				if (!Accepted && Result.DeviceResult.Status != ERHISubmitStatus::NotSubmitted
					&& Result.DeviceResult.Status != ERHISubmitStatus::Rejected)
					bLostHistory.store(true, std::memory_order_release);
				Result.Status.store(Accepted ? ESubmitStatus::Accepted : ESubmitStatus::Failed,
					std::memory_order_release);
				if (!Accepted)
				{
					if (StatePtr->DirectSwapchainTarget.IsValid()) { Rhi->ReleaseSwapchainTexture(Slot); }
					MAHO_RDG_LOG(ELogLevel::Error, "Graph " << StatePtr->GraphId << " failed (stage="
						<< static_cast<unsigned>(Failure.Stage)
						<< ", pass=" << Failure.PassIndex
						<< ", recordingError=" << static_cast<unsigned>(Failure.RecordingError)
						<< ", slot=" << Slot << ")");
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

void FGraphCompiler::CollectGpuTimings(std::size_t Slot, std::uint64_t Source, std::vector<FRDGPassGpuTiming>& OutTimings)
{
	// Slot reuse waits for this task. Other slots can already be recording new graphs.
	const auto& State = Slots[Slot];
	if (!State.bAdmitted.load(std::memory_order_acquire)) return;

	const auto& Names = State.LastTimedPassNames;
	std::vector<FRHIGpuInterval> Intervals(Names.size());
	const auto Count = RHI->ReadGpuIntervals(Slot, Intervals);
	if (Count > Intervals.size())
	{
		MAHO_RDG_LOG(ELogLevel::Error, "RHI returned " << Count << " intervals for " << Intervals.size() << " slots");
		return;
	}
	OutTimings.reserve(Count);
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		const auto& Interval = Intervals[Index];
		if (Interval.bAvailable)
		{
			OutTimings.push_back({ Names[Index], Interval.Nanoseconds * 1e-6, Source });
		}
	}
}

bool FGraphRecording::SetPresentSource(FRDGTextureHandle Handle) noexcept
{
	if (!Handle.IsValid())
	{
		Active().PresentSource = {};
		return true;
	}
	if (Active().DirectSwapchainTarget.IsValid())
	{
		MAHO_RDG_LOG(ELogLevel::Error, "SetPresentSource cannot be combined with ImportSwapchainTexture on the same graph");
		return false;
	}
	if (Active().ResolveTextureNode(Handle) == nullptr)
	{
		return false;
	}
	Active().PresentSource = Handle;
	return true;
}

FRDGTextureHandle FGraphRecording::GetPresentSource() const noexcept
{
	return Active().PresentSource;
}

FRDGTextureHandle FGraphRecording::ImportSwapchainTexture()
{
	if (Data.DirectSwapchainTarget.IsValid()) return Data.DirectSwapchainTarget;
	if (!IsOpen() || Data.PresentSource.IsValid() || !Data.Output.Extent.Width || !Data.Output.Extent.Height
		|| Data.Output.Format == ERHIFormat::Unknown) return {};
	FRHITextureDesc Desc{};
	Desc.Width = Data.Output.Extent.Width;
	Desc.Height = Data.Output.Extent.Height;
	Desc.Format = Data.Output.Format;
	Desc.Usage = ERHITextureUsage::ColorAttachment;
	Desc.DebugName = "RDG.SwapchainBackbuffer";
	const auto Handle = CreateTransientTexture(Desc);
	if (!Handle.IsValid()) return {};
	Data.Textures[Handle.Index].bExternal = true;
	Data.DirectSwapchainTarget = Handle;
	return Handle;
}

FRHIExtent2D FGraphRecording::GetSwapchainExtent() const noexcept { return Data.Output.Extent; }
ERHIFormat FGraphRecording::GetSwapchainFormat() const noexcept { return Data.Output.Format; }
ERHISurfaceTransform FGraphRecording::GetSwapchainTransform() const noexcept { return Data.Output.Transform; }

bool FGraphRecording::Finalize()
{
	if (!IsOpen() || bInSetup || bConstructing || HasBuildError()) return false;
	auto& State = Data;
	const bool bDirect = State.DirectSwapchainTarget.IsValid();
	const auto Present = bDirect ? State.DirectSwapchainTarget : State.PresentSource;
	// Do not acquire a window image for a declaration with no producer.
	if (bDirect && State.Textures[Present.Index].Declaration.PassIndex == UINT32_MAX) return false;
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

	return true;
}

bool FGraphCompiler::AcquireOutput(FTaskHandle PreviousOutput)
{
	auto& State = Active();
	if (!State.DirectSwapchainTarget.IsValid()) return true;
	// Only direct output needs an image before recording. A prior blit may
	// still need to acquire its image as part of an earlier submission.
	if (PreviousOutput.IsValid()) TaskSystem->Wait(PreviousOutput);
	if (!State.bAdmitted.load(std::memory_order_acquire)) return false;
	auto& Target = State.Textures[State.DirectSwapchainTarget.Index];
	Target.RHIHandle = RHI->AcquireSwapchainTexture(ActiveSlot);
	const auto Live = RHI->GetSwapchainInfo();
	return Target.RHIHandle.IsValid() && Live.Extent == State.Output.Extent
		&& Live.Format == State.Output.Format && Live.Transform == State.Output.Transform;
}

FRHITextureHandle FGraphCompiler::ResolveTexture(const void* UserData, FRDGTextureHandle Handle) noexcept
{
	if (!UserData) return {};
	const auto& Local = *static_cast<const FPassBindings*>(UserData);
	return Local.Resolve(Local.Pass.TextureAccesses, Local.State.Textures, Handle);
}

FRHIBufferHandle FGraphCompiler::ResolveBuffer(const void* UserData, FRDGBufferHandle Handle, ERHIBufferState Expected) noexcept
{
	if (!UserData) return {};
	const auto& Local = *static_cast<const FPassBindings*>(UserData);
	return Local.Resolve(Local.Pass.BufferAccesses, Local.State.Buffers, Handle, Expected);
}

FRDGSlotState& FGraphCompiler::Active()
{
	return Slots[ActiveSlot];
}

const FRDGSlotState& FGraphCompiler::Active() const
{
	return Slots[ActiveSlot];
}

bool FGraphCompiler::GetLastCompiledGraphSnapshot(FRDGGraphInspectSnapshot& OutSnapshot) const
{
	const std::lock_guard Lock(SnapshotMutex);
	if (!LastGraphSnapshot.GraphId)
	{
		OutSnapshot = FRDGGraphInspectSnapshot{};
		return false;
	}
	OutSnapshot = LastGraphSnapshot;
	for (const auto& Access : LastInspectAccesses)
	{
		auto& Pass = OutSnapshot.Passes[Access.Pass];
		const auto& Name = OutSnapshot.Resources[Access.Resource].Name;
		if (Access.bRead) Pass.ReadResources.push_back(Name);
		if (Access.bWrite) Pass.WriteResources.push_back(Name);
	}
	return true;
}

FRDGResourceHistory* FGraphCompiler::FindTextureHistory(FRHITextureHandle Texture) noexcept
{
	const auto It = TextureHistory.find(Texture.Index);
	if (It == TextureHistory.end() || It->second.Generation != Texture.Generation) return nullptr;
	return &It->second;
}

} // namespace Maho::RDG
