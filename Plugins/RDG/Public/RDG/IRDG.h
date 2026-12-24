// Adapted from Maho2 Render (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Flat Render Dependency Graph (`IRDGPassBuilder` / `IRDGBuilder` / `IRDGFeature` / `IRDGService`).
///
/// This header is PURE MECHANISM shared by 2D sprite pipelines, declarative UI, mobile forward 3D,
/// PC GPU-driven rendering, and off-screen compute/bake tasks:
///   - Flat frame graph scheduled directly onto the driving `FTaskSystem` (no nested task graph, no
///     private worker pool);
///   - Automatic image & buffer barrier derivation during serial setup, with explicit error propagation
///     when pass/barrier/resource budgets are exceeded or stale handles are used;
///   - Named persistent render targets (per-ring-slot), frame-local transient texture/buffer pools,
///     and externally owned texture/buffer imports;
///   - Extensible `IRDGFeature` ordering by numeric priority (`GetPriority()`) with named convention
///     constants (`KRDGPriority*`) — never hard-coding a mandatory 3D stage;
///   - Direct frame-graph execution (`ExecuteFrame`) for callers that declare passes ad-hoc without
///     registering persistent features, alongside feature-driven `BuildFrame`;
///   - Multi-stream geometry pool, `IVertexFactory` registry, content-hashed Graphics/Compute PSO
///     cache, and asynchronous per-pass GPU timing.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <RDG/VertexFactory.h>
#include <RHI/IRHI.h>
#include <Runtime/Async/TaskSystem.h>
#include <Runtime/Async/UniqueFunction.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief Sentinel returned by `IRDGService::UploadMeshGeometry` on failure.
inline constexpr std::uint32_t KInvalidMeshId = 0xFFFFFFFFu;

/// @brief Conventional feature execution priorities (lower runs first; any int32_t is valid).
///        These are purely ordering conventions — a 2D or UI-only app never has to register a 3D feature.
inline constexpr std::int32_t KRDGPrioritySetup       = 0;
inline constexpr std::int32_t KRDGPriorityGeometry    = 1000;
inline constexpr std::int32_t KRDGPriorityPostProcess = 2000;
inline constexpr std::int32_t KRDGPriorityOverlay     = 3000;

/// @brief One RDG pass's real GPU execution duration (milliseconds) from hardware timestamp queries.
struct FRDGPassGpuTiming
{
	std::string PassName;
	double      DurationMs = 0.0;
};

/// @brief Generation-checked RDG texture handle owned/tracked by the frame graph.
struct FRDGTextureHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FRDGTextureHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FRDGTextureHandle&) const noexcept = default;
};

/// @brief Generation-checked RDG buffer handle owned/tracked by the frame graph.
struct FRDGBufferHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FRDGBufferHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FRDGBufferHandle&) const noexcept = default;
};

/// @brief Everything a pass needs at parallel worker execution time.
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

/// @brief Setup-time view of one pass: declares RDG reads/writes and exposes the underlying task builder.
class IRDGPassBuilder
{
public:
	virtual ~IRDGPassBuilder() = default;

	/// @brief Declares a texture read in `DesiredState`. Returns false on stale handle or barrier overflow.
	virtual bool ReadTexture(FRDGTextureHandle Handle,
		ERHITextureState DesiredState = ERHITextureState::ShaderRead) = 0;

	/// @brief Declares a texture write in `DesiredState` (`Undefined` derives Color/Depth attachment).
	///        Same-state consecutive writes to `StorageWrite` automatically emit a write-after-write barrier.
	///        Returns false on stale handle or barrier overflow.
	virtual bool WriteTexture(FRDGTextureHandle Handle,
		ERHITextureState DesiredState = ERHITextureState::Undefined) = 0;

	/// @brief Declares a buffer read in `DesiredState`. Returns false on stale handle or barrier overflow.
	virtual bool ReadBuffer(FRDGBufferHandle Handle,
		ERHIBufferState DesiredState = ERHIBufferState::ShaderRead) = 0;

