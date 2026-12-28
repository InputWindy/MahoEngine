// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Public service interface (`IMaterialService`) for the pipeline-extensible Material mechanism layer.
///
/// Key guarantees:
///   - **Works with zero GPU.** All CPU operations (static analysis, sandbox, frozen parameter layout,
///     SHA-256 content hashing, GLSL emission / `CompileCheck`, `#line` diagnostic mapping, JSON & Binary
///     serialization, DDC key derivation) run cleanly when `IRHI` is absent (`IsGpuReady() == false`).
///   - **Zero-recompile instances.** Editing Uniform / CustomData values on an `FMaterialInstanceHandle`
///     only marks dirty byte ranges in the unified dynamic `MaterialParamSSBO`.
///   - **Pipeline-agnostic.** Upper renderers (UI, 2D sprites, mobile forward 3D, PC 3A deferred/compute)
///     register their own `IMaterialVertexFactory`, `IMaterialShadingModel`, and `IMaterialPassTemplate`.
///   - **Safe lifecycle (R0-3 / R1-9 / R1-10).** Service accessed via `TServiceLease<IMaterialService>`;
///     async SPIR-V compilation runs under `IAsyncRuntime::ForModule("Material")` so `RequestStop` /
///     `PollStop` drain cleanly without leaking tasks or GPU handles.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Material/MaterialIR.h>
#include <Material/MaterialParamLayout.h>
#include <Material/MaterialPsoCache.h>
#include <Material/MaterialShaderABI.h>
#include <Material/MaterialTemplates.h>
#include <Material/MaterialTypes.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

/// Ready also covers a clean slot or a CPU-only service. SlotBusy can be retried after
/// render slot admission. Failed preserves pending uploads for the next attempt.
enum class EMaterialFlushResult : std::uint8_t { Ready, SlotBusy, Failed, StaleSnapshot };

/// Exact never substitutes a checker or a previously compiled variant.
enum class EMaterialPipelinePolicy : std::uint8_t { Exact, AllowFallback };

/// One physical allocation and the matching offsets. Revision changes on resize or restart.
struct FMaterialParameterSnapshot
{
	FMaterialGlobalConstants Constants{};
	FRHIBufferHandle         Buffer{};
	std::uint64_t            Revision = 0;
	FRHIBufferDesc           BufferDesc{};
};

/// Service calls are internally synchronized. Serialize Initialize/Shutdown, pumping and GPU
/// resource use on the renderer's driving thread, after CPU recording using old handles ends.
/// The owner must keep the RHI device alive through Shutdown. Other threads may edit instances,
/// query, analyze or CompileCheck under a lease. Serialize edits with recording if their values
/// must be visible to one frame. Stop rejects new work even through existing leases. Synchronous
/// cleanup runs only after all leases return. Allocation failures may propagate from non-noexcept
/// calls. Template callbacks must be deterministic, non-reentrant and must not throw.

class IMaterialService
{
protected:
	virtual ~IMaterialService() = default;

public:
	// ── 1. Lifecycle (GPU optional) ────────────────────────────────────────────────────────

	/// @brief Initializes the service. Supports operation without IRHI / IVirtualFileSystem
	///        (CPU-only mode and in-memory DDC). Requested async servers must start successfully.
	///        A standalone host without Runtime/Async must disable both async options explicitly.
	///        If optional Reflect first appears after startup, run its first Initialize on the
	///        module driver. Keep the same provider until teardown. A host-supplied registry
	///        must outlive Material even if its public service registration is withdrawn.
	///        The host must serialize ownership changes for the same reflected type IDs
	///        with Material startup, initialization and teardown. Never replace live entries.
	[[nodiscard]] virtual bool Initialize(const FMaterialServiceConfig& Config = {}) = 0;
	virtual void               Shutdown() = 0;
	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;
	[[nodiscard]] virtual bool IsGpuReady() const noexcept = 0;

	// ── 2. Three-axis template registration (pipeline extensibility) ───────────────────────

