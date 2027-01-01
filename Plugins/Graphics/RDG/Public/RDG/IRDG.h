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
#include <RDG/PassParameters.h>
#include <Runtime/Async/TaskSystem.h>
#include <Runtime/Async/UniqueFunction.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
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
	std::uint32_t CrossGraphWaitBatchCount = 0; ///< Planned waits. Failed speculative readers may drop out at submit.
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

class IRDGPipelineCache;
template<class S, bool Compute> class TShaderPipeline;
template<class S> using TComputePipeline = TShaderPipeline<S, true>;
template<class S> using TGraphicsPipeline = TShaderPipeline<S, false>;

/// @brief Valid only during the execute callback. Resolve only handles declared
/// by this pass. A stale or undeclared lookup returns an invalid handle and
/// rejects the graph even if the callback ignores the error.
struct FRDGPassContext
{
	IRHIPassCommands& CommandList;
	/// Attachment mip extent for slot-based rendering. Explicit passes receive
	/// the graph output extent (empty for headless graphs).
	FRHIExtent2D ViewportExtent;
	std::size_t Slot;
	std::uint64_t GraphId;

	using FTextureResolver = FRHITextureHandle (*)(const void*, FRDGTextureHandle);
	using FBufferResolver = FRHIBufferHandle (*)(const void*, FRDGBufferHandle, ERHIBufferState);

	FRDGPassContext(IRHIPassCommands& Commands, FRHIExtent2D Extent, std::size_t Index,
		std::uint64_t Id, FTextureResolver Texture, const void* Bindings, FBufferResolver Buffer) noexcept
		: CommandList(Commands), ViewportExtent(Extent), Slot(Index), GraphId(Id),
		  ResolveTexture(Texture), ResolveBuffer(Buffer), Data(Bindings) {}
	FRDGPassContext(const FRDGPassContext&) = delete;
	FRDGPassContext& operator=(const FRDGPassContext&) = delete;

	[[nodiscard]] FRHITextureHandle GetRHITexture(FRDGTextureHandle Handle) const noexcept
	{
		return ResolveTexture(Data, Handle);
	}

	[[nodiscard]] FRHIBufferHandle GetRHIBuffer(FRDGBufferHandle Handle,
		ERHIBufferState Expected = ERHIBufferState::Undefined) const noexcept
	{
		return ResolveBuffer(Data, Handle, Expected);
	}

private:
	friend class FRDGGraphView;
	[[nodiscard]] FRDGPassContext WithViewport(FRHIExtent2D Extent) const noexcept
	{
		return {CommandList, Extent, Slot, GraphId, ResolveTexture, Data, ResolveBuffer};
	}

	FTextureResolver ResolveTexture;
	FBufferResolver ResolveBuffer;
	const void* Data;
};

/// Recording may overlap any other live pass. Freeze all CPU inputs before
/// handing them to the graph. Capture values or retain immutable storage until
/// recording finishes. References, pointer targets and globals must obey the
/// same rule. No inter-pass CPU communication, waits or application writes.
/// The callback may write only its command list and private scratch data.
/// Return void. Throwing rejects the entire submission. A missing recorder
/// rejects setup. For a transition-only pass return an explicit no-op lambda.
class FRDGExecuteFn final
{
public:
	FRDGExecuteFn() noexcept = default;
	FRDGExecuteFn(std::nullptr_t) noexcept {}

	template<class F>
		requires (!std::is_same_v<std::decay_t<F>, FRDGExecuteFn>
			&& std::is_invocable_v<const std::decay_t<F>&, const FRDGPassContext&>
			&& std::is_void_v<std::invoke_result_t<const std::decay_t<F>&, const FRDGPassContext&>>)
	FRDGExecuteFn(F&& Fn)
	{
		if constexpr (std::is_pointer_v<std::decay_t<F>> || std::is_member_pointer_v<std::decay_t<F>>)
			if (Fn == nullptr) return;
		Record = [Callback = std::forward<F>(Fn)](const FRDGPassContext* Context)
		{
			if (Context) std::invoke(Callback, *Context);
			return true;
		};
	}

	[[nodiscard]] explicit operator bool() const noexcept { return static_cast<bool>(Record); }
	/// RDG implementations call this on live passes only, on the driver after
	/// culling and before parallel recording. Ordinary callbacks never run here.
	[[nodiscard]] bool PrepareForRecording() { return Record && Record(nullptr); }
	void operator()(const FRDGPassContext& Context) const { (void)Record(&Context); }

private:
	friend class FRDGGraphView;
	// Keep setup and recording in one owned closure. A null context is the
	// internal preparation request and is never forwarded to user code.
	mutable TUniqueFunction<bool(const FRDGPassContext*)> Record;
};

