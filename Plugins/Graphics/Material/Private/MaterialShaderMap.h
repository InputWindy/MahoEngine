// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Permutation job table, SPIR-V state machine, and graphics/compute/fallback PSO caches.
#pragma once

#include <Material/MaterialShaderABI.h>
#include <Material/MaterialTemplates.h>
#include <Material/MaterialTypes.h>
#include <RHI/IRHI.h>
#include <RHI/RHIDeferredDestroy.h>
#include <ShaderCompiler/IShaderCompiler.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <map>
#include <unordered_map>
#include <vector>

namespace Maho::MaterialDetail
{

enum class EMaterialShaderJobState : std::uint8_t
{
	Pending   = 0,
	Compiling = 1,
	Ready     = 2,
	Failed    = 3,
};

struct FMaterialShaderJob
{
	// One use per active master/override binding, prewarm pin or last returned exact target.
	std::size_t                  Uses = 0;
	FMaterialShaderKey           Key{};
	FMaterialHash128             Identity{};
	std::string                  VertexFactoryName;
	std::string                  PassName;
	std::string                  DebugName;
	FMaterialPassBindingLayout    Bindings{};
	std::vector<EShaderStageType> RequiredStages;
	std::vector<std::pair<std::string, std::int32_t>> StaticSwitches;

	EMaterialShaderJobState      State = EMaterialShaderJobState::Pending;

	std::vector<std::uint32_t>   VertexSpirv;
	std::vector<std::uint32_t>   FragmentSpirv;
	std::vector<std::uint32_t>   ComputeSpirv;

	FMaterialCompileDiagnostic   Diagnostic{};

	[[nodiscard]] bool HasAllStages() const noexcept
	{
		for (const EShaderStageType Stage : RequiredStages)
		{
			if (Stage == EShaderStageType::Vertex && VertexSpirv.empty()) return false;
			if (Stage == EShaderStageType::Fragment && FragmentSpirv.empty()) return false;
			if (Stage == EShaderStageType::Compute && ComputeSpirv.empty()) return false;
		}
		return !RequiredStages.empty();
	}
};

struct FMaterialPipelineEntry
{
	std::uint64_t      SubKey = 0;
	FRHIPipelineHandle Handle{};
	bool               bFallback = false;
};

struct FMaterialComputePipelineEntry
{
	std::uint64_t             SubKey = 0;
	FRHIComputePipelineHandle Handle{};
};

class FMaterialShaderMapRegistry
{
public:
	std::size_t RegisterOrFindJob(const FMaterialShaderKey& Key,
		std::string VertexFactoryName, std::string PassName,
		FMaterialPassBindingLayout&& Bindings, std::vector<EShaderStageType> RequiredStages,
		std::vector<std::pair<std::string, std::int32_t>> StaticSwitches,
		std::string DebugName);

	[[nodiscard]] FMaterialShaderJob*       FindJob(std::size_t JobIndex) noexcept;
	[[nodiscard]] const FMaterialShaderJob* FindJob(std::size_t JobIndex) const noexcept;
	void Retain(std::size_t Index);
	/// True if the last use disappeared. The owner can then cancel any undispatched PSO requests.
	bool Release(std::size_t Index, IRHI* Rhi, FRHIDeferredDestroyQueue& Deferred);

	void RecordCompileAttempt() noexcept { ++CompileAttempts; }
	void RecordPipelineHit() noexcept { ++PipelineCacheHits; }

	[[nodiscard]] std::uint32_t CountPendingOrCompiling() const noexcept;
	[[nodiscard]] std::uint32_t CountReady() const noexcept;
	[[nodiscard]] std::uint32_t GetCompileAttempts() const noexcept { return CompileAttempts; }
	[[nodiscard]] std::uint32_t GetPipelineCacheHits() const noexcept { return PipelineCacheHits; }

	[[nodiscard]] FRHIPipelineHandle FindGraphicsPipeline(std::size_t JobIndex, std::uint64_t SubKey,
		bool bFallback = false) noexcept;
	[[nodiscard]] bool               HasGraphicsPipeline(std::size_t JobIndex, std::uint64_t SubKey) const noexcept;
	void                             StoreGraphicsPipeline(std::size_t JobIndex, std::uint64_t SubKey,
		FRHIPipelineHandle Handle, FRHIDeferredDestroyQueue& Deferred, const IRHI& Rhi, bool bFallback = false);

	[[nodiscard]] FRHIComputePipelineHandle FindComputePipeline(std::size_t JobIndex, std::uint64_t SubKey) noexcept;
	[[nodiscard]] bool                      HasComputePipeline(std::size_t JobIndex, std::uint64_t SubKey) const noexcept;
	void                                    StoreComputePipeline(std::size_t JobIndex, std::uint64_t SubKey,
		FRHIComputePipelineHandle Handle);

	[[nodiscard]] std::size_t GetGraphicsPipelineCount() const noexcept;
	[[nodiscard]] std::size_t GetComputePipelineCount() const noexcept;

	/// Under the material lock, prepare for a batch of releases before detaching
	/// any bindings. The same lock serializes all producers of this queue.
	void ReserveRetirements(FRHIDeferredDestroyQueue& Deferred) const;

	/// @brief Retires pipelines of one job via epoch-gated deferred destruction (used during hot-reload cleanup).
	void RetireJobPipelines(std::size_t JobIndex, IRHI* Rhi, FRHIDeferredDestroyQueue* DeferredQueue);

	/// @brief Destroys all cached GPU pipelines immediately (used on `Shutdown` after `WaitIdle`).
	void ReleaseAllPipelines(IRHI* Rhi);
	void Reset();

	[[nodiscard]] auto& Jobs() noexcept { return JobList; }
	[[nodiscard]] const auto& Jobs() const noexcept { return JobList; }

private:
	struct FHash128Hasher
	{
		std::size_t operator()(const FMaterialHash128& K) const noexcept
		{
			const std::uint64_t M = (K.High * 0x9E3779B97F4A7C15ull) ^ (K.Low + (K.High << 6u));
			return static_cast<std::size_t>(M ^ (M >> 32u));
		}
	};

	// Monotonic IDs avoid aliasing late completions. Keep registration order for pump budgets.
	std::size_t NextJobIndex = 0;
	std::map<std::size_t, FMaterialShaderJob> JobList;
	std::unordered_map<FMaterialHash128, std::size_t, FHash128Hasher>         JobIndexByIdentity;
	std::unordered_map<std::size_t, std::vector<FMaterialPipelineEntry>>      GraphicsPipelines;
	std::unordered_map<std::size_t, std::vector<FMaterialComputePipelineEntry>> ComputePipelines;

	std::size_t CachedPipelineCount = 0; // Includes fallback graphics PSOs, unlike public stats.
	std::uint32_t CompileAttempts   = 0;
	std::uint32_t PipelineCacheHits = 0;
};

} // namespace Maho::MaterialDetail
