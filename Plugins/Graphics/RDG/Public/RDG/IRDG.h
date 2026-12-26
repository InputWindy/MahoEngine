// Adapted from Maho2 Render (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Render dependency graphs for scene, UI, compute and offline work.
/// Declare passes and resources on one FRDGBuilder. Execute compiles the DAG, culls
/// unused passes, plans aliasing and barriers, then schedules recording and submission.
/// Graphs have no dependency on a game loop or presentation.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <RHI/IRHI.h>
#include <Runtime/Async/TaskSystem.h>
#include <Runtime/Async/UniqueFunction.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief Queue selection for one graph. Only passes that request async compute can use it.
enum class ERDGQueuePolicy : std::uint8_t
{
	GraphicsOnly,
	AllowAsyncCompute,
};

/// PerSlot provides separate render surfaces. Shared exposes one physical version
/// to all graphs, including other application ticks and render slots.
enum class ERDGTargetStorage : std::uint8_t { PerSlot, Shared };

/// @brief Independent scheduling and measurement choices for one graph.
struct FRDGGraphOptions
{
	ERDGQueuePolicy QueuePolicy = ERDGQueuePolicy::AllowAsyncCompute;
	/// Measure graphics passes up to the device limit. Disabling also invalidates
	/// previously reported and outstanding measurements across all render slots.
	bool bGpuTimings = true;
};

/// @brief Optional flags on an RDG pass (`FRDGBuilder::AddPass`).
enum class ERDGPassFlags : std::uint32_t
{
	None         = 0,
	/// @brief Request the compute queue. The pass runs on graphics if async compute is disabled by graph policy or unsupported by the device.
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

/// Physical object counts describe RDG acquisitions and retirements. Heap counts
/// are per backing allocation, independent of the number of placed objects.
/// Retirement releases RDG ownership. Actual device destruction can occur later.
struct FRDGTransientStats
{
	std::uint64_t TextureCreates = 0;
	std::uint64_t TextureReuses = 0;
	std::uint64_t TextureDestroys = 0;
	std::uint64_t BufferCreates = 0;
	std::uint64_t BufferReuses = 0;
	std::uint64_t BufferDestroys = 0;
	std::uint64_t HeapCreates = 0;
	std::uint64_t HeapReuses = 0;
	std::uint64_t HeapDestroys = 0;
};

/// @brief Compile-time observables from the most recent `FRDGBuilder::Execute()`.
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
	FRDGTransientStats Transient{}; ///< Activity of this graph only, including idle retirements.
	bool bReusedPlacementPlan = false; ///< Exact lifetime, queue and memory requirements match.
};

/// @brief One RDG pass's real GPU execution duration (milliseconds) from hardware timestamp queries.
struct FRDGPassGpuTiming
{
	std::string   PassName;
	double        DurationMs = 0.0;
	std::uint64_t GraphId    = 0; ///< Source graph, which may predate the latest compile.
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

/// @brief Complete read-only snapshot of the most recently compiled graph.
struct FRDGGraphInspectSnapshot
{
	std::uint64_t                        GraphId = 0;
	std::size_t                          Slot    = 0;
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

/// @brief Generation-checked RDG texture handle owned/tracked by the graph.
struct FRDGTextureHandle
{
	std::uint32_t Index      = 0;
	std::uint64_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FRDGTextureHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FRDGTextureHandle&) const noexcept = default;
};

/// @brief Generation-checked RDG buffer handle owned/tracked by the graph.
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
/// rejects the graph even if the callback ignores the error.
struct FRDGPassContext
{
	IRHICommandList& CommandList;
	FRHIExtent2D     ViewportExtent{};
	std::size_t      Slot    = 0;
	std::uint64_t    GraphId = 0;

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
/// A stale handle, invalid access or conflicting state fails setup and the graph.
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
	///        survives dead-pass culling during `FRDGBuilder::Execute()`.
	/// @note  Prefer `ReadCpu` / `WriteCpu` / `ReadCpuSpan` / `WriteCpuSpan` for typed claims.
	///        Claims are local to the task system supplied to Execute.
	///        Callers submitting CPU producer tasks that this pass reads must submit those tasks
	///        before `FRDGBuilder::Execute()`, and any subsequent CPU writer overwriting the same
	///        memory after `FRDGBuilder::Execute()`.
	virtual void AddCpuClaim(TUniqueFunction<void(FTaskBuilder&)> BindFn) = 0;