/// @brief Setup-time view of one pass: declares RDG resource reads/writes and pass flags.
/// A pass must use one concrete state per resource. Duplicate declarations in that
/// state merge after resolving write defaults. Both read and write intent survive,
/// along with the first access (e.g. a present source must be written before use).
/// A stale handle, incompatible usage, attachment format, queue or conflicting
/// state fails setup and the graph. ShaderRead on buffers requires Storage.
/// Use UniformRead for uniform buffers.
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

	/// @brief True if any declaration in this pass failed (e.g. stale handle).
	[[nodiscard]] virtual bool HasError() const noexcept = 0;
};

// Declaration-time inspection only. A write declaration does not prove
// execution or full coverage. Stale or unused handles report zero writers.
struct FRDGBufferWrites
{
    std::uint32_t PassCount = 0;
    bool WriteFirst = false;
};

namespace Detail
{
// Construction and deletion stay in the module that knows the concrete type.
using FRDGObject = std::unique_ptr<const void, void (*)(const void*) noexcept>;
struct FRDGSubmission;

// Contract implemented by the selected RDG backend. Only FRDGBuilder owns a recording.
class IRDGRecording
{
public:
	[[nodiscard]] virtual bool IsOpen() const noexcept = 0;
	virtual void Cancel() noexcept = 0;
	// OpenGraph allocates the same result that ExecuteGraph gives to the submit task.
	// Cancel must invalidate it even after a failed compile consumed the draft.
	std::shared_ptr<FRDGSubmission> Submission;
	// Invoke the factory synchronously at most once. Retain ownership until all
	// recording callbacks and captures are gone. Failure faults the declaration.
	[[nodiscard]] virtual const void* AllocObject(TUniqueFunction<FRDGObject()> Construct) noexcept = 0;
	[[nodiscard]] virtual bool OwnsObject(const void* Address) const noexcept = 0;
	IRDGPipelineCache* PipelineOwner = nullptr;
	std::uint64_t PipelineGeneration = 0;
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
	[[nodiscard]] virtual std::optional<FRHITextureDesc> GetTextureDesc(FRDGTextureHandle Handle) const noexcept = 0;
	virtual FRDGBufferHandle CreateTransientBuffer(const FRHIBufferDesc& Desc,
		std::span<const std::byte> InitialData) = 0;
	[[nodiscard]] virtual FRDGBufferHandle ImportExternalBuffer(std::string_view Name,
		FRHIBufferHandle Buffer, const FRHIBufferDesc& Desc,
		ERHIBufferState InitialState) = 0;
	[[nodiscard]] virtual std::uint64_t    GetBufferSize(FRDGBufferHandle Handle) const noexcept = 0;
	[[nodiscard]] virtual FRDGBufferWrites GetBufferWrites(FRDGBufferHandle Handle) const noexcept = 0;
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

template<class S> class TCompiledShader;
template<class P> class TRDGPassInputs;
class IRDGService;

enum class ERDGSubmitStatus : std::uint8_t { Invalid, Pending, Accepted, Failed };

enum class ERDGFailureStage : std::uint8_t { None, Admission, Dependency, Recording, Upload, Submission };

struct FRDGFailure
{
	ERDGFailureStage Stage = ERDGFailureStage::None;
	/// Declaration index of the first observed recording failure, or UINT32_MAX.
	std::uint32_t PassIndex = UINT32_MAX;
	ERHIRecordingError RecordingError = ERHIRecordingError::None;
};

namespace Detail
{
struct FRDGSubmission
{
	std::atomic<ERDGSubmitStatus> Status{ERDGSubmitStatus::Pending};
	// The compiler may already have published internal resource dependencies
	// when dispatch fails. Its Failed marker must survive builder cancellation.
	enum class EDispatch : std::uint8_t { Declaring, Scheduled, Cancelled };
	std::atomic<EDispatch> Dispatch{EDispatch::Declaring};
	void Scheduled() noexcept { Dispatch.store(EDispatch::Scheduled, std::memory_order_release); }
	void CancelDeclaration() noexcept
	{
		auto State = EDispatch::Declaring;
		Dispatch.compare_exchange_strong(State, EDispatch::Cancelled, std::memory_order_release);
	}
	FRHISubmitResult DeviceResult{}; // Published with Status, independent of slot reuse.
	FRDGFailure Failure{}; // Published by the release-store of Failed.
};
}

/// Read-only result shared by all declarations in one graph. Does not retain the
/// graph, its callbacks or any history owners. Hold the RDG lease while in use.
/// Pending covers declaration and asynchronous submission. Invalid after abort
/// or rejection before scheduling. Accepted does not imply GPU completion.
struct FRDGSubmissionTicket
{
	std::uint64_t GraphId = 0;
	std::size_t Slot = SIZE_MAX;