	/// @brief Registers a shader-side vertex factory. Caller retains ownership and must unregister
	///        before destroying the object (or before module unload). Applies to all three axes.
	///        Registration freezes the name, code hash and implementation until unregister.
	///        Unregister serializes with active calls, including CompileCheck. Never wait for
	///        the unregistering thread from within a callback. Success
	///        fences all internal uses, including CompileCheck. External users of Find* pointers
	///        must independently serialize their use with unregister, shutdown and module unload.
	/// Factory and pass names must be stable, nonempty and contain no embedded NULs.
	virtual bool RegisterVertexFactory(const IMaterialVertexFactory* Factory) = 0;
	virtual bool UnregisterVertexFactory(std::string_view Name) = 0;
	[[nodiscard]] virtual const IMaterialVertexFactory* FindVertexFactory(
		std::string_view Name) const noexcept = 0;

	virtual bool RegisterShadingModel(const IMaterialShadingModel* Model) = 0;
	virtual bool UnregisterShadingModel(std::string_view Name) = 0;
	[[nodiscard]] virtual const IMaterialShadingModel* FindShadingModel(
		std::string_view Name) const noexcept = 0;

	virtual bool RegisterPassTemplate(const IMaterialPassTemplate* PassTemplate) = 0;
	virtual bool UnregisterPassTemplate(std::string_view Name) = 0;
	[[nodiscard]] virtual const IMaterialPassTemplate* FindPassTemplate(
		std::string_view Name) const noexcept = 0;

	// ── 3. L0 Master Materials ─────────────────────────────────────────────────────────────

	/// @brief Analyzes, freezes layout, hashes, and registers a Master Material.
	///        Enqueues permitted permutations across currently registered `(VF, PassTemplate)` pairs.
	virtual FMaterialHandle RegisterMaterial(const FMaterialAsset& Master,
		FMaterialCompileDiagnostic* OutDiag = nullptr) = 0;

	/// @brief Hot-reloads a Master Material. Previous ready pipelines remain active until the new
	///        permutations finish compiling and swap cleanly at a frame boundary.
	virtual bool UpdateMaterial(FMaterialHandle Handle, const FMaterialAsset& Master,
		FMaterialCompileDiagnostic* OutDiag = nullptr) = 0;

	virtual bool UnregisterMaterial(FMaterialHandle Handle) = 0;
	[[nodiscard]] virtual bool GetMaterial(FMaterialHandle Handle, FMaterialAsset& OutMaster) const = 0;

	// ── 4. L2 Material Instances & L3 CustomData (0 recompiles on value edits) ─────────────

	/// Handles expire on destruction or service restart. An empty ParentInstance in UpdateInstance
	/// detaches from the parent while keeping the same master. Destroy detaches immediate children
	/// and recomputes their subtrees. Reparenting across masters or beyond the depth limit fails.
	virtual FMaterialInstanceHandle CreateInstance(const FMaterialInstanceAsset& InstanceDesc) = 0;
	virtual bool UpdateInstance(FMaterialInstanceHandle Handle,
		const FMaterialInstanceAsset& InstanceDesc) = 0;
	virtual bool DestroyInstance(FMaterialInstanceHandle Handle) = 0;

	virtual bool SetInstanceScalar(FMaterialInstanceHandle Handle, std::string_view Name, float Value) = 0;
	virtual bool SetInstanceVector(FMaterialInstanceHandle Handle, std::string_view Name,
		const FVec4& Value) = 0;
	virtual bool SetInstanceInt(FMaterialInstanceHandle Handle, std::string_view Name,
		std::int32_t Value) = 0;
	virtual bool SetInstanceBool(FMaterialInstanceHandle Handle, std::string_view Name, bool Value) = 0;
	virtual bool SetInstanceTexture(FMaterialInstanceHandle Handle, std::string_view Name,
		FMaterialTextureRef Ref) = 0;
	virtual bool SetInstanceMatrix(FMaterialInstanceHandle Handle, std::string_view Name,
		const FMat4& Value) = 0;
	virtual bool SetInstanceCustomData(FMaterialInstanceHandle Handle,
		const FVec4& CustomData0, const FVec4& CustomData1,
		const FVec4& CustomData2, const FVec4& CustomData3) = 0;

