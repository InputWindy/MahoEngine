// Adapted from Maho2 Render (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Two-phase compiled Render Dependency Graph (`IRDGPassBuilder` / `IRDGBuilder` / `FRDGFrame` / `IRDGService`).
///
/// This header is PURE MECHANISM shared by 2D sprite pipelines, declarative UI, mobile forward 3D,
/// PC GPU-driven rendering, and off-screen compute/bake tasks:
///   - Two-phase DAG compilation: `AddPass` declares resources & closures into a dynamically-sized
///     graph, then `FRDGFrame::Submit()` compiles the whole frame (dead-pass culling, intra-frame
///     transient memory aliasing, exact image/buffer barrier derivation, and multi-queue Graphics /
///     AsyncCompute cross-queue batching) before dispatching parallel command recording onto
///     the driving `FTaskSystem`;
///   - Move-only RAII frame scope (`FRDGFrame` returned by `IRDGService::BeginFrame`): callers own
///     control flow directly via `IRDGBuilder` and close with `Submit()` (or auto-abort on scope exit);
///   - Named persistent render targets (per-ring-slot), frame-local transient texture/buffer pools
///     with intra-frame aliasing, and externally owned texture/buffer imports;
///   - Content-hashed graphics/compute PSO cache and asynchronous per-pass GPU timing.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <RHI/IRHI.h>
#include <Runtime/Async/TaskSystem.h>
#include <Runtime/Async/UniqueFunction.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief Queue selection for one frame. Only passes that request async compute can use it.
enum class ERDGQueuePolicy : std::uint8_t
{
	GraphicsOnly,
	AllowAsyncCompute,
};

/// @brief Independent scheduling and measurement choices for one frame.
struct FRDGFrameOptions
{
	ERDGQueuePolicy QueuePolicy = ERDGQueuePolicy::AllowAsyncCompute;
	/// Measure graphics passes up to the device limit. Disabling also invalidates
	/// previously reported and outstanding measurements across all frame slots.
	bool bGpuTimings = true;
};

/// @brief Optional flags on an RDG pass (`IRDGBuilder::AddPass`).
enum class ERDGPassFlags : std::uint32_t
{
	None         = 0,
	/// @brief Request the compute queue. The pass runs on graphics if the frame or device disallows it.
	AsyncCompute = 1u << 0,
	/// @brief Keep the pass for an explicit side effect. Required for read-only or
	/// command-only passes with no declared output consumed by the graph or host.
	NeverCull    = 1u << 1,
};

[[nodiscard]] constexpr ERDGPassFlags operator|(ERDGPassFlags Lhs, ERDGPassFlags Rhs) noexcept
{
	return static_cast<ERDGPassFlags>(static_cast<std::uint32_t>(Lhs) | static_cast<std::uint32_t>(Rhs));
}

[[nodiscard]] constexpr bool HasFlag(ERDGPassFlags Value, ERDGPassFlags Flag) noexcept
{
	const std::uint32_t Bits = static_cast<std::uint32_t>(Flag);
	return Bits != 0 && (static_cast<std::uint32_t>(Value) & Bits) == Bits;
}

/// @brief Compile-time observables from the most recent `FRDGFrame::Submit()`.
struct FRDGCompileStats
{
	std::uint32_t DeclaredPassCount        = 0;
	std::uint32_t ExecutedPassCount        = 0;
	std::uint32_t CulledPassCount          = 0;
	std::uint32_t AsyncComputePassCount    = 0;
	std::uint32_t TimedPassCount           = 0; ///< Graphics intervals scheduled, including zero-duration samples.
	std::uint32_t SubmitBatchCount         = 0;
	std::uint32_t TransientTextureCount    = 0;
	std::uint32_t TransientBufferCount     = 0;
	std::uint64_t UnaliasedTransientBytes  = 0;
	std::uint32_t PlacementQueryCount      = 0; ///< Distinct backend queries for this graph.
	std::uint64_t AliasedHeapBytes         = 0;
};

/// @brief One RDG pass's real GPU execution duration (milliseconds) from hardware timestamp queries.
struct FRDGPassGpuTiming
{
	std::string PassName;
	double      DurationMs = 0.0;
};