	/// @brief Requires a handle from the task system that will execute this graph.
	///        Adds an explicit CPU predecessor `FTaskHandle` that this pass's recording task must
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

namespace Detail
{
// Contract implemented by the selected RDG backend. Only FRDGBuilder owns a recording.
class IRDGRecording
{
public:
	[[nodiscard]] virtual bool IsOpen() const noexcept = 0;
	virtual void Cancel() noexcept = 0;
	virtual bool OnSlotReady(TUniqueFunction<bool()> Prepare) = 0;
	[[nodiscard]] virtual std::uint64_t GetGraphId() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetSlot() const noexcept = 0;
	virtual bool AddPass(std::string_view Name,
		TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn,
		ERDGPassFlags Flags) = 0;
	virtual FRDGTextureHandle CreateTransientTexture(const FRHITextureDesc& Desc) = 0;
	[[nodiscard]] virtual FRDGTextureHandle ImportRenderTarget(std::string_view Name,
		ERHITextureState InitialState) = 0;
	[[nodiscard]] virtual FRDGTextureHandle ImportExternalTexture(std::string_view Name,
		FRHITextureHandle Texture, const FRHITextureDesc& Desc,
		ERHITextureState InitialState) = 0;
	[[nodiscard]] virtual FRHIExtent2D      GetTextureExtent(FRDGTextureHandle Handle) const noexcept = 0;
	[[nodiscard]] virtual ERHIFormat        GetTextureFormat(FRDGTextureHandle Handle) const noexcept = 0;
	virtual FRDGBufferHandle CreateTransientBuffer(const FRHIBufferDesc& Desc,
		std::span<const std::byte> InitialData) = 0;
	[[nodiscard]] virtual FRDGBufferHandle ImportExternalBuffer(std::string_view Name,
		FRHIBufferHandle Buffer, const FRHIBufferDesc& Desc,
		ERHIBufferState InitialState) = 0;
	[[nodiscard]] virtual std::uint64_t    GetBufferSize(FRDGBufferHandle Handle) const noexcept = 0;
	virtual bool                      SetPresentSource(FRDGTextureHandle Handle) noexcept = 0;
	[[nodiscard]] virtual FRDGTextureHandle GetPresentSource() const noexcept = 0;
	[[nodiscard]] virtual FRDGTextureHandle ImportSwapchainTexture() = 0;
	[[nodiscard]] virtual FRHIExtent2D      GetSwapchainExtent() const noexcept = 0;
	[[nodiscard]] virtual ERHIFormat        GetSwapchainFormat() const noexcept = 0;
	[[nodiscard]] virtual ERHISurfaceTransform GetSwapchainTransform() const noexcept = 0;
	[[nodiscard]] virtual bool HasBuildError() const noexcept = 0;

protected:
	~IRDGRecording() = default;
};
} // namespace Detail

class IRDGService;

enum class ERDGSubmitStatus : std::uint8_t { Invalid, Pending, Accepted, Failed };

/// @brief A valid Task joins this graph's CPU recording and submission only.
/// Wait it on the same task system. GPU completion and presentation are separate.
struct FRDGExecution
{
	FTaskHandle Task{};
	std::uint64_t GraphId = 0;
	std::size_t Slot = SIZE_MAX;
	std::shared_ptr<const std::atomic<ERDGSubmitStatus>> Submission;
	/// Independent of later graph executions and slot reuse. Keep the service
	/// lease while retaining execution results. Accepted does not mean GPU complete.
	[[nodiscard]] ERDGSubmitStatus GetStatus() const noexcept
	{
		return Submission ? Submission->load(std::memory_order_acquire) : ERDGSubmitStatus::Invalid;
	}
	[[nodiscard]] operator bool() const noexcept { return Task.IsValid(); }
};

/// @brief Each builder has its own declaration storage. Separate builders can be
/// constructed in parallel, even for the same logical slot. Mutate each builder
/// from one thread at a time. Hand it to the driver for execution in dependency
/// order. Hold the service lease until all builders and their captures are gone.
/// Join declarations before service shutdown. Destruction discards unused work.
class FRDGBuilder final
{
public:
	explicit FRDGBuilder(IRDGService& Owner, FRDGGraphOptions Options = {});
	FRDGBuilder() noexcept = default;
	FRDGBuilder(const FRDGBuilder&) = delete;
	FRDGBuilder& operator=(const FRDGBuilder&) = delete;
	FRDGBuilder(FRDGBuilder&&) noexcept = default;
	FRDGBuilder& operator=(FRDGBuilder&& Other) noexcept;
	~FRDGBuilder() noexcept { Abort(); }

