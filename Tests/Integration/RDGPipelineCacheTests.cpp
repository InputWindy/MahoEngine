// Copyright (c) 2026 Maho Engine contributors.
#include "RDGPipelineCache.h"
#include <RHI/IRHI.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <memory_resource>
#include <new>
#include <unordered_map>
#include <vector>

namespace
{
using namespace Maho;
using RDG::FindOrCreatePipeline;

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "RDG PSO cache line %d: %s\n", __LINE__, #Expr); return false; } } while (false)

// Permit any implementation-specific allocations made by the empty table,
// then fail precisely when publication tries to allocate a node.
struct FTableMemory final : std::pmr::memory_resource
{
	bool Fail = false;
	void* do_allocate(std::size_t Size, std::size_t Align) override
	{
		if (Fail) throw std::bad_alloc{};
		return std::pmr::new_delete_resource()->allocate(Size, Align);
	}
	void do_deallocate(void* Ptr, std::size_t Size, std::size_t Align) override
	{
		std::pmr::new_delete_resource()->deallocate(Ptr, Size, Align);
	}
	bool do_is_equal(const std::pmr::memory_resource& Other) const noexcept override { return this == &Other; }
};

struct FRequest
{
	std::uint32_t Word;
	std::pmr::memory_resource* Memory = std::pmr::new_delete_resource();
};

template<class THandle>
struct TEntry
{
	std::pmr::vector<std::uint32_t> Shader;
	THandle Handle;
	TEntry(const FRequest& Desc, THandle InHandle)
		: Shader(1, Desc.Word, Desc.Memory), Handle(InHandle) {}
	bool Matches(const FRequest& Desc) const noexcept { return Shader.front() == Desc.Word; }
};

template<class THandle>
bool CheckCache()
{
	std::mutex Mutex;
	FTableMemory TableMemory;
	std::pmr::unordered_multimap<std::uint64_t, TEntry<THandle>> Cache(&TableMemory);
	constexpr std::uint64_t Hash = 17; // Force real hash collisions between distinct entries.
	std::uint32_t Created = 0;
	std::array<int, 8> Releases{};
	const auto Create = [&](const FRequest&) { return THandle{ ++Created, 1 }; };
	const auto Destroy = [&](THandle H) { ++Releases.at(H.Index); };
	const auto Get = [&](FRequest Desc) { return FindOrCreatePipeline(Mutex, Cache, Hash, Desc, Create, Destroy); };

	const auto Reject = [](const FRequest&) { return THandle{}; };
	const auto Throw = [](const FRequest&) -> THandle { throw std::bad_alloc{}; };
	CHECK(!FindOrCreatePipeline(Mutex, Cache, Hash, FRequest{ 1 }, Reject, Destroy).IsValid());
	CHECK(!FindOrCreatePipeline(Mutex, Cache, Hash, FRequest{ 1 }, Throw, Destroy).IsValid());
	CHECK(Cache.empty() && Releases[0] == 0);

	CHECK(!Get({ 1, std::pmr::null_memory_resource() }).IsValid());
	CHECK(Cache.empty() && Created == 1 && Releases[1] == 1);
	TableMemory.Fail = true;
	CHECK(!Get({ 1 }).IsValid());
	CHECK(Cache.empty() && Created == 2 && Releases[2] == 1);
	TableMemory.Fail = false;
	const auto First = Get({ 1 });
	CHECK(First.IsValid() && First.Index == 3 && Cache.size() == 1);

	// Deterministically place a competing publish between lookup and creation.
	// A backend call under the cache lock would deadlock this test.
	THandle Winner{};
	const auto Race = [&](const FRequest& D)
	{
		Winner = Get(D);
		return Create(D);
	};
	const auto Published = FindOrCreatePipeline(Mutex, Cache, Hash, FRequest{ 2 }, Race, Destroy);
	CHECK(Published == Winner);
	CHECK(Winner.IsValid() && Winner.Index == 4 && Created == 5 && Releases[5] == 1 && Cache.size() == 2);

	TableMemory.Fail = true;
	for (int I = 0; I < 10000; ++I)
	{
		CHECK(Get({ 1, std::pmr::null_memory_resource() }) == First);
		CHECK(Get({ 2, std::pmr::null_memory_resource() }) == Winner);
	}
	CHECK(Created == 5 && Releases[3] == 0 && Releases[4] == 0);
	RDG::DrainPipelineCache(Mutex, Cache, Destroy);
	CHECK(Cache.empty());
	for (std::uint32_t I = 1; I <= Created; ++I) CHECK(Releases[I] == 1);
	return true;
}
} // namespace

int main()
{
	return CheckCache<Maho::FRHIPipelineHandle>() && CheckCache<Maho::FRHIComputePipelineHandle>() ? 0 : 1;
}