	FRDGSubmissionTicket() = default;
	[[nodiscard]] bool operator==(const FRDGSubmissionTicket&) const noexcept = default;
	FRDGSubmissionTicket(std::uint64_t Id, std::size_t Index,
		std::shared_ptr<const Detail::FRDGSubmission> Result) noexcept
		: GraphId(Id), Slot(Index), Submission(std::move(Result)) {}
	/// Presence only. An aborted graph still has a result.
	[[nodiscard]] explicit operator bool() const noexcept { return bool(Submission); }
	[[nodiscard]] bool IsScheduled() const noexcept
	{
		return Submission && Submission->Dispatch.load(std::memory_order_acquire)
			== Detail::FRDGSubmission::EDispatch::Scheduled;
	}
	/// Independent of later graph executions and slot reuse. Keep the service
	/// lease while retaining execution results. Accepted does not mean GPU complete.
	[[nodiscard]] ERDGSubmitStatus GetStatus() const noexcept
	{
		if (!Submission) return ERDGSubmitStatus::Invalid;
		using E = Detail::FRDGSubmission::EDispatch;
		const auto Dispatch = Submission->Dispatch.load(std::memory_order_acquire);
		if (Dispatch == E::Declaring) return ERDGSubmitStatus::Pending;
		if (Dispatch == E::Cancelled) return ERDGSubmitStatus::Invalid;
		return Submission->Status.load(std::memory_order_acquire);
	}
	/// Before publication, or if the graph failed before submitting, Status is NotSubmitted.
	/// The presentation result belongs to this graph, including after subsequent submissions.
	[[nodiscard]] FRHISubmitResult GetSubmitResult() const noexcept
	{
		const auto Status = GetStatus();
		return Status == ERDGSubmitStatus::Accepted || Status == ERDGSubmitStatus::Failed
			? Submission->DeviceResult : FRHISubmitResult{};
	}
	[[nodiscard]] FRDGFailure GetFailure() const noexcept
	{
		return GetStatus() == ERDGSubmitStatus::Failed ? Submission->Failure : FRDGFailure{};
	}
private:
	std::shared_ptr<const Detail::FRDGSubmission> Submission;
};

/// A valid Task joins this graph's CPU recording and submission only.
/// Wait it on the same task system. GPU completion and presentation are separate.
struct FRDGExecution : FRDGSubmissionTicket
{
	FTaskHandle Task{};
	FRDGExecution() = default;
	FRDGExecution(FTaskHandle Handle, std::uint64_t Id, std::size_t Index,
		std::shared_ptr<const Detail::FRDGSubmission> Result) noexcept
		: FRDGSubmissionTicket(Id, Index, std::move(Result)), Task(Handle) {}
	[[nodiscard]] operator bool() const noexcept { return Task.IsValid(); }
};

/// Borrowed declaration access for features. Only the owning builder can consume
/// or cancel a graph. Never retain this reference outside the declaration call.
class FRDGGraphView
{
	friend class FRDGBuilder;
	FRDGGraphView() noexcept = default;
	explicit FRDGGraphView(std::shared_ptr<Detail::IRDGRecording> Current) noexcept
		: Recording(std::move(Current)) {}
	FRDGGraphView(FRDGGraphView&&) noexcept = default;
	~FRDGGraphView() = default;

public:
	[[nodiscard]] explicit operator bool() const noexcept { return IsValid(); }
	[[nodiscard]] bool IsValid() const noexcept { return Recording && Recording->IsOpen(); }
	[[nodiscard]] FRDGSubmissionTicket SubmissionTicket() const noexcept
	{
		if (!IsValid()) return {};
		return {Recording->GetGraphId(), Recording->GetSlot(), Recording->Submission};
	}

