// Adapted from Maho2 Render (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Two-phase compiled RDG builder: dynamically-sized DAG collection, dead-pass culling,
///        intra-graph transient memory aliasing, exact resource barrier derivation,
///        multi-queue (Graphics / AsyncCompute) cross-queue batching, and parallel worker
///        command recording.
#pragma once

#include <RDG/IRDG.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <tuple>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Maho::RDG
{

inline constexpr std::size_t KMaxRDGSlots = 16;

[[nodiscard]] bool SameTextureDesc(const FRHITextureDesc& Lhs, const FRHITextureDesc& Rhs) noexcept;

[[nodiscard]] bool SameBufferDesc(const FRHIBufferDesc& Lhs, const FRHIBufferDesc& Rhs) noexcept;

struct FRDGNamedTarget
{
	FRHITextureHandle Texture{};
	FRHITextureDesc   Desc{};
	std::shared_ptr<void> Pin;
};

using FRDGNamedTargetResolver = bool (*)(const void* UserData, std::size_t Slot, std::string_view Name,
	FRDGNamedTarget& OutTarget);

struct FRDGImageBarrier
{
	FRHITextureHandle Texture{};
	ERHITextureState  OldState = ERHITextureState::Undefined;
	ERHITextureState  NewState = ERHITextureState::Undefined;
};

struct FRDGBufferBarrier
{
	FRHIBufferHandle Buffer{};
	ERHIBufferState  OldState = ERHIBufferState::Undefined;
	ERHIBufferState  NewState = ERHIBufferState::Undefined;
};

template <typename TState>
struct TRDGAccess
{
	std::uint32_t ResourceIndex;
	TState        DesiredState;
	bool          bIsWrite;
	bool          bIsRead;
	bool          bReadFirst;
};

using FRDGTextureAccess = TRDGAccess<ERHITextureState>;
using FRDGBufferAccess  = TRDGAccess<ERHIBufferState>;

// Setup is serial. Index the node's latest declaration without allocating
// per-pass lookup tables or retaining pointers into growing vectors.
struct FRDGDeclaration
{
	std::uint32_t PassIndex = UINT32_MAX;
	std::uint32_t AccessIndex = 0;
};

// A point is written only by the ordered submit task. Other graphs can
// compile and record against this reference before its native value exists.
using ESubmitStatus = ERDGSubmitStatus;
using FSubmission = std::shared_ptr<::Maho::Detail::FRDGSubmission>;

struct FRDGQueueSignal
{
	// Driver order on a single source queue, known even before the device point exists.
	std::pair<std::uint64_t, std::uint32_t> Sequence{};
	FRHIQueuePoint Point{};
	FSubmission Submission;
};

struct FRDGResourceVersion
{
	// Layout and its producer are inherited. Access scopes and access points
	// describe this submission only until the driver folds accepted versions.
	ERHITextureState Layout = ERHITextureState::Undefined;
	std::uint32_t TouchedQueues = 0;
	std::array<ERHIBufferState, 2> BufferStates{};
	std::array<bool, 2> Writes{};
	std::array<std::shared_ptr<FRDGQueueSignal>, 2> LastAccess;
	std::array<std::shared_ptr<FRDGQueueSignal>, 2> LastWriter;
	FSubmission Submission;
	FSubmission Producer; // Last content write or image layout transition.
};

struct FRDGResourceHistory
{
	std::uint32_t Generation = 0;
	ERHIBufferState InitialBufferState = ERHIBufferState::Undefined;
	// Folding speculative state must not make an old image capturable again.
	bool bLastAccessFailed = false;
	std::vector<FRDGResourceVersion> Versions;

	void Resolve(std::uint32_t Current);
	FRDGResourceVersion& Edit(const FSubmission& Status);
};

struct FRDGQueueWait
{
	std::uint32_t Batch;
	std::shared_ptr<FRDGQueueSignal> Source;
	bool bReader = false;
};

struct FRDGTextureNode
{
	FRDGResourceHistory* History = nullptr; // Driver only.

	std::string       Name;
	FRHITextureHandle RHIHandle{};
	FRHITextureDesc   Desc{};
	ERHITextureState  InitialState  = ERHITextureState::Undefined;
	ERHITextureState  TrackedState  = ERHITextureState::Undefined;
	std::array<bool, 2> LastWrite{};
	FRDGDeclaration   Declaration{};
	std::shared_ptr<void> TargetPin;
	bool              bExternal     = false; ///< True for NamedTargets & External imports (never culled/aliased)
	bool              bNamedTarget  = false; ///< First import pins this name to the resolved physical texture
	bool              bAliased      = false;
	bool              bNeedsAliasingBarrier = false; ///< True when this resource overlaps an earlier aliased resource's byte range
	std::uint32_t     FirstPass     = UINT32_MAX;
	std::uint32_t     LastPass      = 0;
	std::uint32_t     QueueMask     = 0; ///< Bitmask of ERHIQueueType values touching this resource
	std::uint64_t     HeapOffset    = 0;
	std::uint64_t     MemoryBytes   = 0;
	std::uint32_t     HeapIndex     = UINT32_MAX;
};

struct FRDGBufferNode
{
	FRDGResourceHistory* History = nullptr; // Driver only.

	std::string      Name;
	FRHIBufferHandle RHIHandle{};
	FRHIBufferDesc   Desc{};
	ERHIBufferState  InitialState  = ERHIBufferState::Undefined;
	std::array<ERHIBufferState, 2> TrackedStates{};
	std::array<std::uint32_t, 2> PendingReadScopes{};
	std::array<bool, 2> LastWrite{};
	FRDGDeclaration  Declaration{};
	bool             bExternal     = false;
	bool             bAliased      = false;
	bool             bNeedsAliasingBarrier = false; ///< True when this resource overlaps an earlier aliased resource's byte range
	std::uint32_t    FirstPass     = UINT32_MAX;
	std::uint32_t    LastPass      = 0;
	std::uint32_t    QueueMask     = 0; ///< Bitmask of ERHIQueueType values touching this resource
	std::uint64_t    HeapOffset    = 0;
	std::uint64_t    MemoryBytes   = 0;
	std::uint32_t    HeapIndex     = UINT32_MAX;
};

struct FRDGPassNode
{
	std::string                                     Name;
	ERDGPassFlags                                   Flags      = ERDGPassFlags::None;
	ERHIQueueType                                   Queue      = ERHIQueueType::Graphics;
	FRDGExecuteFn                                   Execute;
	std::vector<FRDGTextureAccess>                  TextureAccesses;
	std::vector<FRDGBufferAccess>                   BufferAccesses;
	std::vector<std::uint32_t>                      Dependencies;     ///< Full execution-order dependencies (RAW/WAW/WAR + aliasing) for live passes
	std::vector<FRDGImageBarrier>                   ImageBarriers;
	std::vector<FRDGBufferBarrier>                  BufferBarriers;
	bool                                            bNeedsAliasingBarrier = false;
	std::uint32_t                                   DeclaredIndex = UINT32_MAX;
	std::uint32_t                                   BatchIndex = UINT32_MAX;
	std::size_t                                     CommandIndex = 0;
	std::uint32_t                                   Interval   = UINT32_MAX;
	bool                                            bAlive     = false;
};

inline auto ResourceKey(const FRHITextureDesc& Desc) noexcept
{
	return std::tuple{Desc.Width, Desc.Height, Desc.Depth, Desc.ArrayLayers, Desc.MipLevels,
		Desc.Format, Desc.Usage, Desc.Dimension, Desc.SampleCount};
}

inline auto ResourceKey(const FRHIBufferDesc& Desc) noexcept
{
	return std::tuple{Desc.SizeBytes, Desc.Usage, Desc.Memory};
}

using FTextureKey = decltype(ResourceKey(FRHITextureDesc{}));
using FBufferKey = decltype(ResourceKey(FRHIBufferDesc{}));

struct FRDGPlacementRequirement
{
	FRHIMemoryRequirements Memory{};
	std::uint64_t LastUsed = 0;
};

// A bucket belongs to one physical heap generation (or the standalone pool).
// Distinct graph nodes at the same offset still need distinct physical objects.
template<class THandle>
struct TRDGObjectBucket
{
	struct FEntry
	{
		THandle Handle{};
		std::uint64_t LastUsed = 0;
	};
	std::vector<FEntry> Items;
	std::size_t Used = 0;

	FEntry& Take(std::uint64_t Order)
	{
		if (Used == Items.size()) Items.emplace_back();
		auto& Entry = Items[Used++];
		Entry.LastUsed = Order;
		return Entry;
	}
};

struct FRDGObjectPool
{
	std::map<std::pair<std::uint64_t, FTextureKey>, TRDGObjectBucket<FRHITextureHandle>> Textures;
	std::map<std::pair<std::uint64_t, FBufferKey>, TRDGObjectBucket<FRHIBufferHandle>> Buffers;
};

struct FRDGAliasingHeapSlot
{
	FRHIAliasingHeapHandle Handle{};
	FRHIMemoryRequirements Capacity{};
	std::uint64_t LastUsed = 0;
	FRDGObjectPool Objects;
};

struct FAliasItem
{
	bool bIsBuffer;
	std::uint32_t Index;
	std::uint32_t FirstPass;
	std::uint32_t LastPass;
	std::uint32_t QueueMask;
	FRHIMemoryRequirements Required;
	std::uint64_t Offset = 0;
	bool bOverlappedPrior = false;

	// Only placement inputs are compared. Object lookup always checks the full descriptor.
	bool SamePlacementInput(const FAliasItem& Other) const noexcept
	{
		return bIsBuffer == Other.bIsBuffer && Index == Other.Index && FirstPass == Other.FirstPass
			&& LastPass == Other.LastPass && QueueMask == Other.QueueMask
			&& Required.SizeBytes == Other.Required.SizeBytes && Required.Alignment == Other.Required.Alignment
			&& Required.HeapClass == Other.Required.HeapClass;
	}
};

struct FHeapPlan
{
	FRHIMemoryRequirements Required;
	std::vector<std::size_t> ByOffset;
};

struct FRDGBufferUpload
{
	std::uint32_t Index;
	std::vector<std::byte> Data;
};

struct FRDGGraphData
{
	std::vector<Detail::FRDGObject> Objects;

	// Later snapshots can refer to earlier ones. Never rely on container
	// destruction order or move the pointed-to objects during growth.
	void ReleaseObjects() noexcept
	{
		while (!Objects.empty()) Objects.pop_back();
	}

	std::vector<FRDGBufferUpload>    PendingUploads;
	std::vector<FRDGTextureNode>     Textures;
	std::vector<FRDGBufferNode>      Buffers;
	std::vector<FRDGPassNode>        Passes;

	std::uint64_t GraphId = 0;
	FRHISwapchainInfo Output{};
	bool          bAllowAsyncCompute = false;
	bool          bActive     = false;
	bool          bBuildError = false;
	FRDGTextureHandle PresentSource{};
	FRDGTextureHandle DirectSwapchainTarget{};

	[[nodiscard]] FRDGTextureNode* ResolveTextureNode(FRDGTextureHandle Handle) noexcept
	{
		if (!Handle.IsValid() || Handle.Index >= Textures.size())
		{
			return nullptr;
		}
		FRDGTextureNode& Node = Textures[Handle.Index];
		return (GraphId == Handle.Generation) ? &Node : nullptr;
	}

	[[nodiscard]] const FRDGTextureNode* ResolveTextureNode(FRDGTextureHandle Handle) const noexcept
	{
		return const_cast<FRDGGraphData*>(this)->ResolveTextureNode(Handle);
	}

	[[nodiscard]] FRDGBufferNode* ResolveBufferNode(FRDGBufferHandle Handle) noexcept
	{
		if (!Handle.IsValid() || Handle.Index >= Buffers.size())
		{
			return nullptr;
		}
		FRDGBufferNode& Node = Buffers[Handle.Index];
		return (GraphId == Handle.Generation) ? &Node : nullptr;
	}

	[[nodiscard]] const FRDGBufferNode* ResolveBufferNode(FRDGBufferHandle Handle) const noexcept
	{
		return const_cast<FRDGGraphData*>(this)->ResolveBufferNode(Handle);
	}
};

struct FRDGSlotState : FRDGGraphData
{
	// Pool ownership never crosses render slots. The plan retains no device handles.
	std::vector<FRDGAliasingHeapSlot> AliasingHeaps;
	FRDGObjectPool Standalone;
	std::vector<FAliasItem> Layout;
	std::vector<FHeapPlan> Plans;

	// Compiled execution outputs (populated during `CompileAndDispatch` and read by `RDG.SubmitGraph`).
	std::vector<FRHICommandListHandle> ExecutedCommandHandles;
	FTaskHandle                        RecordingDone{};
	std::vector<FRHISubmitBatch>        CompiledBatches;
	std::vector<FRHIQueuePoint>         ExportedPoints;
	std::vector<FRHIHostBufferWrite>    HostWrites;
	std::vector<std::size_t>            BatchCursors;
	FSubmission Publication;
	std::vector<std::shared_ptr<FRDGQueueSignal>> Signals;
	std::vector<FRDGQueueWait> Waits;
	std::vector<FSubmission> Prerequisites;

	[[nodiscard]] bool ResolveWaits() noexcept;
	std::vector<std::string>           TimedPassNames;     ///< Names of passes that actually wrote GPU timestamps this round
	std::vector<std::string>           LastTimedPassNames; ///< Snapshot of previous round's `TimedPassNames` read by `RDG.ReadGpuTimings`
	std::uint32_t                      GpuIntervalCapacity = 0;

	std::uint64_t Order = 0;
	FTaskHandle   AdmissionHandle{};
	std::atomic<bool> bRecordFailed{ false };
	std::atomic<bool> bAdmitted{ false };
};

[[nodiscard]] constexpr bool IsDepthTextureFormat(ERHIFormat Format) noexcept
{
	return Format == ERHIFormat::D32_SFloat || Format == ERHIFormat::D24_UNorm_S8_UInt;
}

// A declaration has no task-system pointer, GPU command lists or borrowed
// physical slot. The driver adopts its nodes only when Execute is called.
class FGraphRecording final : public ::Maho::Detail::IRDGRecording
{
public:
	FRDGGraphData Data;
	std::size_t Slot = 0;
	FRDGGraphOptions Options;
	const void* NamedTargetUserData = nullptr;
	FRDGNamedTargetResolver NamedTargetResolver = nullptr;
	std::vector<TUniqueFunction<bool()>> Preparations;

	[[nodiscard]] bool IsOpen() const noexcept override { return Data.bActive; }
	void Cancel() noexcept override
	{
		if (Submission) Submission->CancelDeclaration();
		if (!Data.bActive) return;
		Data.bActive = false;
		Data.Passes.clear();
		Data.Textures.clear();
		Data.Buffers.clear();
		Data.PendingUploads.clear();
		Preparations.clear();
		if (!bInSetup && !bConstructing) Data.ReleaseObjects();
	}
	// Keep small graphs allocation-free for lookups. Larger graphs index snapshots
	// on the builder only, without retaining the index through GPU submission.
	static constexpr std::size_t LinearLookupLimit = 16;
	std::unique_ptr<std::unordered_set<const void*>> ObjectIndex;
	const void* AllocObject(TUniqueFunction<Detail::FRDGObject()> Construct) noexcept override;
	bool OwnsObject(const void* Address) const noexcept override
	{
		if (ObjectIndex) return ObjectIndex->contains(Address);
		for (const auto& Object : Data.Objects)
			if (Object.get() == Address) return true;
		return false;
	}
	bool OnSlotReady(TUniqueFunction<bool()> Prepare) override
	{
		if (!Prepare) return false;
		Preparations.push_back(std::move(Prepare));
		return true;
	}
	[[nodiscard]] std::uint64_t GetGraphId() const noexcept override { return Data.GraphId; }
	[[nodiscard]] std::size_t GetSlot() const noexcept override { return Slot; }
	bool Finalize();
	// ── Graph recording ───────────────────────────────────────────────────────────────────

	bool AddPass(std::string_view Name,
		TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn,
		ERDGPassFlags Flags = ERDGPassFlags::None) override;
	FRDGTextureHandle CreateTransientTexture(const FRHITextureDesc& Desc) override;

	[[nodiscard]] FRDGTextureHandle ImportRenderTarget(std::string_view Name,
		ERHITextureState InitialState = ERHITextureState::Undefined) override;
	[[nodiscard]] FRDGTextureHandle ImportExternalTexture(std::string_view Name,
		FRHITextureHandle Texture, const FRHITextureDesc& Desc,
		ERHITextureState InitialState = ERHITextureState::ShaderRead) override;
	[[nodiscard]] std::optional<FRHITextureDesc> GetTextureDesc(FRDGTextureHandle Handle) const noexcept override;

	FRDGBufferHandle CreateTransientBuffer(const FRHIBufferDesc& Desc,
		std::span<const std::byte> InitialData) override;
	[[nodiscard]] FRDGBufferHandle ImportExternalBuffer(std::string_view Name,
		FRHIBufferHandle Buffer, const FRHIBufferDesc& Desc,
		ERHIBufferState InitialState = ERHIBufferState::ShaderRead) override;
	[[nodiscard]] std::uint64_t GetBufferSize(FRDGBufferHandle Handle) const noexcept override;
	[[nodiscard]] FRDGBufferWrites GetBufferWrites(FRDGBufferHandle Handle) const noexcept override;

	bool                               SetPresentSource(FRDGTextureHandle Handle) noexcept override;
	[[nodiscard]] FRDGTextureHandle    GetPresentSource() const noexcept override;
	[[nodiscard]] FRDGTextureHandle    ImportSwapchainTexture() override;
	[[nodiscard]] FRHIExtent2D         GetSwapchainExtent() const noexcept override;
	[[nodiscard]] ERHIFormat           GetSwapchainFormat() const noexcept override;
	[[nodiscard]] ERHISurfaceTransform GetSwapchainTransform() const noexcept override;
	[[nodiscard]] bool                 HasBuildError() const noexcept override { return Active().bBuildError; }

private:
	bool bInSetup = false;
	bool bConstructing = false;
	// A user constructor or setup can abort its builder. Its local captures
	// may still need the snapshots until the outermost call unwinds.
	struct FDeclarationScope
	{
		FGraphRecording& Graph;
		bool& Active;
		~FDeclarationScope()
		{
			Active = false;
			if (!Graph.Data.bActive && !Graph.bInSetup && !Graph.bConstructing)
				Graph.Data.ReleaseObjects();
		}
	};
	FRDGGraphData& Active() noexcept { return Data; }
	const FRDGGraphData& Active() const noexcept { return Data; }
	class FPassSetup final : public IRDGPassBuilder
	{
	public:
		FPassSetup(FRDGGraphData& InState, FRDGPassNode& InPass)
			: State(InState)
			, Pass(InPass)
		{
		}

		bool ReadTexture(FRDGTextureHandle Handle, ERHITextureState DesiredState) override;
		bool WriteTexture(FRDGTextureHandle Handle, ERHITextureState DesiredState) override;
		bool ReadBuffer(FRDGBufferHandle Handle, ERHIBufferState DesiredState) override;
		bool WriteBuffer(FRDGBufferHandle Handle, ERHIBufferState DesiredState) override;
		void SetFlags(ERDGPassFlags Flags) noexcept override;
		[[nodiscard]] bool HasError() const noexcept override { return bError; }

	private:
		bool DeclareTexture(FRDGTextureHandle Handle, ERHITextureState Desired, bool bWrite);
		bool DeclareBuffer(FRDGBufferHandle Handle, ERHIBufferState Desired, bool bWrite);
		bool RejectAccess(const char* Kind, std::uint32_t Index);

		FRDGGraphData& State;
		FRDGPassNode&  Pass;
		bool           bError = false;
	};


};

class FGraphCompiler final
{
public:
	FGraphCompiler()           = default;
	~FGraphCompiler() = default;

	FGraphCompiler(const FGraphCompiler&)            = delete;
	FGraphCompiler& operator=(const FGraphCompiler&) = delete;

	bool Initialize(IRHI& InRHI, const FWorkerPool& InPool, std::size_t InSlotCount);
	void Shutdown();

	// Reset before AddTask. The admission task can finish before the driver calls BeginGraph.
	std::atomic<bool>* PrepareAdmission(std::size_t Slot) noexcept
	{
		Slots[Slot].bAdmitted.store(false, std::memory_order_release);
		return &Slots[Slot].bAdmitted;
	}

	/// Return the previous generation of this slot if it recorded GPU intervals.
	[[nodiscard]] std::uint64_t BeginGraph(FTaskSystem& System, FGraphRecording& Recording,
		FTaskHandle AdmissionHandle, std::uint64_t Order);
	void EndGraph();
	[[nodiscard]] bool HasLostHistory() const noexcept { return bLostHistory.load(std::memory_order_acquire); }
	void ReleasePins(std::size_t Slot) noexcept
	{
		for (auto& Node : Slots[Slot].Textures) Node.TargetPin.reset();
	}

	/// @brief Phase 2: compiles the declared DAG (dead-pass culling, intra-graph transient memory
	///        aliasing, barrier derivation, multi-queue batching) and dispatches parallel recording
	///        tasks onto `System`. Returns `false` if compilation failed.
	[[nodiscard]] bool CompileAndDispatch(FTaskSystem& System, FGraphRecording& Draft,
		FTaskHandle TimingReadback, FTaskHandle PreviousOutput, FTaskHandle PreviousSubmit,
		const FSubmission& Status, std::atomic<std::uint32_t>* PendingAsyncCounter,
		FTaskHandle& OutSubmitTaskHandle);

	/// @brief Releases any graph-owned state when a graph is aborted before compilation.
	void DiscardGraph();
	[[nodiscard]] bool HasPresentation() const noexcept
	{
		return Active().DirectSwapchainTarget.IsValid() || Active().PresentSource.IsValid();
	}
	void RejectGraph() noexcept { Active().bBuildError = true; }

	// ── Internal accessors ─────────────────────────────────────────────────────────────────

	[[nodiscard]] FRDGTransientStats GetTransientStats() const noexcept
	{
		const std::lock_guard Lock(SnapshotMutex);
		return Totals;
	}
	[[nodiscard]] FRDGCompileStats GetLastCompileStats() const noexcept
	{
		const std::lock_guard Lock(SnapshotMutex);
		return LastGraphSnapshot.Stats;
	}
	bool GetLastCompiledGraphSnapshot(FRDGGraphInspectSnapshot& OutSnapshot) const;

	static FRHITextureHandle ResolveTexture(const void* UserData, FRDGTextureHandle Handle) noexcept;
	static FRHIBufferHandle  ResolveBuffer(const void* UserData, FRDGBufferHandle Handle, ERHIBufferState Expected) noexcept;

	void CollectGpuTimings(std::size_t Slot, std::uint64_t Source, std::vector<FRDGPassGpuTiming>& OutTimings);
	/// Driver only. An unseen or replaced texture has no state available for capture.
	[[nodiscard]] FRDGResourceHistory* FindTextureHistory(FRHITextureHandle Texture) noexcept;

private:
	void RetireObjects(FRDGObjectPool& PoolToTrim, std::uint64_t Order, bool All);
	void PreparePools(FRDGSlotState& State, std::uint64_t Order, bool All);
	void PublishTransientStats() noexcept;
	std::map<FTextureKey, FRDGPlacementRequirement> TextureRequirements;
	std::map<FBufferKey, FRDGPlacementRequirement> BufferRequirements;
	std::unordered_map<std::uint32_t, FRDGResourceHistory> TextureHistory;
	std::unordered_map<std::uint32_t, FRDGResourceHistory> BufferHistory;
	void ImportHistory(FRDGSlotState& State);
	bool AcquireOutput(FTaskHandle PreviousOutput);
	void BuildDependenciesAndCull(FRDGSlotState& State, std::vector<std::uint32_t>& OutAlivePasses);
	bool AllocateTransientResources(FRDGSlotState& State, std::span<const std::uint32_t> AlivePasses,
		FRDGCompileStats& OutStats);
	bool BindPlacedResources(FRDGSlotState& State, FRDGCompileStats& Stats);
	void DeriveBarriersAndBatches(FRDGSlotState& State, std::span<const std::uint32_t> AlivePasses,
		FRDGCompileStats& OutStats);

	[[nodiscard]] FRDGSlotState&       Active();
	[[nodiscard]] const FRDGSlotState& Active() const;

	IRHI*                   RHI                    = nullptr;
	const FWorkerPool*      Pool                   = nullptr;
	FTaskSystem*            TaskSystem             = nullptr;
	std::size_t             ActiveSlot             = 0;
	// A failed device submission may have changed layouts or left readers in
	// flight without exporting points. No later graph can infer a safe state.
	std::atomic<bool> bLostHistory{false};
	FRDGTransientStats Activity{};
	FRDGTransientStats Totals{};
	mutable std::mutex      SnapshotMutex;
	struct FInspectAccess
	{
		std::size_t Resource;
		std::uint32_t Pass;
		bool bRead;
		bool bWrite;
	};
	FRDGGraphInspectSnapshot LastGraphSnapshot{};
	std::vector<FInspectAccess> LastInspectAccesses;

	std::array<FRDGSlotState, KMaxRDGSlots> Slots{};
};

} // namespace Maho::RDG
