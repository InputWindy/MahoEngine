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
	FMaterialPassBindingLayout&& Bindings, std::vector<EShaderStageType> RequiredStages,
	std::vector<std::pair<std::string, std::int32_t>> StaticSwitches,
	std::string DebugName)
{
	const FMaterialHash128 Identity = Key.ComputeIdentity();
	const auto             Found    = JobIndexByIdentity.find(Identity);
	if (Found != JobIndexByIdentity.end())
	{
		return Found->second;
	}

	const std::size_t Index = NextJobIndex++;
	FMaterialShaderJob Job{};
	Job.Key               = Key;
	Job.Identity          = Identity;
	Job.VertexFactoryName = std::move(VertexFactoryName);
	Job.PassName          = std::move(PassName);
	Job.DebugName         = std::move(DebugName);
	Job.Bindings          = std::move(Bindings);
	Job.RequiredStages    = std::move(RequiredStages);
	Job.StaticSwitches    = std::move(StaticSwitches);
	Job.State             = EMaterialShaderJobState::Pending;

	const auto Entry = JobList.emplace(Index, std::move(Job)).first;
	try
	{
		JobIndexByIdentity.emplace(Identity, Index);
	}
	catch (...)
	{
		JobList.erase(Entry);
		throw;
	}
	return Index;
}

FMaterialShaderJob* FMaterialShaderMapRegistry::FindJob(std::size_t JobIndex) noexcept
{
	const auto It = JobList.find(JobIndex);
	return It == JobList.end() ? nullptr : &It->second;
}

const FMaterialShaderJob* FMaterialShaderMapRegistry::FindJob(std::size_t JobIndex) const noexcept
{
	const auto It = JobList.find(JobIndex);
	return It == JobList.end() ? nullptr : &It->second;
}

void FMaterialShaderMapRegistry::Retain(std::size_t Index)
{
	++JobList.at(Index).Uses;
}

bool FMaterialShaderMapRegistry::Release(std::size_t Index, IRHI* Rhi, FRHIDeferredDestroyQueue& Deferred)
{
	auto It = JobList.find(Index);
	if (It == JobList.end() || It->second.Uses == 0) return false;
	if (It->second.Uses > 1)
	{
		--It->second.Uses;
		return false;
	}
	// Preserve the last use and both lookups if queue preparation fails.
	RetireJobPipelines(Index, Rhi, &Deferred);
	JobIndexByIdentity.erase(It->second.Identity);
	JobList.erase(It);
	return true;
}

std::uint32_t FMaterialShaderMapRegistry::CountPendingOrCompiling() const noexcept
{
	std::uint32_t Count = 0;
	for (const auto& [Index, Job] : JobList)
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
	for (const auto& [Index, Job] : JobList)
	{
		if (Job.State == EMaterialShaderJobState::Ready)
		{
			++Count;
		}
	}
	return Count;
}

FRHIPipelineHandle FMaterialShaderMapRegistry::FindGraphicsPipeline(std::size_t JobIndex,
	std::uint64_t SubKey, bool bFallback) noexcept
{
	const auto It = GraphicsPipelines.find(JobIndex);
	if (It == GraphicsPipelines.end())
	{
		return {};
	}
	for (const FMaterialPipelineEntry& Entry : It->second)
	{
		if (Entry.SubKey == SubKey && Entry.bFallback == bFallback)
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
		if (Entry.SubKey == SubKey && !Entry.bFallback && Entry.Handle.IsValid())
		{
			return true;
		}
	}
	return false;
}

void FMaterialShaderMapRegistry::StoreGraphicsPipeline(std::size_t JobIndex, std::uint64_t SubKey,
	FRHIPipelineHandle Handle, FRHIDeferredDestroyQueue& Deferred, const IRHI& Rhi, bool bFallback)
{
	if (!Handle.IsValid()) return;

	// A placeholder shares its job's lifetime, but must never satisfy a ready lookup.
	// On promotion the old handle can still be referenced by an in-flight draw.
	auto& List = GraphicsPipelines[JobIndex];
	for (FMaterialPipelineEntry& Entry : List)
	{
		if (Entry.SubKey == SubKey)
		{
			if (Entry.Handle != Handle) Deferred.EnqueuePipeline(Entry.Handle, Rhi.GetCurrentFrameEpoch(), Rhi);
			Entry = { SubKey, Handle, bFallback };
			return;
		}
	}
	List.push_back({ SubKey, Handle, bFallback });
	++CachedPipelineCount;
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
	++CachedPipelineCount;
}

std::size_t FMaterialShaderMapRegistry::GetGraphicsPipelineCount() const noexcept
{
	std::size_t Total = 0;
	for (const auto& Pair : GraphicsPipelines)
	{
		for (const auto& Entry : Pair.second) Total += !Entry.bFallback;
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

void FMaterialShaderMapRegistry::ReserveRetirements(FRHIDeferredDestroyQueue& Deferred) const
{
	Deferred.ReserveAdditional(CachedPipelineCount);
}

void FMaterialShaderMapRegistry::RetireJobPipelines(std::size_t JobIndex, IRHI* Rhi,
	FRHIDeferredDestroyQueue* DeferredQueue)
{
	const auto GIt = GraphicsPipelines.find(JobIndex);
	const auto CIt = ComputePipelines.find(JobIndex);
	const auto Count = (GIt == GraphicsPipelines.end() ? 0u : GIt->second.size())
		+ (CIt == ComputePipelines.end() ? 0u : CIt->second.size());
	const bool bLive = Count && Rhi && Rhi->IsInitialized();
	if (bLive && DeferredQueue) DeferredQueue->ReserveAdditional(Count);
	const auto Epoch = bLive && DeferredQueue ? Rhi->GetCurrentFrameEpoch() : 0;
	if (GIt != GraphicsPipelines.end())
	{
		if (bLive)
		{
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

	if (CIt != ComputePipelines.end())
	{
		if (bLive)
		{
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
	CachedPipelineCount -= Count;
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
	}
	GraphicsPipelines.clear();
	ComputePipelines.clear();
	CachedPipelineCount = 0;
}

void FMaterialShaderMapRegistry::Reset()
{
	JobList.clear();
	JobIndexByIdentity.clear();
	GraphicsPipelines.clear();
	ComputePipelines.clear();
	CachedPipelineCount = 0;
	CompileAttempts   = 0;
	PipelineCacheHits = 0;
}

} // namespace Maho::MaterialDetail