	/// Construct one immutable CPU snapshot on the declaration thread. The returned
	/// pointer is borrowed by this graph only. Capture it by value in any number
	/// of passes, never delete it or use it after handing off the builder.
	/// Keep indirect data immutable and alive. Snapshots are destroyed in reverse
	/// construction order after the graph's callbacks and their captures, by CPU
	/// completion or cancellation. Destructors must be safe on a recording worker.
	/// Keep the defining module loaded and do not re-enter RDG from construction
	/// or destruction. No GPU lifetime is implied. Invalid/faulted builders return
	/// nullptr. Allocation or constructor failure returns nullptr and faults the graph.
	template<class T, class... Args>
		requires (std::is_object_v<T> && !std::is_array_v<T> && !std::is_volatile_v<T>
			&& std::is_constructible_v<T, Args...> && std::is_nothrow_destructible_v<T>)
	[[nodiscard]] const T* AllocObject(Args&&... Arguments) noexcept
	{
		auto Current = Recording;
		if (!Current || !Current->IsOpen() || Current->HasBuildError()) return nullptr;
		auto Construct = [&]() -> Detail::FRDGObject
		{
			auto Object = std::make_unique<const T>(std::forward<Args>(Arguments)...);
			return {Object.release(), [](const void* Value) noexcept { delete static_cast<const T*>(Value); }};
		};
		// Borrow the stack factory so even a long argument list fits inline.
		return static_cast<const T*>(Current->AllocObject(std::ref(Construct)));
	}

	/// Register a synchronous driver callback only for CPU writes to slot-owned
	/// storage. Runs after placement and slot admission, before recording. Failure cancels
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

	/// Derive the same compatibility key for material requests outside a pass.
	/// No registration, cache insertion or device work. Invalid bindings return nullopt.
	[[nodiscard]] std::optional<FRHIRenderTargetLayout> GetRenderTargetLayout(
		const FRDGRenderTargetBindingSlots& Targets) const noexcept;

	/// Declare and freeze a typed, read-only subset of a pass that selects
	/// its own pipeline. Use the binding slice generated for these fields.
	/// A failed preparation must abort setup. The result is local to this pass.
	template<class P>
	[[nodiscard]] std::optional<TRDGPassInputs<P>> PrepareInputs(IRDGPassBuilder& Pass,
		P Parameters, std::span<const FShaderBinding> Bindings, std::span<const FRHIVertexBinding> Streams);

	/// Dynamic material passes use the same validation, access declarations and
	/// rendering scope as typed shaders. Setup declares only non-attachment resources.
	[[nodiscard]] bool AddPass(std::string_view Name, FRDGRenderTargetBindingSlots Targets,
		TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&, const FRHIRenderTargetLayout&)> SetupFn,
		ERDGPassFlags Flags = ERDGPassFlags::None);

	/// Parameters (and all draws) are frozen by value. The pipeline must belong
	/// to this service. Invalid declarations reject the whole graph before recording.
	template<class S, bool Compute, class P = typename S::FParameters, class F>
	[[nodiscard]] bool AddPass(std::string_view Name, const TShaderPipeline<S, Compute>& Pipeline,
		P Parameters, F&& Record, ERDGPassFlags Flags = ERDGPassFlags::None);