	[[nodiscard]] explicit operator bool() const noexcept { return IsValid(); }
	[[nodiscard]] bool IsValid() const noexcept { return Recording && Recording->IsOpen(); }

	/// Consumes this declaration once. Tasks must have been advanced at least
	/// once and must outlive all submissions. RDG never advances it.
	[[nodiscard]] FRDGExecution Execute(FTaskSystem& Tasks) noexcept;
	void Abort() noexcept
	{
		if (auto Current = std::move(Recording)) Current->Cancel();
	}

	/// Register a synchronous driver callback only for CPU writes to slot-owned
	/// storage. Execute waits for this slot before the callbacks. Failure cancels
	/// submission. No callback runs for abandoned graphs.
	[[nodiscard]] bool OnSlotReady(TUniqueFunction<bool()> Prepare)
	{
		return IsValid() && Recording->OnSlotReady(std::move(Prepare));
	}

	/// @brief Unique within this service instance. Zero for an invalid or closed builder.
	[[nodiscard]] std::uint64_t GetGraphId() const noexcept
	{
		if (!IsValid()) return {};
		return Recording->GetGraphId();
	}
	/// @brief Logical slot shared by declarations. Exclusive use begins at execution. No device work starts here. Invalid or closed builders return SIZE_MAX.
	[[nodiscard]] std::size_t GetSlot() const noexcept
	{
		if (!IsValid()) return SIZE_MAX;
		return Recording->GetSlot();
	}

	/// @brief Declares one render or compute pass in the DAG.
	///        Setup runs inline on the declaring thread. CPU claims bind on the Execute driver.
	///        Callbacks must not
	///        re-enter pass registration, graph lifetime or service shutdown. The returned
	///        callback records commands on the assigned worker. These constraints include destructors.
	///        Returns `true` when setup succeeded; returns `false` and marks the graph faulted on error.
	bool AddPass(std::string_view Name,
		TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn,
		ERDGPassFlags Flags = ERDGPassFlags::None)
	{
		if (!IsValid()) return false;
		auto Current = Recording; // Retain storage if setup aborts its own graph.
		return Current->AddPass(Name, std::move(SetupFn), Flags);
	}

	FRDGTextureHandle CreateTransientTexture(const FRHITextureDesc& Desc)
	{
		if (!IsValid()) return {};
		return Recording->CreateTransientTexture(Desc);
	}

	/// @brief Resolves a name on first import and pins that version for this graph. Importing a
	/// physical resource twice reuses its node. Conflicting descriptors or explicit states fault
	/// the graph. Undefined is unspecified when merging with an explicit initial state.
	/// @param InitialState Initial ownership state on first use. RDG tracks subsequent states by
	///                     physical handle and generation, including across task-system advances.
	///                     Undefined does not erase ordering against outstanding GPU users.
	[[nodiscard]] FRDGTextureHandle ImportRenderTarget(std::string_view Name,
		ERHITextureState InitialState = ERHITextureState::Undefined)
	{
		if (!IsValid()) return {};
		return Recording->ImportRenderTarget(Name, InitialState);
	}
	/// External textures and buffers remain caller-owned. Keep them alive through GPU use.
	/// The initial state bootstraps tracking. Preserve it outside RDG or restore the last
	/// RDG state before returning the same handle. A new generation starts a fresh history.
	[[nodiscard]] FRDGTextureHandle ImportExternalTexture(std::string_view Name,
		FRHITextureHandle Texture, const FRHITextureDesc& Desc,
		ERHITextureState InitialState = ERHITextureState::ShaderRead)
	{
		if (!IsValid()) return {};
		return Recording->ImportExternalTexture(Name, Texture, Desc, InitialState);
	}
	[[nodiscard]] FRHIExtent2D GetTextureExtent(FRDGTextureHandle Handle) const noexcept
	{
		if (!IsValid()) return {};
		return Recording->GetTextureExtent(Handle);
	}
	[[nodiscard]] ERHIFormat GetTextureFormat(FRDGTextureHandle Handle) const noexcept
	{
		if (!IsValid()) return ERHIFormat::Unknown;
		return Recording->GetTextureFormat(Handle);
	}

