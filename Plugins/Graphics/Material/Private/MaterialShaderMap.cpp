// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Implementation of the ShaderMap job registry and graphics/compute/fallback PSO caches.

#include "MaterialShaderMap.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace Maho::MaterialDetail
{

std::size_t FMaterialShaderMapRegistry::RegisterOrFindJob(const FMaterialShaderKey& Key,
	std::string VertexFactoryName, std::string PassName,
	bool bBindless, std::vector<EShaderStageType> RequiredStages,
	std::vector<std::pair<std::string, std::int32_t>> StaticSwitches,
	std::string DebugName)
{
	const FMaterialHash128 Identity = Key.ComputeIdentity();
	const auto             Found    = JobIndexByIdentity.find(Identity);
	if (Found != JobIndexByIdentity.end())
	{
		return Found->second;
	}

	const std::size_t Index = JobList.size();
	FMaterialShaderJob Job{};
	Job.Key               = Key;
	Job.Identity          = Identity;
	Job.VertexFactoryName = std::move(VertexFactoryName);
	Job.PassName          = std::move(PassName);
	Job.DebugName         = std::move(DebugName);
	Job.bBindless         = bBindless;
	Job.RequiredStages    = std::move(RequiredStages);
	Job.StaticSwitches    = std::move(StaticSwitches);
	Job.State             = EMaterialShaderJobState::Pending;

	JobList.push_back(std::move(Job));
	JobIndexByIdentity.emplace(Identity, Index);
	return Index;
}

FMaterialShaderJob* FMaterialShaderMapRegistry::FindJob(std::size_t JobIndex) noexcept
{
	return (JobIndex < JobList.size()) ? &JobList[JobIndex] : nullptr;
}

const FMaterialShaderJob* FMaterialShaderMapRegistry::FindJob(std::size_t JobIndex) const noexcept
{
	return (JobIndex < JobList.size()) ? &JobList[JobIndex] : nullptr;
}

std::size_t FMaterialShaderMapRegistry::FindJobIndexByIdentity(const FMaterialHash128& Identity) const noexcept
{
	const auto It = JobIndexByIdentity.find(Identity);
	return (It != JobIndexByIdentity.end()) ? It->second : std::numeric_limits<std::size_t>::max();
}

std::uint32_t FMaterialShaderMapRegistry::CountPendingOrCompiling() const noexcept
{
	std::uint32_t Count = 0;
	for (const FMaterialShaderJob& Job : JobList)
	{
		if (Job.State == EMaterialShaderJobState::Pending || Job.State == EMaterialShaderJobState::Compiling)
		{
			++Count;
		}
	}
	return Count;
}

std::uint32_t FMaterialShaderMapRegistry::CountReady() const noexcept
{
	std::uint32_t Count = 0;
	for (const FMaterialShaderJob& Job : JobList)
	{
		if (Job.State == EMaterialShaderJobState::Ready)
		{
			++Count;
		}
	}
	return Count;
}

FRHIPipelineHandle FMaterialShaderMapRegistry::FindGraphicsPipeline(std::size_t JobIndex,
	std::uint64_t SubKey) noexcept
{
	const auto It = GraphicsPipelines.find(JobIndex);
	if (It == GraphicsPipelines.end())
	{
		return {};
	}
	for (const FMaterialPipelineEntry& Entry : It->second)
	{
		if (Entry.SubKey == SubKey)
		{
			++PipelineCacheHits;
			return Entry.Handle;
		}
	}
	return {};
}

bool FMaterialShaderMapRegistry::HasGraphicsPipeline(std::size_t JobIndex,
	std::uint64_t SubKey) const noexcept
{
	const auto It = GraphicsPipelines.find(JobIndex);
	if (It == GraphicsPipelines.end())
	{
		return false;
	}
	for (const FMaterialPipelineEntry& Entry : It->second)
	{
		if (Entry.SubKey == SubKey && Entry.Handle.IsValid())
		{
			return true;
		}
	}
	return false;
}

void FMaterialShaderMapRegistry::StoreGraphicsPipeline(std::size_t JobIndex, std::uint64_t SubKey,
	FRHIPipelineHandle Handle)
{
	if (!Handle.IsValid())
	{
		return;
	}
	auto& List = GraphicsPipelines[JobIndex];
	for (FMaterialPipelineEntry& Entry : List)
	{
		if (Entry.SubKey == SubKey)
		{
			Entry.Handle = Handle;
			return;
		}
	}
	List.push_back(FMaterialPipelineEntry{ SubKey, Handle });
}

FRHIComputePipelineHandle FMaterialShaderMapRegistry::FindComputePipeline(std::size_t JobIndex,
	std::uint64_t SubKey) noexcept
{
	const auto It = ComputePipelines.find(JobIndex);
	if (It == ComputePipelines.end())
	{
		return {};
	}
	for (const FMaterialComputePipelineEntry& Entry : It->second)
	{
		if (Entry.SubKey == SubKey)
		{
			++PipelineCacheHits;
			return Entry.Handle;
		}
	}
	return {};
}

bool FMaterialShaderMapRegistry::HasComputePipeline(std::size_t JobIndex,
	std::uint64_t SubKey) const noexcept
{
	const auto It = ComputePipelines.find(JobIndex);
	if (It == ComputePipelines.end())
	{
		return false;
	}
	for (const FMaterialComputePipelineEntry& Entry : It->second)
	{
		if (Entry.SubKey == SubKey && Entry.Handle.IsValid())
		{
			return true;
		}
	}
	return false;
}

void FMaterialShaderMapRegistry::StoreComputePipeline(std::size_t JobIndex, std::uint64_t SubKey,
	FRHIComputePipelineHandle Handle)
{
	if (!Handle.IsValid())
	{
		return;
	}
	auto& List = ComputePipelines[JobIndex];
	for (FMaterialComputePipelineEntry& Entry : List)
	{
		if (Entry.SubKey == SubKey)
		{
			Entry.Handle = Handle;
			return;
		}
	}
	List.push_back(FMaterialComputePipelineEntry{ SubKey, Handle });
}

FRHIPipelineHandle FMaterialShaderMapRegistry::FindFallbackPipeline(std::uint64_t SubKey) noexcept
{
	for (const FMaterialPipelineEntry& Entry : FallbackPipelines)
	{
		if (Entry.SubKey == SubKey)
		{
			return Entry.Handle;
		}
	}
	return {};
}

void FMaterialShaderMapRegistry::StoreFallbackPipeline(std::uint64_t SubKey, FRHIPipelineHandle Handle)
{
	if (!Handle.IsValid())
	{
		return;
	}
	for (FMaterialPipelineEntry& Entry : FallbackPipelines)
	{
		if (Entry.SubKey == SubKey)
		{
			Entry.Handle = Handle;
			return;
		}
	}
	FallbackPipelines.push_back(FMaterialPipelineEntry{ SubKey, Handle });
}

std::size_t FMaterialShaderMapRegistry::GetGraphicsPipelineCount() const noexcept
{
	std::size_t Total = 0;
	for (const auto& Pair : GraphicsPipelines)
	{
		Total += Pair.second.size();
	}
	return Total;
}

std::size_t FMaterialShaderMapRegistry::GetComputePipelineCount() const noexcept
{
	std::size_t Total = 0;
	for (const auto& Pair : ComputePipelines)
	{
		Total += Pair.second.size();
	}
	return Total;
}

void FMaterialShaderMapRegistry::RetireJobPipelines(std::size_t JobIndex, IRHI* Rhi,
	FRHIDeferredDestroyQueue* DeferredQueue)
{
	const auto GIt = GraphicsPipelines.find(JobIndex);
	if (GIt != GraphicsPipelines.end())
	{
		if (Rhi != nullptr && Rhi->IsInitialized())
		{
			const std::uint64_t Epoch = Rhi->GetCurrentFrameEpoch();
			for (const FMaterialPipelineEntry& E : GIt->second)
			{
				if (DeferredQueue != nullptr)
				{
					DeferredQueue->EnqueuePipeline(E.Handle, Epoch, *Rhi);
				}
				else
				{
					Rhi->DestroyPipeline(E.Handle);
				}
			}
		}
		GraphicsPipelines.erase(GIt);
	}

	const auto CIt = ComputePipelines.find(JobIndex);
	if (CIt != ComputePipelines.end())
	{
		if (Rhi != nullptr && Rhi->IsInitialized())
		{
			const std::uint64_t Epoch = Rhi->GetCurrentFrameEpoch();
			for (const FMaterialComputePipelineEntry& E : CIt->second)
			{
				if (DeferredQueue != nullptr)
				{
					DeferredQueue->EnqueueComputePipeline(E.Handle, Epoch, *Rhi);
				}
				else
				{
					Rhi->DestroyComputePipeline(E.Handle);
				}
			}
		}
		ComputePipelines.erase(CIt);
	}
}

void FMaterialShaderMapRegistry::ReleaseAllPipelines(IRHI* Rhi)
{
	if (Rhi != nullptr && Rhi->IsInitialized())
	{
		for (auto& Pair : GraphicsPipelines)
		{
			for (const FMaterialPipelineEntry& E : Pair.second)
			{
				Rhi->DestroyPipeline(E.Handle);
			}
		}
		for (auto& Pair : ComputePipelines)
		{
			for (const FMaterialComputePipelineEntry& E : Pair.second)
			{
				Rhi->DestroyComputePipeline(E.Handle);
			}
		}
		for (const FMaterialPipelineEntry& E : FallbackPipelines)
		{
			Rhi->DestroyPipeline(E.Handle);
		}
	}
	GraphicsPipelines.clear();
	ComputePipelines.clear();
	FallbackPipelines.clear();
}

void FMaterialShaderMapRegistry::Reset()
{
	JobList.clear();
	JobIndexByIdentity.clear();
	GraphicsPipelines.clear();
	ComputePipelines.clear();
	FallbackPipelines.clear();
	CompileAttempts   = 0;
	PipelineCacheHits = 0;
}

} // namespace Maho::MaterialDetail
