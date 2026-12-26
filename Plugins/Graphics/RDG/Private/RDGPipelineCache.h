// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Core/Diagnostics/Fatal.h>

#include <cstdint>
#include <mutex>
#include <utility>

namespace Maho::RDG
{

// The same ownership rules apply to graphics and compute handles. Device calls
// must run without the cache lock, including cleanup of a lost insertion race.
template<class TCache>
[[nodiscard]] auto FindOrCreatePipeline(std::mutex& Mutex, TCache& Cache, std::uint64_t Hash,
	const auto& Desc, const auto& Create, const auto& Destroy) noexcept -> decltype(Create(Desc))
{
	using THandle = decltype(Create(Desc));
	const auto Find = [&]() -> THandle
	{
		const auto [Begin, End] = Cache.equal_range(Hash);
		for (auto It = Begin; It != End; ++It)
		{
			if (It->second.Matches(Desc)) return It->second.Handle;
		}
		return {};
	};

	try
	{
		{
			const std::lock_guard Lock(Mutex);
			if (auto Hit = Find(); Hit.IsValid()) return Hit;
		}

		struct FPending
		{
			THandle Handle;
			decltype(Destroy) Release;
			~FPending() noexcept
			{
				if (!Handle.IsValid()) return;
				try { Release(Handle); }
				catch (...) { ReportError("RDG pipeline rollback failed"); }
			}
		} Pending{Create(Desc), Destroy};
		if (!Pending.Handle.IsValid()) return {};

		// Copy caller-owned bytecode outside the lock. A single emplace publishes
		// both the collision key and the handle, or neither on allocation failure.
		typename TCache::mapped_type Entry(Desc, Pending.Handle);
		const std::lock_guard Lock(Mutex);
		if (auto Hit = Find(); Hit.IsValid()) return Hit;
		Cache.emplace(Hash, std::move(Entry));
		return std::exchange(Pending.Handle, THandle{});
	}
	catch (...)
	{
		return {};
	}
}

// The caller has joined all requests. Extract one node at a time to avoid
// allocating a second table or holding the cache lock across driver calls.
void DrainPipelineCache(std::mutex& Mutex, auto& Cache, const auto& Destroy)
{
	std::unique_lock Lock(Mutex);
	while (!Cache.empty())
	{
		auto Node = Cache.extract(Cache.begin());
		Lock.unlock();
		try { Destroy(Node.mapped().Handle); }
		catch (...) { ReportError("RDG pipeline release failed"); }
		Lock.lock();
	}
}

} // namespace Maho::RDG