	/// @brief Declares one render or compute pass in the DAG.
	///        Setup runs inline on the declaring thread. Return a const-invocable recorder
	///        with frozen inputs (see FRDGExecuteFn). A culled recorder will never run.
	///        Neither callbacks nor their destructors may re-enter registration, graph
	///        execution, waiting or service shutdown.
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
	/// Owned metadata only. Foreign, closed and stale handles do not resolve.
	[[nodiscard]] std::optional<FRHITextureDesc> GetTextureDesc(FRDGTextureHandle Handle) const noexcept
	{
		if (!IsValid()) return std::nullopt;
		return Recording->GetTextureDesc(Handle);
	}
	[[nodiscard]] FRHIExtent2D GetTextureExtent(FRDGTextureHandle Handle) const noexcept
	{
		const auto Desc = GetTextureDesc(Handle);
		return Desc ? FRHIExtent2D{Desc->Width, Desc->Height} : FRHIExtent2D{};
	}
	[[nodiscard]] ERHIFormat GetTextureFormat(FRDGTextureHandle Handle) const noexcept
	{
		const auto Desc = GetTextureDesc(Handle);
		return Desc ? Desc->Format : ERHIFormat::Unknown;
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
	/// Inspect completed declarations in this graph, independent of execution and culling.
	[[nodiscard]] FRDGBufferWrites GetBufferWrites(FRDGBufferHandle Handle) const noexcept
	{
		if (!IsValid()) return {};
		return Recording->GetBufferWrites(Handle);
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
	std::shared_ptr<Detail::IRDGRecording> Recording;
};

/// @brief Each builder has its own declaration storage. Separate builders can be
/// constructed in parallel, even for the same logical slot. Mutate each builder
/// from one thread at a time. Hand it to the driver for execution in dependency
/// order. Hold the service lease until all builders and their captures are gone.
/// Join declarations before service shutdown. Destruction discards unused work.
class FRDGBuilder final : private FRDGGraphView
{
public:
	[[nodiscard]] FRDGGraphView& View() noexcept { return *this; }

	using FRDGGraphView::operator bool;
	using FRDGGraphView::IsValid;
	using FRDGGraphView::HasBuildError;
	using FRDGGraphView::GetGraphId;
	using FRDGGraphView::SubmissionTicket;
	using FRDGGraphView::GetSlot;
	using FRDGGraphView::AllocObject;
	using FRDGGraphView::OnSlotReady;
	using FRDGGraphView::AddPass;
	using FRDGGraphView::CreateTransientTexture;
	using FRDGGraphView::CreateTransientBuffer;
	using FRDGGraphView::ImportRenderTarget;
	using FRDGGraphView::ImportExternalTexture;
	using FRDGGraphView::ImportExternalBuffer;
	using FRDGGraphView::GetRenderTargetLayout;
	using FRDGGraphView::PrepareInputs;
	using FRDGGraphView::GetTextureExtent;
	using FRDGGraphView::GetTextureFormat;
	using FRDGGraphView::GetBufferSize;
	using FRDGGraphView::GetBufferWrites;
	using FRDGGraphView::ImportSwapchainTexture;
	using FRDGGraphView::GetSwapchainExtent;
	using FRDGGraphView::GetSwapchainFormat;
	using FRDGGraphView::GetSwapchainTransform;
	using FRDGGraphView::SetPresentSource;
	using FRDGGraphView::GetPresentSource;

	explicit FRDGBuilder(IRDGService& Owner, FRDGGraphOptions Options = {});
	FRDGBuilder() noexcept = default;
	FRDGBuilder(const FRDGBuilder&) = delete;
	FRDGBuilder& operator=(const FRDGBuilder&) = delete;
	FRDGBuilder(FRDGBuilder&&) noexcept = default;
	FRDGBuilder& operator=(FRDGBuilder&& Other) noexcept;
	~FRDGBuilder() noexcept { Abort(); }

	/// Consumes this declaration once. Tasks must have been advanced at least
	/// once and must outlive all submissions. RDG never advances it.
	[[nodiscard]] FRDGExecution Execute(FTaskSystem& Tasks) noexcept;
	void Abort() noexcept
	{
		if (auto Current = std::move(Recording)) Current->Cancel();
	}

private:
	IRDGService* Service = nullptr;
};

/// Borrowed during feature declaration. Does not grant access to graph execution,
/// service lifetime, readback or resource retirement.
class IRDGPipelineCache
{
protected:
	~IRDGPipelineCache() = default;
	void BeginPipelineLifetime() noexcept { ++PipelineGeneration; }
	std::uint64_t PipelineGeneration = 0;
public:
	template<class S>
	[[nodiscard]] TComputePipeline<S> GetOrCreateComputePipeline(const TCompiledShader<S>& Shader);
	/// Copies vertex inputs and compiled bytes once. The physical variant is
	/// requested only after the pass has supplied its attachment slots.
	template<class S, class State = FRHIGraphicsPipelineState>
		requires std::is_same_v<State, FRHIGraphicsPipelineState>
	[[nodiscard]] TGraphicsPipeline<S> PrepareGraphicsPipeline(const TCompiledShader<S>& Shader,
		const State& Raster = {});

	/// Both caches own the pipelines until shutdown. Failures return invalid handles.
	[[nodiscard]] virtual FRHIPipelineHandle GetOrCreateGraphicsPipeline(
		const FRHIGraphicsPipelineDesc& Desc) = 0;
	[[nodiscard]] virtual FRHIComputePipelineHandle GetOrCreateComputePipeline(
		const FRHIComputePipelineDesc& Desc) = 0;
};

/// Borrowed only for feature attachment, resize and synchronous detach.
/// The device and graph owner alone drive submission, waits and shutdown.
class IRDGTargets
{
protected:
	~IRDGTargets() = default;
public:
	// ── Named persistent render targets ────────────────────────────────────────────────────

	virtual bool                      CreateOrResizeRenderTarget(std::string_view Name,
		const FRHITextureDesc& Desc, ERDGTargetStorage Storage = ERDGTargetStorage::PerSlot) = 0;
	virtual bool                      DestroyRenderTarget(std::string_view Name) = 0;
	[[nodiscard]] virtual bool        HasRenderTarget(std::string_view Name) const noexcept = 0;
	[[nodiscard]] virtual FRHIExtent2D GetRenderTargetExtent(std::string_view Name) const noexcept = 0;
	[[nodiscard]] virtual ERHIFormat  GetRenderTargetFormat(std::string_view Name) const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetRenderTargetCount() const noexcept = 0;

	[[nodiscard]] virtual bool        IsInitialized() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetSlotCount() const noexcept = 0;
};

/// @brief Construction and graph declaration are independent. The driver
/// serializes Execute, waits, target mutation, initialization and shutdown.
/// Switching task systems joins the previous CPU submission chain.
/// Callbacks must not re-enter execution or shutdown.
class IRDGService : private IRDGPipelineCache, private IRDGTargets
{
protected:
	friend class FRDGBuilder;
	virtual ~IRDGService() = default;
	virtual std::shared_ptr<Detail::IRDGRecording> OpenGraph(FRDGGraphOptions Options) = 0;
	virtual FRDGExecution ExecuteGraph(Detail::IRDGRecording& Graph, FTaskSystem& Tasks) noexcept = 0;

public:
	[[nodiscard]] IRDGTargets& Targets() noexcept { return *this; }
	using IRDGTargets::IsInitialized;
	using IRDGTargets::GetSlotCount;
	using IRDGTargets::CreateOrResizeRenderTarget;
	using IRDGTargets::DestroyRenderTarget;
	using IRDGTargets::HasRenderTarget;
	using IRDGTargets::GetRenderTargetExtent;
	using IRDGTargets::GetRenderTargetFormat;
	using IRDGTargets::GetRenderTargetCount;

	[[nodiscard]] IRDGPipelineCache& Pipelines() noexcept { return *this; }

	protected:
	using IRDGPipelineCache::BeginPipelineLifetime;
	using IRDGPipelineCache::PipelineGeneration;
public:
	using IRDGPipelineCache::GetOrCreateGraphicsPipeline;
	using IRDGPipelineCache::GetOrCreateComputePipeline;

	// ── Lifetime ───────────────────────────────────────────────────────────────────────────

	/// @brief Initializes RDG against the installed `IRHI` service.
	/// @param Pool           The driving `FWorkerPool` (e.g. `Engine.WorkerPool()` or module pool).
	///        Tasks must use this physical pool. Configure the device with at least
	///        Pool.GetParallelSlotCount() slots, including the assisting driver.
	///        The installed device is the sole source of the render ring depth.
	virtual bool Initialize(const FWorkerPool& Pool) = 0;
	virtual void Shutdown() = 0;

	/// Synchronous diagnostic capture on the driver, outside graph execution.
	/// Reads the current named version at mip/layer zero in its tracked state.
	/// Joins its last CPU submission without consuming WaitForSubmissions errors.
	/// Requires single-sample TransferSrc storage and a device-readable RGBA8/BGRA8
	/// format. Missing history, an unaccepted access or readback failure returns
	/// false with empty outputs. Only the copy waits on the last compute access.
	[[nodiscard]] virtual bool ReadbackRenderTarget(std::string_view Name, std::size_t Slot,
		std::uint32_t& OutWidth, std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8) noexcept = 0;

	// ── Content-hashed PSO cache ───────────────────────────────────────────────────────────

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
	/// Thread-safe copy since Initialize, including allocations during failed builds.
	/// Excludes imports, swapchain images and persistent render targets.
	[[nodiscard]] virtual FRDGTransientStats GetTransientStats() const noexcept = 0;

	/// @brief Driver-thread barrier for submitted CPU recording/submission jobs,
	/// not a GPU idle wait. Returns false if any async submission failed since
	/// the previous drain, including slots already recycled. Do not call from
	/// inside a pass. The task system must outlive the drain or shutdown.
	[[nodiscard]] virtual bool        WaitForSubmissions() noexcept = 0;
};

inline FRDGBuilder::FRDGBuilder(IRDGService& Owner, FRDGGraphOptions Options)
	: FRDGGraphView(Owner.OpenGraph(Options)), Service(&Owner)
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

#include <RDG/ShaderPass.h>