/// @brief Read-only diagnostic snapshot of one compiled RDG pass (for Agent/Profiler inspection).
struct FRDGPassInspectInfo
{
	std::string                Name;
	std::uint32_t              DeclaredIndex      = 0;
	std::uint32_t              ExecOrder          = UINT32_MAX;
	std::uint32_t              BatchIndex         = UINT32_MAX;
	ERHIQueueType              Queue              = ERHIQueueType::Graphics;
	ERDGPassFlags              Flags              = ERDGPassFlags::None;
	bool                       bAlive             = false;
	bool                       bNeedsAliasingBarrier = false;
	std::uint32_t              ImageBarrierCount  = 0;
	std::uint32_t              BufferBarrierCount = 0;
	std::vector<std::uint32_t> Dependencies;
	std::vector<std::string>   ReadResources;
	std::vector<std::string>   WriteResources;
};

/// @brief Read-only diagnostic snapshot of one RDG transient/imported resource.
struct FRDGResourceInspectInfo
{
	std::string   Name;
	bool          bIsTexture       = true;
	bool          bExternal        = false;
	bool          bAliased         = false;
	std::uint32_t Width            = 0;
	std::uint32_t Height           = 0;
	ERHIFormat    Format           = ERHIFormat::Unknown;
	std::uint64_t SizeBytes        = 0;
	std::uint32_t FirstPass        = UINT32_MAX;
	std::uint32_t LastPass         = 0;
	std::uint32_t HeapIndex        = UINT32_MAX;
	std::uint64_t HeapOffset       = 0;
};

/// @brief Complete read-only snapshot of the most recently compiled RDG frame.
struct FRDGGraphInspectSnapshot
{
	std::uint64_t                        FrameNumber = 0;
	std::size_t                          Slot        = 0;
	FRHIExtent2D                         Extent{};
	FRDGCompileStats                     Stats{};
	std::vector<FRDGPassInspectInfo>     Passes;
	std::vector<FRDGResourceInspectInfo> Resources;
};

/// @brief Named persistent render target descriptor for introspection.
struct FRDGNamedTargetInspectInfo
{
	std::string  Name;
	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;
	ERHIFormat    Format = ERHIFormat::Unknown;
};

/// @brief Generation-checked RDG texture handle owned/tracked by the frame graph.
struct FRDGTextureHandle
{
	std::uint32_t Index      = 0;
	std::uint64_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FRDGTextureHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FRDGTextureHandle&) const noexcept = default;
};

/// @brief Generation-checked RDG buffer handle owned/tracked by the frame graph.
struct FRDGBufferHandle
{
	std::uint32_t Index      = 0;
	std::uint64_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FRDGBufferHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FRDGBufferHandle&) const noexcept = default;
};

/// @brief Valid only during the execute callback. Resolve only handles declared
/// by this pass. A stale or undeclared lookup returns an invalid handle and
/// rejects the frame even if the callback ignores the error.
struct FRDGPassContext
{
	IRHICommandList& CommandList;
	FRHIExtent2D     ViewportExtent{};
	std::size_t      Slot        = 0;
	std::uint64_t    FrameNumber = 0;

	FRHITextureHandle (*ResolveTexture)(const void* UserData, FRDGTextureHandle Handle) = nullptr;
	const void*         ResolveUserData                                                 = nullptr;
	FRHIBufferHandle  (*ResolveBuffer)(const void* UserData, FRDGBufferHandle Handle)   = nullptr;

	[[nodiscard]] FRHITextureHandle GetRHITexture(FRDGTextureHandle Handle) const noexcept
	{
		return (ResolveTexture != nullptr) ? ResolveTexture(ResolveUserData, Handle) : FRHITextureHandle{};
	}

	[[nodiscard]] FRHIBufferHandle GetRHIBuffer(FRDGBufferHandle Handle) const noexcept
	{
		return (ResolveBuffer != nullptr) ? ResolveBuffer(ResolveUserData, Handle) : FRHIBufferHandle{};
	}
};

using FRDGExecuteFn = TUniqueFunction<void(const FRDGPassContext&)>;