	/// Optional data initializes a prefix of a CpuToGpu buffer. RDG copies the bytes
	/// immediately, then writes only live buffers after admission, before submission.
	/// Bytes outside the prefix are unspecified. A failed upload cancels the entire submit.
	FRDGBufferHandle CreateTransientBuffer(const FRHIBufferDesc& Desc,
		std::span<const std::byte> InitialData = {})
	{
		if (!IsValid()) return {};
		return Recording->CreateTransientBuffer(Desc, InitialData);
	}
	[[nodiscard]] FRDGBufferHandle ImportExternalBuffer(std::string_view Name,
		FRHIBufferHandle Buffer, const FRHIBufferDesc& Desc,
		ERHIBufferState InitialState = ERHIBufferState::ShaderRead)
	{
		if (!IsValid()) return {};
		return Recording->ImportExternalBuffer(Name, Buffer, Desc, InitialState);
	}
	[[nodiscard]] std::uint64_t GetBufferSize(FRDGBufferHandle Handle) const noexcept
	{
		if (!IsValid()) return {};
		return Recording->GetBufferSize(Handle);
	}

	/// @brief Names the RDG texture this graph's present pass will blit to the swapchain.
	///        Starts invalid every graph. Leaving it unset performs an off-screen submit with no present.
	///        Passing a stale handle returns false and does not overwrite a valid present source.
	///        A source imported as Undefined or created transiently must be written before it is read.
	bool SetPresentSource(FRDGTextureHandle Handle) noexcept
	{
		if (!IsValid()) return false;
		return Recording->SetPresentSource(Handle);
	}
	[[nodiscard]] FRDGTextureHandle GetPresentSource() const noexcept
	{
		if (!IsValid()) return {};
		return Recording->GetPresentSource();
	}

	/// @brief Declares a swapchain backbuffer in this graph so a pass can
	///        render straight to it without an extra full-screen present blit (optimal on mobile TBDR & 2D).
	/// @return A valid RDG texture handle (initial state `Undefined`, automatically transitioned to
	///         `Present` at graph end), or an invalid handle if headless / minimized / unavailable.
	///         Mutually exclusive with `SetPresentSource()` on the same graph. The first
	///         use must write a color attachment on graphics. Acquisition and extent
	///         validation happen at Execute. Abort before execution acquires nothing.
	[[nodiscard]] FRDGTextureHandle ImportSwapchainTexture()
	{
		if (!IsValid()) return {};
		return Recording->ImportSwapchainTexture();
	}

	[[nodiscard]] FRHIExtent2D GetSwapchainExtent() const noexcept
	{
		if (!IsValid()) return {};
		return Recording->GetSwapchainExtent();
	}
	[[nodiscard]] ERHIFormat GetSwapchainFormat() const noexcept
	{
		if (!IsValid()) return ERHIFormat::Unknown;
		return Recording->GetSwapchainFormat();
	}
	[[nodiscard]] ERHISurfaceTransform GetSwapchainTransform() const noexcept
	{
		if (!IsValid()) return {};
		return Recording->GetSwapchainTransform();
	}