	[[nodiscard]] virtual bool GetInstanceParent(FMaterialInstanceHandle Handle,
		FMaterialHandle& OutParent) const = 0;

	// ── 5. Pure-CPU Analysis, Content Hashing & Diagnostics ────────────────────────────────

	virtual bool AnalyzeMaterial(const FMaterialAsset& Master,
		FMaterialStaticAnalysisResult& OutAnalysis,
		FMaterialParamLayout& OutLayout,
		FMaterialCompileDiagnostic& OutDiag) const = 0;

	/// @brief Runs sandbox analysis + GLSL emission for `(Master, VFName, PassName)` and, if
	///        `bInvokeShaderCompiler` is true and `IShaderCompiler` is installed, validates SPIR-V
	///        compilation and maps any compiler errors back to `(Section, Line)`.
	virtual bool CompileCheck(const FMaterialAsset& Master,
		std::string_view VertexFactoryName, std::string_view PassName,
		FMaterialCompileDiagnostic& OutDiag,
		std::string* OutGeneratedVertexGlsl = nullptr,
		std::string* OutGeneratedFragmentGlsl = nullptr,
		std::string* OutGeneratedComputeGlsl = nullptr,
		bool bInvokeShaderCompiler = true) const = 0;

	/// @brief Maps a raw GLSL compiler error log back to the authored code block & 1-based line.
	[[nodiscard]] virtual bool MapCompilerDiagnostic(const FMaterialAsset& Master,
		std::string_view RawCompilerLog, std::string_view ShaderName,
		FMaterialCompileDiagnostic& OutDiag) const = 0;

	[[nodiscard]] virtual bool GetMaterialParamLayout(FMaterialHandle Handle,
		FMaterialParamLayout& OutLayout) const = 0;
	[[nodiscard]] virtual bool GetMaterialAnalysis(FMaterialHandle Handle,
		FMaterialStaticAnalysisResult& OutAnalysis) const = 0;

	[[nodiscard]] virtual FMaterialHash128 ComputeMaterialContentHash(
		const FMaterialAsset& Master) const = 0;

	// ── 6. Per-Frame Runtime & Pipeline Retrieval ──────────────────────────────────────────

	/// @brief Starts / harvests asynchronous SPIR-V compile jobs (bounded by `MaxCompilesPerPump`)
	///        and flushes epoch-completed deferred GPU destructions.
	virtual void PumpAsyncCompilations() = 0;

	/// @brief Thread-safe snapshot of pending GPU parameter writes. False for invalid slots and CPU-only mode.
	///        Does not wait or upload. Query after parameter edits, before scheduling a slot-ready upload.
	[[nodiscard]] virtual bool HasDirtyParameters(std::size_t FrameSlot) const noexcept = 0;

	/// @brief Uploads coalesced dirty byte ranges of the unified `MaterialParamSSBO` for `FrameSlot`.
	/// Caller must finish prior CPU recording for this slot before attempting upload.
	/// Pass the captured snapshot revision to reject an intervening resize/restart. StaleSnapshot
	/// preserves dirty ranges. Discard that recording and capture fresh constants and buffer.
	/// Zero is for callers that serialize the entire capture/upload/record sequence with edits.
	[[nodiscard]] virtual EMaterialFlushResult TryFlushDirtyParameters(std::size_t FrameSlot,
		std::uint64_t ExpectedRevision = 0) = 0;

	/// Captures matching GPU buffer and global constants under one lock. Invalid slot, CPU-only
	/// and stopped services return an empty snapshot. Do not use a snapshot after a stale flush.
	[[nodiscard]] virtual FMaterialParameterSnapshot GetParameterSnapshot(
		std::size_t FrameSlot) const noexcept = 0;

	/// Request the current permutation and target. Exact returns an empty handle if unavailable
	/// (including queued compilation). AllowFallback explicitly permits the previous valid PSO
	/// or a supported graphics fallback. Neither policy changes the requested target layout.
	[[nodiscard]] virtual FRHIPipelineHandle GetGraphicsPipeline(
		FMaterialInstanceHandle Instance,
		std::string_view VertexFactoryName,
		std::string_view PassName,
		const FMaterialPipelineTargetDesc& TargetDesc,
		EMaterialPipelinePolicy Policy = EMaterialPipelinePolicy::Exact) = 0;