/// @brief Setup-time view of one pass: declares RDG resource reads/writes and pass flags.
/// A pass must use one concrete state per resource. Duplicate declarations in that
/// state merge after resolving write defaults. Both read and write intent survive,
/// along with the first access (e.g. a present source must be written before use).
/// A stale handle, invalid access or conflicting state fails setup and the frame.
/// Use separate passes for state changes. RDG emits barriers only between passes.
class IRDGPassBuilder
{
public:
	virtual ~IRDGPassBuilder() = default;

	/// @brief Declares a texture read in `DesiredState`. Returns false on stale handle.
	virtual bool ReadTexture(FRDGTextureHandle Handle,
		ERHITextureState DesiredState = ERHITextureState::ShaderRead) = 0;

	/// @brief Declares a texture write in `DesiredState` (`Undefined` derives Color/Depth attachment).
	///        Consecutive passes writing in `StorageWrite` get a write-after-write barrier.
	///        Returns false on stale handle.
	virtual bool WriteTexture(FRDGTextureHandle Handle,
		ERHITextureState DesiredState = ERHITextureState::Undefined) = 0;

	/// @brief Declares a buffer read in `DesiredState`. Returns false on stale handle.
	virtual bool ReadBuffer(FRDGBufferHandle Handle,
		ERHIBufferState DesiredState = ERHIBufferState::ShaderRead) = 0;

	/// @brief Declares a buffer write in `DesiredState` (`Undefined` defaults to `StorageReadWrite`).
	///        Same-state consecutive writes automatically emit a write-after-write barrier.
	///        Returns false on stale handle.
	virtual bool WriteBuffer(FRDGBufferHandle Handle,
		ERHIBufferState DesiredState = ERHIBufferState::StorageReadWrite) = 0;

	/// @brief Marks this pass with `ERDGPassFlags` (e.g. `AsyncCompute`, `NeverCull`).
	virtual void SetFlags(ERDGPassFlags Flags) noexcept = 0;

	/// @brief Declares a CPU-side `FMemoryAccessLedger` claim for this pass's recording task.
	///        Staged during Phase 1 (`AddPass`) and forwarded to `FTaskBuilder` only if the pass
	///        survives dead-pass culling during `FRDGFrame::Submit()`.
	/// @note  Prefer `ReadCpu` / `WriteCpu` / `ReadCpuSpan` / `WriteCpuSpan` for typed claims.
	///        Callers submitting CPU producer tasks that this pass reads must submit those tasks
	///        before `FRDGFrame::Submit()`, and any subsequent CPU writer overwriting the same
	///        memory after `FRDGFrame::Submit()`.
	virtual void AddCpuClaim(TUniqueFunction<void(FTaskBuilder&)> BindFn) = 0;

	/// @brief Adds an explicit CPU predecessor `FTaskHandle` that this pass's recording task must
	///        wait on (forwarded to `FTaskBuilder::DependsOn` only if the pass survives culling).
	virtual void DependsOnCpuTask(FTaskHandle Predecessor) = 0;

	/// @brief Typed helper: declares a CPU-side `TRead` dependency bridged into `FTaskSystem`.
	template <typename TTag = void, typename T>
	[[nodiscard]] TRead<std::remove_cvref_t<T>, TTag> ReadCpu(const T& Object)
	{
		using FValue = std::remove_cvref_t<T>;
		TRead<FValue, TTag> Handle(Object);
		const FValue* Ptr = Handle.Raw();
		AddCpuClaim([Ptr](FTaskBuilder& Builder) { (void)Builder.Read<TTag>(*Ptr); });
		return Handle;
	}

	template <typename TTag = void, typename T>
	void ReadCpu(const T&&) = delete;

	/// @brief Typed helper: declares a CPU-side `TWrite` dependency bridged into `FTaskSystem`.
	template <typename TTag = void, typename T>
	[[nodiscard]] TWrite<std::remove_cvref_t<T>, TTag> WriteCpu(T& Object)
	{
		using FValue = std::remove_cvref_t<T>;
		TWrite<FValue, TTag> Handle(Object);
		FValue* Ptr = Handle.Raw();
		AddCpuClaim([Ptr](FTaskBuilder& Builder) { (void)Builder.Write<TTag>(*Ptr); });
		return Handle;
	}

