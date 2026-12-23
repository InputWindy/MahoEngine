// Adapted from InputWindy/Maho2 (73e19235), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#if defined(_MSC_VER)
#  define _CRT_SECURE_NO_WARNINGS // read MAHO_PARALLELISM at startup
#  pragma warning(disable: 4324) // intentional cache-line separation
#endif
#include <Runtime/Async/WorkerPool.h>

#include <Core/Diagnostics/Assertion.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <Runtime/Async/ThreadPool.h>

namespace Maho
{
namespace
{

thread_local const FWorkerPool* GCurrentPool        = nullptr;
thread_local std::int32_t       GCurrentWorkerIndex = -1;
thread_local std::uint32_t      GStealRngState      = 0;

[[nodiscard]] std::uint32_t NextStealRandom() noexcept
{
	std::uint32_t X = GStealRngState;
	if (X == 0)
	{
		const std::size_t Seed = std::hash<std::thread::id>{}(std::this_thread::get_id());
		X = static_cast<std::uint32_t>(Seed ^ (Seed >> 32)) | 1u;
	}
	X ^= X << 13;
	X ^= X >> 17;
	X ^= X << 5;
	GStealRngState = X;
	return X;
}

void ExecuteWorkSafely(const FWorkItem& Item)
{
	try
	{
		Item.Execute(Item.Context);
	}
	catch (const std::exception& Error)
	{
		ReportError(Error.what());
	}
	catch (...)
	{
		ReportError("FWorkerPool: unknown exception escaped work item");
	}
}

} // namespace

struct FWorkerPool::FImpl
{
	struct alignas(64) FWorkerDeque
	{
		std::mutex            Mutex;
		std::deque<FWorkItem> Items;
	};

	std::uint32_t                               NumWorkers = 0;
	std::vector<std::unique_ptr<FWorkerDeque>>  LocalQueues;
	Detail::FThreadPool&                        Pool;
	std::vector<Detail::FThreadPool::FThread>   Workers;

	explicit FImpl(Detail::FThreadPool& InPool) : Pool(InPool) {}

	alignas(64) std::mutex                      GlobalMutex;
	std::deque<FWorkItem>                       GlobalQueue;

	alignas(64) std::atomic<std::int64_t>       QueuedCount{ 0 };
	alignas(64) std::atomic<std::uint32_t>      SleepingCount{ 0 };
	alignas(64) std::atomic<bool>               bStopping{ false };

	std::mutex                                  SleepMutex;
	std::condition_variable                     SleepCv;

	void WakeOneIfSleeping()
	{
		if (SleepingCount.load(std::memory_order_seq_cst) > 0)
		{
			std::lock_guard Lock(SleepMutex);
			SleepCv.notify_one();
		}
	}

	bool PopLocal(std::uint32_t WorkerIdx, FWorkItem& OutItem)
	{
		FWorkerDeque& Q = *LocalQueues[WorkerIdx];
		std::lock_guard Lock(Q.Mutex);
		if (Q.Items.empty())
		{
			return false;
		}
		OutItem = Q.Items.back(); // LIFO for owner (warmest L1/L2 cache)
		Q.Items.pop_back();
		QueuedCount.fetch_sub(1, std::memory_order_acq_rel);
		return true;
	}

	bool PopGlobal(FWorkItem& OutItem)
	{
		std::lock_guard Lock(GlobalMutex);
		if (GlobalQueue.empty())
		{
			return false;
		}
		OutItem = GlobalQueue.front(); // FIFO for fairness on external submissions
		GlobalQueue.pop_front();
		QueuedCount.fetch_sub(1, std::memory_order_acq_rel);
		return true;
	}

	bool StealFromOther(std::int32_t SelfIdx, FWorkItem& OutItem)
	{
		if (NumWorkers == 0)
		{
			return false;
		}
		const std::uint32_t Start = NextStealRandom() % NumWorkers;
		for (std::uint32_t Step = 0; Step < NumWorkers; ++Step)
		{
			const std::uint32_t Victim = (Start + Step) % NumWorkers;
			if (static_cast<std::int32_t>(Victim) == SelfIdx)
			{
				continue;
			}
			FWorkerDeque& Q = *LocalQueues[Victim];
			std::unique_lock Lock(Q.Mutex, std::try_to_lock);
			if (!Lock.owns_lock() || Q.Items.empty())
			{
				continue;
			}
			OutItem = Q.Items.front(); // FIFO steal from opposite end of victim deque
			Q.Items.pop_front();
			QueuedCount.fetch_sub(1, std::memory_order_acq_rel);
			return true;
		}
		return false;
	}

	bool TryAcquireWork(std::int32_t SelfIdx, FWorkItem& OutItem)
	{
		if (SelfIdx >= 0 && PopLocal(static_cast<std::uint32_t>(SelfIdx), OutItem))
		{
			return true;
		}
		if (PopGlobal(OutItem))
		{
			return true;
		}
		return StealFromOther(SelfIdx, OutItem);
	}