	/// Compute has no generic fallback. AllowFallback permits a previous valid PSO.
	[[nodiscard]] virtual FRHIComputePipelineHandle GetComputePipeline(
		FMaterialInstanceHandle Instance,
		std::string_view VertexFactoryName,
		std::string_view PassName,
		EMaterialPipelinePolicy Policy = EMaterialPipelinePolicy::Exact) = 0;

	/// Query without pumping, waiting or resolving a fallback. The optional
	/// diagnostic is reset on each query and copied out on Failed.
	[[nodiscard]] virtual EMaterialPermutationState GetPermutationState(FMaterialInstanceHandle Instance,
		std::string_view VertexFactoryName, std::string_view PassName,
		FMaterialCompileDiagnostic* Diagnostic = nullptr) const = 0;
	[[nodiscard]] bool IsPermutationReady(FMaterialInstanceHandle Instance,
		std::string_view VertexFactoryName, std::string_view PassName) const
	{
		return GetPermutationState(Instance, VertexFactoryName, PassName) == EMaterialPermutationState::Ready;
	}

	/// Header index or KMaterialInvalidSlot for a stale handle or a different requested master.
	[[nodiscard]] virtual std::uint32_t GetInstanceIndex(
		FMaterialInstanceHandle Instance, FMaterialHandle ExpectedMaster = {}) const noexcept = 0;

	/// @brief Shading bin id of `Instance` (pipeline-facing routing id).
	[[nodiscard]] virtual std::uint32_t GetShadingBinId(
		FMaterialInstanceHandle Instance) const noexcept = 0;

	[[nodiscard]] virtual FMaterialServiceStats GetStats() const noexcept = 0;

	// ── 7. Reserved 1x1 Default Textures (never null descriptors) ──────────────────────────

	[[nodiscard]] virtual FRHITextureHandle   GetDefaultWhiteTexture() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle   GetDefaultBlackTexture() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle   GetDefaultNormalTexture() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle   GetDefaultOrmTexture() const noexcept = 0;
	[[nodiscard]] virtual FMaterialTextureRef GetDefaultTextureRef(std::uint32_t DefaultSlotIndex) const noexcept = 0;

	// ── 8. Serialization (Reflect + Archive) & DDC ─────────────────────────────────────────

	virtual bool SerializeMaterialAsset(const FMaterialAsset& Asset, EMaterialCodecFormat Format,
		std::vector<std::byte>& OutBytes) const = 0;
	virtual bool DeserializeMaterialAsset(FMaterialAsset& OutAsset, EMaterialCodecFormat Format,
		std::span<const std::byte> Bytes) const = 0;

	virtual bool SerializeInstanceAsset(const FMaterialInstanceAsset& Asset, EMaterialCodecFormat Format,
		std::vector<std::byte>& OutBytes) const = 0;
	virtual bool DeserializeInstanceAsset(FMaterialInstanceAsset& OutAsset, EMaterialCodecFormat Format,
		std::span<const std::byte> Bytes) const = 0;

	[[nodiscard]] virtual std::uint64_t GetDdcHitCount() const noexcept = 0;
	[[nodiscard]] virtual std::uint64_t GetDdcMissCount() const noexcept = 0;

	/// @brief Drops the in-memory DDC layer only (disk `/Saved/MaterialDDC` blobs remain).
	virtual std::size_t ClearDdcMemoryCache() = 0;

	// ── 9. PSO Baking, Offline Cook Enumeration, Prewarm & Async PSO Creation ──────────────

	/// @brief Enables or disables runtime PSO recipe recording on `Get*Pipeline`.
	virtual void SetPsoRecordingEnabled(bool bEnabled) = 0;
	[[nodiscard]] virtual bool IsPsoRecordingEnabled() const noexcept = 0;

