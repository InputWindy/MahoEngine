// Adapted from Maho2 Render (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Two-phase compiled RDG builder: dynamically-sized frame DAG collection, dead-pass culling,
///        intra-frame transient memory aliasing, exact resource barrier derivation,
///        multi-queue (Graphics / AsyncCompute) cross-queue batching, and parallel worker
///        command recording.
#pragma once

#include <RDG/IRDG.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::RDG
{

inline constexpr std::size_t KMaxRDGFrameSlots = 16;

[[nodiscard]] bool SameTextureDesc(const FRHITextureDesc& Lhs, const FRHITextureDesc& Rhs) noexcept;

struct FRDGNamedTarget
{
	FRHITextureHandle Texture{};
	FRHITextureDesc   Desc{};
};

using FRDGNamedTargetResolver = bool (*)(const void* UserData, std::string_view Name,
	FRDGNamedTarget& OutTarget);

struct FRDGFrameDesc
{
	FTaskHandle                      PreviousOutput{};
	FRDGFrameOptions                Options{};
	FRHIExtent2D                     SwapchainExtent{};
	const void*                      NamedTargetUserData = nullptr;
	FRDGNamedTargetResolver          ResolveNamedTarget  = nullptr;
};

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

struct FRDGTextureNode
{
	std::string       Name;
	FRHITextureHandle RHIHandle{};
	FRHITextureDesc   Desc{};
	ERHITextureState  InitialState  = ERHITextureState::Undefined;
	ERHITextureState  TrackedState  = ERHITextureState::Undefined;
	std::array<bool, 2> LastWrite{};
	FRDGDeclaration   Declaration{};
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
	std::string      Name;
	FRHIBufferHandle RHIHandle{};
	FRHIBufferDesc   Desc{};
	ERHIBufferState  InitialState  = ERHIBufferState::Undefined;
	std::array<ERHIBufferState, 2> TrackedStates{};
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
	std::vector<TUniqueFunction<void(FTaskBuilder&)>> CpuClaimBinders;
	std::vector<FTaskHandle>                        CpuPredecessors;
	std::vector<std::uint32_t>                      Dependencies;     ///< Full execution-order dependencies (RAW/WAW/WAR + aliasing) for live passes
	std::vector<FRDGImageBarrier>                   ImageBarriers;
	std::vector<FRDGBufferBarrier>                  BufferBarriers;
	bool                                            bNeedsAliasingBarrier = false;
	std::uint32_t                                   ExecOrder  = UINT32_MAX;
	std::uint32_t                                   BatchIndex = UINT32_MAX;
	bool                                            bAlive     = false;
};

struct FRDGAliasingHeapSlot
{
	FRHIAliasingHeapHandle Handle{};
	FRHIMemoryRequirements Capacity{};
};

struct FRDGPooledTexture
{
	FRHITextureHandle Handle{};
	FRHITextureDesc   Desc{};
	std::uint64_t     LastUsedFrame = 0;
	bool              bInUse        = false;
};

struct FRDGPooledBuffer
{
	FRHIBufferHandle Handle{};
	FRHIBufferDesc   Desc{};
	std::uint64_t    LastUsedFrame = 0;
	bool             bInUse        = false;
};

struct FRDGBufferUpload
{
	std::uint32_t Index;
	std::vector<std::byte> Data;
};

struct FRDGSlotState
{
	std::vector<FRDGBufferUpload>    PendingUploads;
	std::vector<FRDGTextureNode>     Textures;
	std::vector<FRDGBufferNode>      Buffers;
	std::vector<FRDGPassNode>        Passes;

	// Resources created specifically for the current compiled frame (destroyed next time this slot runs).
	std::vector<FRHITextureHandle>   FrameAliasedTextures;
	std::vector<FRHIBufferHandle>    FrameAliasedBuffers;
	std::vector<FRDGAliasingHeapSlot> AliasingHeaps;

	// Fallback non-aliased transient pools (used for host-visible buffers or when aliasing isn't applicable).
	std::vector<FRDGPooledTexture>   PooledTextures;
	std::vector<FRDGPooledBuffer>    PooledBuffers;

	// Compiled execution outputs (populated during `CompileAndDispatch` and read by `RDG.SubmitFrame`).
	std::vector<FRHICommandListHandle> ExecutedCommandHandles;
	std::vector<FTaskHandle>           ExecutedTaskHandles;
	std::vector<FRHISubmitBatch>        CompiledBatches;
	std::vector<std::size_t>            BatchCursors;
	std::vector<std::string>           TimedPassNames;     ///< Names of passes that actually wrote GPU timestamps this round
	std::vector<std::string>           LastTimedPassNames; ///< Snapshot of previous round's `TimedPassNames` read by `RDG.ReadGpuTimings`
	std::uint32_t                      GpuIntervalCapacity = 0;

	std::uint64_t FrameGeneration = 0;
	FRHIExtent2D  Extent{};
	std::uint64_t FrameNumber = 0;
	FTaskHandle   AdmissionHandle{};
	bool          bAllowAsyncCompute = false;
	bool          bActive     = false;
	bool          bBuildError = false;
	std::atomic<bool> bRecordFailed{ false };
	std::atomic<bool> bAdmitted{ false };
	FRDGTextureHandle PresentSource{};
	FRDGTextureHandle DirectSwapchainTarget{};

	[[nodiscard]] FRDGTextureNode* ResolveTextureNode(FRDGTextureHandle Handle) noexcept
	{
		if (!Handle.IsValid() || Handle.Index >= Textures.size())
		{
			return nullptr;
		}
		FRDGTextureNode& Node = Textures[Handle.Index];
		return (FrameGeneration == Handle.Generation) ? &Node : nullptr;
	}

	[[nodiscard]] const FRDGTextureNode* ResolveTextureNode(FRDGTextureHandle Handle) const noexcept
	{
		return const_cast<FRDGSlotState*>(this)->ResolveTextureNode(Handle);
	}

	[[nodiscard]] FRDGBufferNode* ResolveBufferNode(FRDGBufferHandle Handle) noexcept
	{
		if (!Handle.IsValid() || Handle.Index >= Buffers.size())
		{
			return nullptr;
		}
		FRDGBufferNode& Node = Buffers[Handle.Index];
		return (FrameGeneration == Handle.Generation) ? &Node : nullptr;
	}

	[[nodiscard]] const FRDGBufferNode* ResolveBufferNode(FRDGBufferHandle Handle) const noexcept
	{
		return const_cast<FRDGSlotState*>(this)->ResolveBufferNode(Handle);
	}
};

[[nodiscard]] constexpr bool IsDepthTextureFormat(ERHIFormat Format) noexcept
{
	return Format == ERHIFormat::D32_SFloat || Format == ERHIFormat::D24_UNorm_S8_UInt;
}

class FRDGBuilder final : public IRDGBuilder
{
public:
	FRDGBuilder()           = default;
	~FRDGBuilder() override = default;

	FRDGBuilder(const FRDGBuilder&)            = delete;
	FRDGBuilder& operator=(const FRDGBuilder&) = delete;

	bool Initialize(IRHI& InRHI, const FWorkerPool& InPool, std::size_t FramesInFlight);
	void Shutdown();

	// Reset before AddTask. The admission task can finish before the driver calls BeginFrame.
	std::atomic<bool>* PrepareAdmission(std::size_t Slot) noexcept
	{
		Slots[Slot].bAdmitted.store(false, std::memory_order_release);
		return &Slots[Slot].bAdmitted;
	}

	/// Return the previous generation of this slot if it recorded GPU intervals.
	[[nodiscard]] std::uint64_t BeginFrame(FTaskSystem& System, std::size_t Slot, const FRDGFrameDesc& FrameDesc,
		FTaskHandle AdmissionHandle, std::uint64_t FrameNumber);
	void EndFrame();
	bool WaitForSlot() override;
	std::size_t GetFrameSlot() const noexcept override { return ActiveSlot; }

	/// @brief Phase 2: compiles the declared DAG (dead-pass culling, intra-frame transient memory
	///        aliasing, barrier derivation, multi-queue batching) and dispatches parallel recording
	///        tasks onto `System`. Returns `false` if compilation failed.
	[[nodiscard]] bool CompileAndDispatch(FTaskSystem& System, FTaskHandle TimingReadback, FTaskHandle PreviousSubmit,
		std::atomic<bool>* SubmitSucceededFlag, std::atomic<std::uint32_t>* PendingAsyncCounter,
		FTaskHandle& OutSubmitTaskHandle);

	/// @brief Releases any frame-owned state when a frame is aborted before compilation.
	void DiscardOpenFrame();
	[[nodiscard]] bool IsInSetup() const noexcept { return bInSetup; }
	[[nodiscard]] bool HasPresentation() const noexcept
	{
		return Active().DirectSwapchainTarget.IsValid() || Active().PresentSource.IsValid();
	}
	void RejectFrame() noexcept { Active().bBuildError = true; }

	// ── IRDGBuilder ────────────────────────────────────────────────────────────────────────

	bool AddPass(std::string_view Name,
		TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn,
		ERDGPassFlags Flags = ERDGPassFlags::None) override;
	FRDGTextureHandle CreateTransientTexture(const FRHITextureDesc& Desc) override;

	[[nodiscard]] FRDGTextureHandle ImportRenderTarget(std::string_view Name,
		ERHITextureState InitialState = ERHITextureState::Undefined) override;
	[[nodiscard]] FRDGTextureHandle ImportExternalTexture(std::string_view Name,
		FRHITextureHandle Texture, const FRHITextureDesc& Desc,
		ERHITextureState InitialState = ERHITextureState::ShaderRead) override;
	[[nodiscard]] FRHIExtent2D GetTextureExtent(FRDGTextureHandle Handle) const noexcept override;
	[[nodiscard]] ERHIFormat   GetTextureFormat(FRDGTextureHandle Handle) const noexcept override;

	FRDGBufferHandle CreateTransientBuffer(const FRHIBufferDesc& Desc,
		std::span<const std::byte> InitialData) override;
	[[nodiscard]] FRDGBufferHandle ImportExternalBuffer(std::string_view Name,
		FRHIBufferHandle Buffer, const FRHIBufferDesc& Desc,
		ERHIBufferState InitialState = ERHIBufferState::ShaderRead) override;
	[[nodiscard]] std::uint64_t GetBufferSize(FRDGBufferHandle Handle) const noexcept override;

	bool                               SetPresentSource(FRDGTextureHandle Handle) noexcept override;
	[[nodiscard]] FRDGTextureHandle    GetPresentSource() const noexcept override;
	[[nodiscard]] FRDGTextureHandle    ImportSwapchainTexture() override;
	[[nodiscard]] FRHIExtent2D         GetSwapchainExtent() const noexcept override;
	[[nodiscard]] ERHIFormat           GetSwapchainFormat() const noexcept override;
	[[nodiscard]] ERHISurfaceTransform GetSwapchainTransform() const noexcept override;
	[[nodiscard]] bool                 HasBuildError() const noexcept override { return Active().bBuildError; }

	// ── Internal accessors ─────────────────────────────────────────────────────────────────

	[[nodiscard]] std::size_t      GetTransientCreateCount() const noexcept { return TransientCreates; }
	[[nodiscard]] std::size_t      GetTransientReuseCount() const noexcept { return TransientReuses; }
	[[nodiscard]] std::size_t      GetTransientBufferCreateCount() const noexcept { return TransientBufferCreates; }
	[[nodiscard]] std::size_t      GetTransientBufferReuseCount() const noexcept { return TransientBufferReuses; }
	[[nodiscard]] FRDGCompileStats GetLastCompileStats() const noexcept
	{
		const std::lock_guard Lock(SnapshotMutex);
		return LastGraphSnapshot.Stats;
	}
	bool GetLastCompiledGraphSnapshot(FRDGGraphInspectSnapshot& OutSnapshot) const;

	static FRHITextureHandle ResolveTexture(const void* UserData, FRDGTextureHandle Handle) noexcept;
	static FRHIBufferHandle  ResolveBuffer(const void* UserData, FRDGBufferHandle Handle) noexcept;

	[[nodiscard]] std::uint64_t GetFrameGeneration() const noexcept { return LastGeneration; }
	void CollectGpuTimings(std::size_t Slot, std::vector<FRDGPassGpuTiming>& OutTimings);

private:
	class FPassSetup final : public IRDGPassBuilder
	{
	public:
		FPassSetup(FRDGSlotState& InState, FRDGPassNode& InPass)
			: State(InState)
			, Pass(InPass)
		{
		}

		bool ReadTexture(FRDGTextureHandle Handle, ERHITextureState DesiredState) override;
		bool WriteTexture(FRDGTextureHandle Handle, ERHITextureState DesiredState) override;
		bool ReadBuffer(FRDGBufferHandle Handle, ERHIBufferState DesiredState) override;
		bool WriteBuffer(FRDGBufferHandle Handle, ERHIBufferState DesiredState) override;
		void SetFlags(ERDGPassFlags Flags) noexcept override;
		void AddCpuClaim(TUniqueFunction<void(FTaskBuilder&)> BindFn) override;
		void DependsOnCpuTask(FTaskHandle Predecessor) override;
		[[nodiscard]] bool HasError() const noexcept override { return bError; }

	private:
		bool DeclareTexture(FRDGTextureHandle Handle, ERHITextureState Desired, bool bWrite);
		bool DeclareBuffer(FRDGBufferHandle Handle, ERHIBufferState Desired, bool bWrite);
		bool RejectAccess(const char* Kind, std::uint32_t Index);

		FRDGSlotState& State;
		FRDGPassNode&  Pass;
		bool           bError = false;
	};

	[[nodiscard]] static bool SameBufferDesc(const FRHIBufferDesc& Lhs, const FRHIBufferDesc& Rhs) noexcept;

	void ReleaseSlotFrameAliasedResources(FRDGSlotState& State);
	void BuildDependenciesAndCull(FRDGSlotState& State, std::vector<std::uint32_t>& OutAlivePasses);
	bool AllocateTransientResources(FRDGSlotState& State, std::span<const std::uint32_t> AlivePasses,
		FRDGCompileStats& OutStats);
	void DeriveBarriersAndBatches(FRDGSlotState& State, std::span<const std::uint32_t> AlivePasses,
		FRDGCompileStats& OutStats);

	[[nodiscard]] FRDGSlotState&       Active();
	[[nodiscard]] const FRDGSlotState& Active() const;

	IRHI*                   RHI                    = nullptr;
	const FWorkerPool*      Pool                   = nullptr;
	FTaskSystem*            TaskSystem             = nullptr;
	FTaskHandle             PreviousOutput{};
	const void*             NamedTargetUserData    = nullptr;
	FRDGNamedTargetResolver NamedTargetResolver    = nullptr;
	std::size_t             FrameSlotCount         = 0;
	std::size_t             ActiveSlot             = 0;
	// One sequence for every slot, retained across service Shutdown / Initialize.
	std::uint64_t           LastGeneration         = 0;
	std::size_t             TransientCreates       = 0;
	std::size_t             TransientReuses        = 0;
	std::size_t             TransientBufferCreates = 0;
	std::size_t             TransientBufferReuses  = 0;
	bool                    bInSetup              = false;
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

	std::array<FRDGSlotState, KMaxRDGFrameSlots> Slots{};
};

} // namespace Maho::RDG