	/// @brief Typed helper: declares a CPU-side `TReadSpan` dependency bridged into `FTaskSystem`.
	template <typename TTag = void, typename T, std::size_t Extent = std::dynamic_extent>
	[[nodiscard]] TReadSpan<std::remove_cv_t<T>, TTag> ReadCpuSpan(std::span<T, Extent> Span)
	{
		auto Handle = ::Maho::ReadSpan<TTag>(Span);
		std::span<const std::remove_cv_t<T>> DynamicSpan(Span.data(), Span.size());
		AddCpuClaim([DynamicSpan](FTaskBuilder& Builder) { (void)Builder.ReadSpan<TTag>(DynamicSpan); });
		return Handle;
	}

	template <typename TTag = void, typename TContainer>
		requires requires(const TContainer& C) { std::data(C); std::size(C); }
	[[nodiscard]] auto ReadCpuSpan(const TContainer& Container)
	{
		auto Handle = ::Maho::ReadSpan<TTag>(Container);
		std::span<const std::remove_cv_t<std::remove_pointer_t<decltype(std::data(Container))>>> DynamicSpan(
			std::data(Container), std::size(Container));
		AddCpuClaim([DynamicSpan](FTaskBuilder& Builder) { (void)Builder.ReadSpan<TTag>(DynamicSpan); });
		return Handle;
	}

	template <typename TTag = void, typename TContainer>
		requires (!std::ranges::borrowed_range<TContainer>)
	void ReadCpuSpan(const TContainer&&) = delete;

	/// @brief Typed helper: declares a CPU-side `TWriteSpan` dependency bridged into `FTaskSystem`.
	template <typename TTag = void, typename T, std::size_t Extent = std::dynamic_extent>
	[[nodiscard]] TWriteSpan<T, TTag> WriteCpuSpan(std::span<T, Extent> Span)
	{
		auto Handle = ::Maho::WriteSpan<TTag>(Span);
		std::span<T> DynamicSpan(Span.data(), Span.size());
		AddCpuClaim([DynamicSpan](FTaskBuilder& Builder) { (void)Builder.WriteSpan<TTag>(DynamicSpan); });
		return Handle;
	}

	template <typename TTag = void, typename TContainer>
		requires requires(TContainer& C) { std::data(C); std::size(C); }
	[[nodiscard]] auto WriteCpuSpan(TContainer& Container)
	{
		auto Handle = ::Maho::WriteSpan<TTag>(Container);
		std::span<std::remove_pointer_t<decltype(std::data(Container))>> DynamicSpan(
			std::data(Container), std::size(Container));
		AddCpuClaim([DynamicSpan](FTaskBuilder& Builder) { (void)Builder.WriteSpan<TTag>(DynamicSpan); });
		return Handle;
	}

	/// @brief True if any declaration in this pass failed (e.g. stale handle).
	[[nodiscard]] virtual bool HasError() const noexcept = 0;
};

/// @brief Frame-local RDG builder returned inside `FRDGFrame`.
class IRDGBuilder
{
public:
	virtual ~IRDGBuilder() = default;

	/// @brief Driver only. Join this slot's admission before CPU writes to reused mapped
	/// buffers. Declaration and worker recording do not need an explicit wait.
	[[nodiscard]] virtual bool WaitForSlot() = 0;
	/// @brief Device slot of this frame, independent of the CPU task ring depth.
	[[nodiscard]] virtual std::size_t GetFrameSlot() const noexcept = 0;

	/// @brief Declares one render or compute pass in the frame DAG.
	///        Setup and CPU claim callbacks run synchronously on the driver. They may not
	///        re-enter pass registration, frame lifetime or service shutdown. Execute only
	///        records commands on the assigned worker. These constraints include destructors.
	///        Returns `true` when setup succeeded; returns `false` and marks the frame faulted on error.
	virtual bool AddPass(std::string_view Name,
		TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn,
		ERDGPassFlags Flags = ERDGPassFlags::None) = 0;

	virtual FRDGTextureHandle CreateTransientTexture(const FRHITextureDesc& Desc) = 0;