	/// @brief Declares a buffer write in `DesiredState` (`Undefined` defaults to `StorageReadWrite`).
	///        Same-state consecutive writes automatically emit a write-after-write barrier.
	///        Returns false on stale handle or barrier overflow.
	virtual bool WriteBuffer(FRDGBufferHandle Handle,
		ERHIBufferState DesiredState = ERHIBufferState::StorageReadWrite) = 0;

	/// @brief Exposes the pass task's `FTaskBuilder` so a caller can also declare CPU data dependencies.
	[[nodiscard]] virtual FTaskBuilder& GetTaskBuilder() noexcept = 0;

	/// @brief True if any declaration in this pass failed (stale handle or barrier budget exceeded).
	[[nodiscard]] virtual bool HasError() const noexcept = 0;
};

/// @brief Frame-local RDG builder passed to features and direct frame-build callbacks.
class IRDGBuilder
{
public:
	virtual ~IRDGBuilder() = default;

	/// @brief Adds one render/compute pass to the driving `FTaskSystem`.
	///        Returns `KInvalidTaskHandle` and marks the frame faulted if the pass budget is exhausted
	///        or if any resource/barrier declaration inside `SetupFn` failed.
	virtual FTaskHandle AddPass(std::string_view Name,
		TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn) = 0;

	virtual FRDGTextureHandle CreateTransientTexture(const FRHITextureDesc& Desc) = 0;

	[[nodiscard]] virtual FRDGTextureHandle ImportRenderTarget(std::string_view Name) = 0;
	[[nodiscard]] virtual FRDGTextureHandle ImportExternalTexture(std::string_view Name,
		FRHITextureHandle Texture, const FRHITextureDesc& Desc,
		ERHITextureState InitialState = ERHITextureState::ShaderRead) = 0;
	[[nodiscard]] virtual FRHIExtent2D      GetTextureExtent(FRDGTextureHandle Handle) const noexcept = 0;
	[[nodiscard]] virtual ERHIFormat        GetTextureFormat(FRDGTextureHandle Handle) const noexcept = 0;

	virtual FRDGBufferHandle CreateTransientBuffer(const FRHIBufferDesc& Desc) = 0;
	[[nodiscard]] virtual FRDGBufferHandle ImportExternalBuffer(std::string_view Name,
		FRHIBufferHandle Buffer, const FRHIBufferDesc& Desc,
		ERHIBufferState InitialState = ERHIBufferState::ShaderRead) = 0;
	[[nodiscard]] virtual std::uint64_t    GetBufferSize(FRDGBufferHandle Handle) const noexcept = 0;

	/// @brief Names the RDG texture this frame's present pass will blit to the swapchain.
	///        Starts invalid every frame; leaving it unset performs an off-screen submit with no present.
	///        Passing a stale handle returns false and does not overwrite a valid present source.
	virtual bool                      SetPresentSource(FRDGTextureHandle Handle) noexcept = 0;
	[[nodiscard]] virtual FRDGTextureHandle GetPresentSource() const noexcept = 0;

	[[nodiscard]] virtual FRHIExtent2D GetSwapchainExtent() const noexcept = 0;

	/// @brief True if any pass/barrier/budget fault occurred while building this frame.
	///        When true, the frame submit is aborted rather than submitting a partial graph to the GPU.
	[[nodiscard]] virtual bool HasBuildError() const noexcept = 0;
};

class IRDGService;

/// @brief Pluggable rendering contributor (2D sprites, declarative UI, 3D forward, GPU-driven, post, ...).
///        Ordered deterministically by `GetPriority()` (ascending), with registration order breaking ties.
class IRDGFeature
{
public:
	virtual ~IRDGFeature() = default;

