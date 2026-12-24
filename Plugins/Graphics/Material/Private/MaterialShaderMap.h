// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Permutation job table, SPIR-V state machine, and graphics/compute/fallback PSO caches.
#pragma once

#include <Material/MaterialShaderABI.h>
#include <Material/MaterialTypes.h>
#include <RHI/IRHI.h>
#include <RHI/RHIDeferredDestroy.h>
#include <ShaderCompiler/IShaderCompiler.h>

#include <cstddef>
#include <cstdint>
#include <string>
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
	FMaterialShaderKey           Key{};
	FMaterialHash128             Identity{};
	std::string                  VertexFactoryName;
	std::string                  PassName;
	std::string                  DebugName;
	bool                         bBindless = false;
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
		bool bBindless, std::vector<EShaderStageType> RequiredStages,
		std::vector<std::pair<std::string, std::int32_t>> StaticSwitches,
		std::string DebugName);

	[[nodiscard]] FMaterialShaderJob*       FindJob(std::size_t JobIndex) noexcept;
	[[nodiscard]] const FMaterialShaderJob* FindJob(std::size_t JobIndex) const noexcept;
	[[nodiscard]] std::size_t               FindJobIndexByIdentity(const FMaterialHash128& Identity) const noexcept;

	void RecordCompileAttempt() noexcept { ++CompileAttempts; }
	void RecordPipelineHit() noexcept { ++PipelineCacheHits; }

	[[nodiscard]] std::uint32_t CountPendingOrCompiling() const noexcept;
	[[nodiscard]] std::uint32_t CountReady() const noexcept;
	[[nodiscard]] std::uint32_t GetCompileAttempts() const noexcept { return CompileAttempts; }
	[[nodiscard]] std::uint32_t GetPipelineCacheHits() const noexcept { return PipelineCacheHits; }

	[[nodiscard]] FRHIPipelineHandle FindGraphicsPipeline(std::size_t JobIndex, std::uint64_t SubKey) noexcept;
	[[nodiscard]] bool               HasGraphicsPipeline(std::size_t JobIndex, std::uint64_t SubKey) const noexcept;
	void                             StoreGraphicsPipeline(std::size_t JobIndex, std::uint64_t SubKey,
		FRHIPipelineHandle Handle);

	[[nodiscard]] FRHIComputePipelineHandle FindComputePipeline(std::size_t JobIndex, std::uint64_t SubKey) noexcept;
	[[nodiscard]] bool                      HasComputePipeline(std::size_t JobIndex, std::uint64_t SubKey) const noexcept;
	void                                    StoreComputePipeline(std::size_t JobIndex, std::uint64_t SubKey,
		FRHIComputePipelineHandle Handle);

	[[nodiscard]] FRHIPipelineHandle FindFallbackPipeline(std::uint64_t SubKey) noexcept;
	void                             StoreFallbackPipeline(std::uint64_t SubKey, FRHIPipelineHandle Handle);

	[[nodiscard]] std::size_t GetGraphicsPipelineCount() const noexcept;
	[[nodiscard]] std::size_t GetComputePipelineCount() const noexcept;

	/// @brief Retires pipelines of one job via epoch-gated deferred destruction (used during hot-reload cleanup).
	void RetireJobPipelines(std::size_t JobIndex, IRHI* Rhi, FRHIDeferredDestroyQueue* DeferredQueue);

	/// @brief Destroys all cached GPU pipelines immediately (used on `Shutdown` after `WaitIdle`).
	void ReleaseAllPipelines(IRHI* Rhi);
	void Reset();

	[[nodiscard]] std::vector<FMaterialShaderJob>& Jobs() noexcept { return JobList; }
	[[nodiscard]] const std::vector<FMaterialShaderJob>& Jobs() const noexcept { return JobList; }

private:
	struct FHash128Hasher
	{
		std::size_t operator()(const FMaterialHash128& K) const noexcept
		{
			const std::uint64_t M = (K.High * 0x9E3779B97F4A7C15ull) ^ (K.Low + (K.High << 6u));
			return static_cast<std::size_t>(M ^ (M >> 32u));
		}
	};

	std::vector<FMaterialShaderJob>                                           JobList;
	std::unordered_map<FMaterialHash128, std::size_t, FHash128Hasher>         JobIndexByIdentity;
	std::unordered_map<std::size_t, std::vector<FMaterialPipelineEntry>>      GraphicsPipelines;
	std::unordered_map<std::size_t, std::vector<FMaterialComputePipelineEntry>> ComputePipelines;
	std::vector<FMaterialPipelineEntry>                                       FallbackPipelines;

	std::uint32_t CompileAttempts   = 0;
	std::uint32_t PipelineCacheHits = 0;
};

} // namespace Maho::MaterialDetail