	/// @brief True if any pass/barrier/budget fault occurred while building this graph.
	///        When true, the graph is discarded in full.
	[[nodiscard]] bool HasBuildError() const noexcept
	{
		if (!IsValid()) return true;
		return Recording->HasBuildError();
	}

private:
	IRDGService* Service = nullptr;
	std::shared_ptr<Detail::IRDGRecording> Recording;
};

/// @brief Construction and graph declaration are independent. The driver
/// serializes Execute, waits, target mutation, initialization and shutdown.
/// Switching task systems joins the previous CPU submission chain.
/// Callbacks must not re-enter execution or shutdown.
class IRDGService
{
protected:
	friend class FRDGBuilder;
	virtual ~IRDGService() = default;
	virtual std::shared_ptr<Detail::IRDGRecording> OpenGraph(FRDGGraphOptions Options) = 0;
	virtual FRDGExecution ExecuteGraph(Detail::IRDGRecording& Graph, FTaskSystem& Tasks) noexcept = 0;

public:
	// ── Lifetime ───────────────────────────────────────────────────────────────────────────

	/// @brief Initializes RDG against the installed `IRHI` service.
	/// @param Pool           The driving `FWorkerPool` (e.g. `Engine.WorkerPool()` or module pool).
	///        The installed device is the sole source of the render ring depth.
	virtual bool Initialize(const FWorkerPool& Pool) = 0;
	virtual void Shutdown() = 0;

	// ── Named persistent render targets ────────────────────────────────────────────────────

	virtual bool                      CreateOrResizeRenderTarget(std::string_view Name,
		const FRHITextureDesc& Desc, ERDGTargetStorage Storage = ERDGTargetStorage::PerSlot) = 0;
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

	// ── GPU timings & graph state ──────────────────────────────────────────────────────────

	/// @brief Copies the latest available results on reuse of their render slot. Clears
	///        the output and returns false if unavailable or disabled. A duration of zero is valid.
	virtual bool                          GetLastGraphGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings) const = 0;
	[[nodiscard]] virtual FRDGCompileStats GetLastCompileStats() const noexcept = 0;
	/// @brief Copies the compiled DAG snapshot (passes, culling, dependencies, barriers, aliasing) of the last submitted graph.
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
	/// Diagnostic for the latest scheduled graph after waiting its Task.
	[[nodiscard]] virtual bool        LastSubmitSucceeded() const noexcept = 0;
	[[nodiscard]] virtual bool        IsInitialized() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetSlotCount() const noexcept = 0;
	/// Thread-safe copy since Initialize, including allocations during failed builds.
	/// Excludes imports, swapchain images and persistent render targets.
	[[nodiscard]] virtual FRDGTransientStats GetTransientStats() const noexcept = 0;
	[[nodiscard]] std::uint64_t GetTransientTextureCreateCount() const noexcept { return GetTransientStats().TextureCreates; }
	[[nodiscard]] std::uint64_t GetTransientTextureReuseCount() const noexcept { return GetTransientStats().TextureReuses; }
	[[nodiscard]] std::uint64_t GetTransientBufferCreateCount() const noexcept { return GetTransientStats().BufferCreates; }
	[[nodiscard]] std::uint64_t GetTransientBufferReuseCount() const noexcept { return GetTransientStats().BufferReuses; }
	/// @brief Driver-thread barrier for submitted CPU recording/submission jobs,
	/// not a GPU idle wait. Returns false if any async submission failed since
	/// the previous drain, including slots already recycled. Do not call from
	/// inside a pass. The task system must outlive the drain or shutdown.
	[[nodiscard]] virtual bool        WaitForSubmissions() noexcept = 0;
};

inline FRDGBuilder::FRDGBuilder(IRDGService& Owner, FRDGGraphOptions Options)
	: Service(&Owner), Recording(Owner.OpenGraph(Options))
{
}

inline FRDGBuilder& FRDGBuilder::operator=(FRDGBuilder&& Other) noexcept
{
	if (this != &Other)
	{
		Abort();
		Service = Other.Service;
		Recording = std::move(Other.Recording);
	}
	return *this;
}

inline FRDGExecution FRDGBuilder::Execute(FTaskSystem& Tasks) noexcept
{
	auto Current = std::move(Recording);
	if (!Current || !Current->IsOpen()) return {};
	auto Result = Service->ExecuteGraph(*Current, Tasks);
	Current->Cancel();
	return Result;
}

/// @brief Acquires a lifetime-protected lease on the RDG service.
[[nodiscard]] inline TServiceLease<IRDGService> GetRDGService(
	const FServiceRegistry& Services = GetServiceRegistry())
{
	return Services.Acquire<IRDGService>();
}

} // namespace Maho