	/// @brief Resolves a name on first import and pins that version for this frame. Importing a
	/// physical resource twice reuses its node. Conflicting descriptors or explicit states fault
	/// the frame. Undefined is unspecified when merging with an explicit initial state.
	/// @param InitialState Defaults to `Undefined` (discard previous contents); pass the prior state
	///                     (e.g. `ShaderRead` or `ColorAttachment`) to preserve cross-frame history.
	[[nodiscard]] virtual FRDGTextureHandle ImportRenderTarget(std::string_view Name,
		ERHITextureState InitialState = ERHITextureState::Undefined) = 0;
	[[nodiscard]] virtual FRDGTextureHandle ImportExternalTexture(std::string_view Name,
		FRHITextureHandle Texture, const FRHITextureDesc& Desc,
		ERHITextureState InitialState = ERHITextureState::ShaderRead) = 0;
	[[nodiscard]] virtual FRHIExtent2D      GetTextureExtent(FRDGTextureHandle Handle) const noexcept = 0;
	[[nodiscard]] virtual ERHIFormat        GetTextureFormat(FRDGTextureHandle Handle) const noexcept = 0;

	/// Optional data initializes a prefix of a CpuToGpu buffer. RDG copies the bytes
	/// immediately, then writes only live buffers after admission, before submission.
	/// Bytes outside the prefix are unspecified. A failed upload cancels the entire submit.
	virtual FRDGBufferHandle CreateTransientBuffer(const FRHIBufferDesc& Desc,
		std::span<const std::byte> InitialData = {}) = 0;
	[[nodiscard]] virtual FRDGBufferHandle ImportExternalBuffer(std::string_view Name,
		FRHIBufferHandle Buffer, const FRHIBufferDesc& Desc,
		ERHIBufferState InitialState = ERHIBufferState::ShaderRead) = 0;
	[[nodiscard]] virtual std::uint64_t    GetBufferSize(FRDGBufferHandle Handle) const noexcept = 0;

	/// @brief Names the RDG texture this frame's present pass will blit to the swapchain.
	///        Starts invalid every frame; leaving it unset performs an off-screen submit with no present.
	///        Passing a stale handle returns false and does not overwrite a valid present source.
	///        A source imported as Undefined or created transiently must be written before it is read.
	virtual bool                      SetPresentSource(FRDGTextureHandle Handle) noexcept = 0;
	[[nodiscard]] virtual FRDGTextureHandle GetPresentSource() const noexcept = 0;

	/// @brief Imports the acquired swapchain backbuffer directly into this frame's DAG so a pass can
	///        render straight to it without an extra full-screen present blit (optimal on mobile TBDR & 2D).
	/// @return A valid RDG texture handle (initial state `Undefined`, automatically transitioned to
	///         `Present` at frame end), or an invalid handle if headless / minimized / unavailable.
	///         Mutually exclusive with `SetPresentSource()` on the same frame. The first
	///         use must write a color attachment on graphics. Abort an unused acquisition.
	[[nodiscard]] virtual FRDGTextureHandle ImportSwapchainTexture() = 0;

	[[nodiscard]] virtual FRHIExtent2D      GetSwapchainExtent() const noexcept = 0;
	[[nodiscard]] virtual ERHIFormat        GetSwapchainFormat() const noexcept = 0;
	[[nodiscard]] virtual ERHISurfaceTransform GetSwapchainTransform() const noexcept = 0;

	/// @brief True if any pass/barrier/budget fault occurred while building this frame.
	///        When true, the frame submit is aborted rather than submitting a partial graph to the GPU.
	[[nodiscard]] virtual bool HasBuildError() const noexcept = 0;
};

class IRDGService;

/// @brief Move-only RAII scope for one open RDG frame (`IRDGService::BeginFrame`).
///
/// Use `operator->` / `operator*` / `Get()` to declare resources and passes on `IRDGBuilder`, then
/// call `Submit()` to schedule present/submission and close the frame. Leaving scope without calling
/// `Submit()` (or calling `Abort()`) safely drains any already-enqueued tasks for the slot without
/// submitting a partial frame to the GPU. Keep the service lease alive for the entire scope.
/// Move, declare, close and shut down on the driving thread. Shutdown invalidates even a moved
/// scope. Builder references are only valid until the scope closes or is invalidated.
class FRDGFrame final
{
public:
	FRDGFrame() noexcept = default;
	FRDGFrame(const FRDGFrame&) = delete;
	FRDGFrame& operator=(const FRDGFrame&) = delete;