	/// @brief Exports all deduplicated PSO recipes recorded so far into `OutCollection`.
	virtual void ExportRecordedPsoCollection(FMaterialPsoCollection& OutCollection,
		std::string_view CollectionName = {}) const = 0;
	virtual void ClearRecordedPsoCollection() = 0;

	/// @brief Pure-CPU offline Cook enumerator: scans all registered Master Materials and live
	///        Instance static-switch variants against registered `(VF, PassTemplate)` pairs and
	///        supplied `PassTargets`, appending every `ShouldCompile == true` recipe (deduplicated).
	///        Skips graphics targets with invalid layouts. Works without a GPU.
	virtual std::size_t CollectCookPsoRecipes(
		std::span<const FMaterialCookPassTarget> PassTargets,
		FMaterialPsoCollection& OutCollection) const = 0;

	virtual bool SerializePsoCollection(const FMaterialPsoCollection& Collection,
		EMaterialCodecFormat Format, std::vector<std::byte>& OutBytes) const = 0;
	virtual bool DeserializePsoCollection(FMaterialPsoCollection& OutCollection,
		EMaterialCodecFormat Format, std::span<const std::byte> Bytes) const = 0;

	/// @brief Enqueues a baked/recorded PSO collection for staged loading-screen prewarm.
	///        Invalid graphics layouts are counted as failed before enqueueing.
	///        If preparing the batch throws, uncompleted recipes count as failed.
	///        The batch is finished and can be retried. A pump interrupted during
	///        PSO preparation may be resumed with another pump.
	///        Each call to `PumpAsyncCompilations` advances SPIR-V DDC loads/compiles and RHI PSO
	///        creation up to `MaxCompilesPerPump` / `MaxPsoCreatesPerPump`.
	///        Call `GetPrewarmProgress()` to drive a loading bar; pair with
	///        `IRHI::LoadPipelineCacheBytes` (before) and `IRHI::SavePipelineCacheBytes` (after).
	virtual std::uint32_t PrewarmPsoCollection(const FMaterialPsoCollection& Collection) = 0;

	/// @brief Returns current progress of the active `PrewarmPsoCollection` batch.
	[[nodiscard]] virtual FMaterialPsoPrewarmProgress GetPrewarmProgress() const noexcept = 0;

	/// @brief Enables/disables asynchronous RHI PSO creation for unrecorded runtime misses.
	///        When enabled, `Get*Pipeline` dispatches `RHI->Create*Pipeline` on the async
	///        server. While pending, only AllowFallback may substitute a PSO. Check
	///        IsAsyncPsoCreationEnabled after enabling. Failure leaves it false.
	virtual void SetAsyncPsoCreationEnabled(bool bEnabled) = 0;
	[[nodiscard]] virtual bool IsAsyncPsoCreationEnabled() const noexcept = 0;

	/// @brief True once the exact graphics PSO for `(Instance, VFName, PassName, TargetDesc)` is
	///        compiled and cached in `ShaderMap` (never returns true for a fallback PSO).
	[[nodiscard]] virtual bool IsGraphicsPipelineReady(
		FMaterialInstanceHandle Instance,
		std::string_view VertexFactoryName,
		std::string_view PassName,
		const FMaterialPipelineTargetDesc& TargetDesc) const = 0;

	/// @brief True once the exact compute PSO for `(Instance, VFName, PassName)` is cached in `ShaderMap`.
	[[nodiscard]] virtual bool IsComputePipelineReady(
		FMaterialInstanceHandle Instance,
		std::string_view VertexFactoryName,
		std::string_view PassName) const = 0;

	/// @brief Captures a read-only diagnostic snapshot of live materials, instances, PSO counts,
	///        shader permutation states, and compilation diagnostics for Agent inspection.
	virtual void GetInspectSnapshot(FMaterialServiceInspectSnapshot& OutSnapshot) const
	{
		OutSnapshot = FMaterialServiceInspectSnapshot{};
	}
};

/// @brief Acquires a lifetime-protected lease on the Material service.
[[nodiscard]] inline TServiceLease<IMaterialService> GetMaterialService(
	const FServiceRegistry& Services = GetServiceRegistry())
{
	return Services.Acquire<IMaterialService>();
}

} // namespace Maho
