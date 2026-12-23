// Adapted from InputWindy/Maho2 (73e19235), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief High-throughput work-stealing CPU worker pool (`FWorkerPool`).
///
/// Key design choices:
///   - POD work items tagged by graph for isolated work-helping across owners.
///   - Sharded per-worker LIFO/FIFO deques (no global mutex contention between workers).
///   - `TryHelpOne()` allows waiting threads (`FTaskGraph::Wait`) to execute ready work instead of
///     blocking idly, preventing pool starvation on nested waits.
///   - Exposes `GetCurrentWorkerIndex()` / `GetWorkerCount()` for lock-free per-worker data
///     structures such as `TParallelEventSink<T>::PushConcurrent()`.
///   - The engine thread pool owns both worker and dedicated thread resources.
#pragma once

#include <RuntimeExport.h>

#include <cstddef>
#include <cstdint>
#include <memory>

namespace Maho
{

/// @brief Work unit dispatched through the shared pool.
struct FWorkItem
{
	void (*Execute)(void*) = nullptr;
	void*  Context         = nullptr;
	const void* Graph      = nullptr;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Execute != nullptr; }
};

namespace Detail { class FThreadPool; }

class FWorkerPool
{
public:
	FWorkerPool(const FWorkerPool&) = delete;
	FWorkerPool& operator=(const FWorkerPool&) = delete;

	/// @brief Pushes to local LIFO deque when called from a worker
	///        of this pool, or to the external injection queue from outside threads.
	RUNTIME_API void Enqueue(FWorkItem Item);

	/// @brief Attempts to pop (or steal) and execute ONE ready work item on the calling thread.
	/// @return True if an item was executed, false if no work was immediately available.
	RUNTIME_API bool TryHelpOne(const void* Graph);

	/// @brief Number of worker threads owned by this pool.
	[[nodiscard]] RUNTIME_API std::uint32_t GetWorkerCount() const noexcept;

	/// @brief Zero-based index of the calling worker within THIS pool, or `-1` if called from an
	///        external thread or a different pool.
	[[nodiscard]] RUNTIME_API std::int32_t GetCurrentWorkerIndex() const noexcept;

	/// @brief Maximum concurrent slots (`GetWorkerCount() + 1`, where the last slot is reserved for
	///        non-worker threads). Useful for sizing per-worker thread-local buckets.
	[[nodiscard]] std::size_t GetParallelSlotCount() const noexcept
	{
		return static_cast<std::size_t>(GetWorkerCount()) + 1u;
	}

	/// @brief Returns `[0, GetWorkerCount())` for a worker of this pool, or `GetWorkerCount()` for
	///        any external thread.
	[[nodiscard]] std::size_t GetCurrentParallelSlot() const noexcept
	{
		const std::int32_t Idx = GetCurrentWorkerIndex();
		return (Idx >= 0) ? static_cast<std::size_t>(Idx) : static_cast<std::size_t>(GetWorkerCount());
	}

	/// @brief Approximate number of queued (not yet popped) work items.
	[[nodiscard]] RUNTIME_API std::int64_t GetApproxQueuedCount() const noexcept;

private:
	friend class Detail::FThreadPool;
	FWorkerPool(Detail::FThreadPool& Pool, std::uint32_t NumWorkers);
	~FWorkerPool();
	void Stop() noexcept;
	struct FImpl;
	std::unique_ptr<FImpl> Impl;
};

} // namespace Maho