	FRDGFrame(FRDGFrame&& Other) noexcept { *this = std::move(Other); }
	FRDGFrame& operator=(FRDGFrame&& Other) noexcept;

	~FRDGFrame() noexcept
	{
		Abort();
	}

	[[nodiscard]] explicit operator bool() const noexcept { return Service != nullptr && BuilderPtr != nullptr; }
	[[nodiscard]] bool     IsValid() const noexcept       { return Service != nullptr && BuilderPtr != nullptr; }

	[[nodiscard]] IRDGBuilder* operator->() const noexcept { return BuilderPtr; }
	[[nodiscard]] IRDGBuilder& operator*() const noexcept  { return *BuilderPtr; }
	[[nodiscard]] IRDGBuilder* Get() const noexcept        { return BuilderPtr; }

	/// @brief Finalizes the open frame: appends present/submit tasks and closes the slot.
	///        If any build error occurred during pass setup, aborts and drains the slot and returns false.
	bool Submit() noexcept;

	/// @brief Aborts the open frame without GPU submission, drains any already-enqueued tasks for
	///        this slot, and disarms this handle. Safe to call repeatedly or on an empty handle.
	void Abort() noexcept;

private:
	friend class IRDGService;

	FRDGFrame(IRDGService* InService, IRDGBuilder* InBuilder) noexcept;
	IRDGService* Detach() noexcept;

	IRDGService* Service    = nullptr;
	IRDGBuilder* BuilderPtr = nullptr;
};

/// @brief The RDG service (`MahoRDG`): single rendering-graph mechanism for upper-layer renderers.
class IRDGService
{
protected:
	friend class FRDGFrame;

	virtual ~IRDGService() { InvalidateFrame(); }

	// Revoke any outstanding scope before draining it during Shutdown. The driver owns
	// exactly one open scope. Its backlink follows moves without per-frame allocation.
	void InvalidateFrame() noexcept
	{
		if (CurrentScope) CurrentScope->Detach();
	}

	[[nodiscard]] static FRDGFrame MakeFrame(IRDGService* Service, IRDGBuilder* Builder) noexcept
	{
		if (!Service || !Builder || Service->CurrentScope) return {};
		return FRDGFrame(Service, Builder);
	}

	virtual bool SubmitOpenFrame() noexcept = 0;
	virtual void AbortOpenFrame() noexcept  = 0;

public:
	// ── Lifetime ───────────────────────────────────────────────────────────────────────────

	/// @brief Initializes the frame graph against the installed `IRHI` service.
	/// @param Pool           The driving `FWorkerPool` (e.g. `Engine.WorkerPool()` or module pool).
	///        The installed device is the sole source of the render ring depth.
	virtual bool Initialize(const FWorkerPool& Pool) = 0;
	virtual void Shutdown() = 0;

	// ── Frame execution (RAII) ─────────────────────────────────────────────────────────────
	/// @brief Opens a scope for the current result of System.Advance(). Keep System alive
	///        until submissions have drained. A headless or suspended swapchain has zero extent.
	///        Returns an empty `FRDGFrame` if the service is not initialized, stopping, or another
	///        frame is already open. Call `FRDGFrame::Submit()` to schedule GPU submission.
	/// @param Options Defaults to permitting async batches and collecting supported GPU timings.
	[[nodiscard]] virtual FRDGFrame BeginFrame(FTaskSystem& System, FRDGFrameOptions Options = {}) = 0;

	// ── Named persistent render targets ────────────────────────────────────────────────────

	virtual bool                      CreateOrResizeRenderTarget(std::string_view Name,
		const FRHITextureDesc& Desc) = 0;
	virtual bool                      DestroyRenderTarget(std::string_view Name) = 0;
	[[nodiscard]] virtual bool        HasRenderTarget(std::string_view Name) const noexcept = 0;
	[[nodiscard]] virtual FRHIExtent2D GetRenderTargetExtent(std::string_view Name) const noexcept = 0;
	[[nodiscard]] virtual ERHIFormat  GetRenderTargetFormat(std::string_view Name) const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetRenderTargetTexture(std::string_view Name,
		std::size_t Slot) const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetRenderTargetCount() const noexcept = 0;