	[[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

	/// @brief Execution order priority (lower runs first; defaults to `KRDGPriorityGeometry`).
	[[nodiscard]] virtual std::int32_t GetPriority() const noexcept { return KRDGPriorityGeometry; }

	/// @brief Called when registered on an initialized RDG service (or during `IRDGService::Initialize`).
	virtual bool InitializeResources(IRDGService& RDG, IRHI& RHI) = 0;

	/// @brief Called on unregistration or before `IRDGService::Shutdown`.
	virtual void ReleaseResources(IRHI& RHI) = 0;

	/// @brief Contributes this frame's passes to the flat RDG.
	virtual void SetupPasses(IRDGBuilder& Builder, const FFrameAdvance& Adv) = 0;
};

/// @brief Callback form for direct/ad-hoc frame graph declaration (`IRDGService::ExecuteFrame`).
using FRDGFrameSetupFn = TUniqueFunction<void(IRDGBuilder&, const FFrameAdvance&)>;

/// @brief The RDG service (`MahoRDG`): single rendering interface for all upper-layer render logic.
class IRDGService
{
protected:
	virtual ~IRDGService() = default;

public:
	// ── Lifetime ───────────────────────────────────────────────────────────────────────────

	/// @brief Initializes the frame graph against the installed `IRHI` service.
	/// @param Pool           The driving `FWorkerPool` (e.g. `Engine.WorkerPool()` or module pool).
	/// @param FramesInFlight Frame ring depth `K` (must match `IRHI::GetFramesInFlight()`).
	virtual bool Initialize(const FWorkerPool& Pool, std::size_t FramesInFlight) = 0;
	virtual void Shutdown() = 0;

	// ── Features ───────────────────────────────────────────────────────────────────────────

	virtual bool RegisterFeature(IRDGFeature* Feature) = 0;
	virtual bool UnregisterFeature(IRDGFeature* Feature) = 0;

	// ── Frame execution ────────────────────────────────────────────────────────────────────

	/// @brief Runs all registered `IRDGFeature`s in ascending priority order, then submits (and
	///        optionally presents if `SetPresentSource` was called).
	/// @return `true` when the frame graph built cleanly and scheduled its submit task; `false` when
	///         a build error (budget overflow, stale handle barrier failure, invalid state) aborted submit.
	virtual bool BuildFrame(FTaskSystem& System, const FFrameAdvance& Adv) = 0;

	/// @brief Builds and submits a frame by invoking `SetupFn` directly (in addition to or without
	///        registered features). If `bIncludeRegisteredFeatures` is true, registered features run in
	///        priority order before `SetupFn`.
	virtual bool ExecuteFrame(FTaskSystem& System, const FFrameAdvance& Adv,
		FRDGFrameSetupFn SetupFn, bool bIncludeRegisteredFeatures = false) = 0;

	// ── Multi-stream mesh geometry pool ────────────────────────────────────────────────────

	virtual std::uint32_t             UploadMeshGeometry(const FMeshGeometryUploadDesc& Desc) = 0;
	virtual bool                      DestroyMeshGeometry(std::uint32_t MeshId) = 0;
	[[nodiscard]] virtual FMeshGeometry GetMeshGeometry(std::uint32_t MeshId) const noexcept = 0;
	[[nodiscard]] virtual std::size_t   GetLiveMeshGeometryCount() const noexcept = 0;

	// ── Vertex factories ───────────────────────────────────────────────────────────────────

	virtual bool                        RegisterVertexFactory(IVertexFactory* Factory) = 0;
	virtual bool                        UnregisterVertexFactory(IVertexFactory* Factory) = 0;
	[[nodiscard]] virtual const IVertexFactory* FindVertexFactory(const void* TypeId) const noexcept = 0;
	[[nodiscard]] virtual std::size_t   GetVertexFactoryCount() const noexcept = 0;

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

	virtual bool                      GetLastFrameGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings) const = 0;
	[[nodiscard]] virtual FTaskHandle GetLastSubmitTaskHandle() const noexcept = 0;
	[[nodiscard]] virtual bool        LastSubmitSucceeded() const noexcept = 0;
	[[nodiscard]] virtual bool        IsInitialized() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetFramesInFlight() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetFeatureCount() const noexcept = 0;
	[[nodiscard]] virtual FRHIExtent2D GetSwapchainExtent() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetTransientTextureCreateCount() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetTransientTextureReuseCount() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetTransientBufferCreateCount() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetTransientBufferReuseCount() const noexcept = 0;
};

/// @brief Acquires a lifetime-protected lease on the RDG service.
[[nodiscard]] inline TServiceLease<IRDGService> GetRDGService(
	const FServiceRegistry& Services = GetServiceRegistry())
{
	return Services.Acquire<IRDGService>();
}

} // namespace Maho