	void WorkerLoop(const FWorkerPool* Owner, std::uint32_t WorkerIdx)
	{
		GCurrentPool        = Owner;
		GCurrentWorkerIndex = static_cast<std::int32_t>(WorkerIdx);

		for (;;)
		{
			FWorkItem Item{};
			if (TryAcquireWork(static_cast<std::int32_t>(WorkerIdx), Item))
			{
				ExecuteWorkSafely(Item);
				continue;
			}

			// Brief yield spin before parking to absorb rapid dependency handoffs.
			bool bFoundDuringSpin = false;
			for (int Spin = 0; Spin < 16; ++Spin)
			{
				if (bStopping.load(std::memory_order_acquire))
				{
					break;
				}
				std::this_thread::yield();
				if (TryAcquireWork(static_cast<std::int32_t>(WorkerIdx), Item))
				{
					bFoundDuringSpin = true;
					break;
				}
			}
			if (bFoundDuringSpin)
			{
				ExecuteWorkSafely(Item);
				continue;
			}

			// Dekker-paired sleep check: guarantees zero lost wakeups without a global hot-path lock.
			std::unique_lock Lock(SleepMutex);
			SleepingCount.fetch_add(1, std::memory_order_seq_cst);
			if (QueuedCount.load(std::memory_order_seq_cst) == 0
				&& !bStopping.load(std::memory_order_seq_cst))
			{
				SleepCv.wait(Lock, [this]()
				{
					return bStopping.load(std::memory_order_seq_cst)
						|| QueuedCount.load(std::memory_order_seq_cst) > 0;
				});
			}
			SleepingCount.fetch_sub(1, std::memory_order_seq_cst);

			if (bStopping.load(std::memory_order_acquire)
				&& QueuedCount.load(std::memory_order_acquire) == 0)
			{
				break;
			}
		}

		GCurrentPool        = nullptr;
		GCurrentWorkerIndex = -1;
	}
};

FWorkerPool::FWorkerPool(Detail::FThreadPool& Pool, std::uint32_t InNumWorkers)
	: Impl(std::make_unique<FImpl>(Pool))
{
	std::uint32_t Count = InNumWorkers;
	if (!Count)
	{
		Count = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
		if (const char* Override = std::getenv("MAHO_PARALLELISM"))
		{
			std::uint32_t Requested = 0;
			const char* End = Override + std::char_traits<char>::length(Override);
			const auto Result = std::from_chars(Override, End, Requested);
			if (Result.ec == std::errc{} && Result.ptr == End && Requested > 0 && Requested <= 1024)
				Count = Requested;
		}
	}

	Impl->NumWorkers = Count;
	Impl->LocalQueues.reserve(Count);
	for (std::uint32_t I = 0; I < Count; ++I)
	{
		Impl->LocalQueues.push_back(std::make_unique<FImpl::FWorkerDeque>());
	}

	Impl->Workers.reserve(Count);
	try
	{
		for (std::uint32_t I = 0; I < Count; ++I)
		{
			Impl->Workers.push_back(Pool.Start("MahoWorker-" + std::to_string(I),
				[this, I] { Impl->WorkerLoop(this, I); }));
		}
	}
	catch (...)
	{
		Stop();
		throw;
	}
}

FWorkerPool::~FWorkerPool()
{
	Stop();
}

void FWorkerPool::Stop() noexcept
{
	{
		std::lock_guard Lock(Impl->SleepMutex);
		Impl->bStopping.store(true, std::memory_order_seq_cst);
	}
	Impl->SleepCv.notify_all();
	for (auto Worker : Impl->Workers)
		Impl->Pool.Join(Worker);
}

void FWorkerPool::Enqueue(FWorkItem Item)
{
	if (!Item.IsValid())
	{
		return;
	}

	if (GCurrentPool == this && GCurrentWorkerIndex >= 0)
	{
		FImpl::FWorkerDeque& Q = *Impl->LocalQueues[static_cast<std::size_t>(GCurrentWorkerIndex)];
		{
			std::lock_guard Lock(Q.Mutex);
			Q.Items.push_back(Item);
			Impl->QueuedCount.fetch_add(1, std::memory_order_seq_cst);
		}
		Impl->WakeOneIfSleeping();
		return;
	}

	{
		std::lock_guard Lock(Impl->GlobalMutex);
		Impl->GlobalQueue.push_back(Item);
		Impl->QueuedCount.fetch_add(1, std::memory_order_seq_cst);
	}
	Impl->WakeOneIfSleeping();
}

bool FWorkerPool::TryHelpOne(const void* Graph)
{
	// Waiting for the project must never execute a plugin callback that may
	// depend on the host reaching that plugin's later stop phase.
	if (!Graph || Impl->QueuedCount.load(std::memory_order_acquire) == 0)
		return false;
	auto Help = [&](std::mutex& Mutex, std::deque<FWorkItem>& Queue)
	{
		std::unique_lock Lock(Mutex, std::try_to_lock);
		if (!Lock)
			return false;
		auto It = std::find_if(Queue.begin(), Queue.end(),
			[Graph](const FWorkItem& Item) { return Item.Graph == Graph; });
		if (It == Queue.end())
			return false;
		const FWorkItem Item = *It;
		Queue.erase(It);
		Impl->QueuedCount.fetch_sub(1, std::memory_order_acq_rel);
		Lock.unlock();
		ExecuteWorkSafely(Item);
		return true;
	};
	if (Help(Impl->GlobalMutex, Impl->GlobalQueue))
		return true;
	for (const auto& Queue : Impl->LocalQueues)
		if (Help(Queue->Mutex, Queue->Items))
			return true;
	return false;
}

std::uint32_t FWorkerPool::GetWorkerCount() const noexcept
{
	return Impl->NumWorkers;
}

std::int32_t FWorkerPool::GetCurrentWorkerIndex() const noexcept
{
	return (GCurrentPool == this) ? GCurrentWorkerIndex : -1;
}

std::int64_t FWorkerPool::GetApproxQueuedCount() const noexcept
{
	return Impl->QueuedCount.load(std::memory_order_relaxed);
}

} // namespace Maho