	// ── Content-hashed PSO cache ───────────────────────────────────────────────────────────

	[[nodiscard]] virtual FRHIPipelineHandle GetOrCreateGraphicsPipeline(
		const FRHIGraphicsPipelineDesc& Desc) = 0;
	[[nodiscard]] virtual FRHIComputePipelineHandle GetOrCreateComputePipeline(
		const FRHIComputePipelineDesc& Desc) = 0;
	[[nodiscard]] virtual std::size_t GetCachedPipelineCount() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetCachedComputePipelineCount() const noexcept = 0;

	// ── GPU timings & frame state ──────────────────────────────────────────────────────────

	/// @brief Copies the latest available results on reuse of their render slot. Clears
	///        the output and returns false if unavailable or disabled. A duration of zero is valid.
	virtual bool                          GetLastFrameGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings) const = 0;
	[[nodiscard]] virtual FRDGCompileStats GetLastCompileStats() const noexcept = 0;
	/// @brief Copies the compiled DAG snapshot (passes, culling, dependencies, barriers, aliasing) of the last submitted frame.
	virtual bool GetLastCompiledGraphSnapshot(FRDGGraphInspectSnapshot& OutSnapshot) const
	{
		OutSnapshot = FRDGGraphInspectSnapshot{};
		return false;
	}
	/// @brief Enumerates named persistent render targets registered on this RDG service.
	virtual void EnumerateRenderTargets(std::vector<FRDGNamedTargetInspectInfo>& OutTargets) const
	{
		OutTargets.clear();
	}
	[[nodiscard]] virtual FTaskHandle     GetLastSubmitTaskHandle() const noexcept = 0;
	/// @brief Result of the most recently opened frame only. Wait its submit
	/// task first. An older asynchronous completion cannot change this result.
	[[nodiscard]] virtual bool        LastSubmitSucceeded() const noexcept = 0;
	[[nodiscard]] virtual bool        IsInitialized() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetFramesInFlight() const noexcept = 0;
	[[nodiscard]] virtual FRHIExtent2D GetSwapchainExtent() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetTransientTextureCreateCount() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetTransientTextureReuseCount() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetTransientBufferCreateCount() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetTransientBufferReuseCount() const noexcept = 0;
	/// @brief Driver-thread barrier for submitted CPU recording/submission jobs,
	/// not a GPU idle wait. Returns false if any async submission failed since
	/// the previous drain, including slots already recycled. Do not call from
	/// inside a pass. The task system must outlive the drain or shutdown.
	[[nodiscard]] virtual bool        WaitForSubmissions() noexcept = 0;

private:
	FRDGFrame* CurrentScope = nullptr;
};

inline FRDGFrame::FRDGFrame(IRDGService* InService, IRDGBuilder* InBuilder) noexcept
	: Service(InService), BuilderPtr(InBuilder)
{
	Service->CurrentScope = this;
}

inline FRDGFrame& FRDGFrame::operator=(FRDGFrame&& Other) noexcept
{
	if (this != &Other)
	{
		Abort();
		Service    = std::exchange(Other.Service, nullptr);
		BuilderPtr = std::exchange(Other.BuilderPtr, nullptr);
		if (Service) Service->CurrentScope = this;
	}
	return *this;
}

inline IRDGService* FRDGFrame::Detach() noexcept
{
	if (Service) Service->CurrentScope = nullptr;
	BuilderPtr = nullptr;
	return std::exchange(Service, nullptr);
}

inline bool FRDGFrame::Submit() noexcept
{
	IRDGService* const Target = Detach();
	return Target && Target->SubmitOpenFrame();
}

inline void FRDGFrame::Abort() noexcept
{
	if (IRDGService* Target = Detach()) Target->AbortOpenFrame();
}

/// @brief Acquires a lifetime-protected lease on the RDG service.
[[nodiscard]] inline TServiceLease<IRDGService> GetRDGService(
	const FServiceRegistry& Services = GetServiceRegistry())
{
	return Services.Acquire<IRDGService>();
}

} // namespace Maho
