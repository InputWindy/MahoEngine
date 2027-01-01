// Adapted from InputWindy/Maho2 (73e19235), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Data-driven, TaskGraph-scheduled event channel (`TEventChannel<TEvent>`) replacing
///        synchronous multicast delegates.
///
/// How it keeps module authors 100% free of locks and cross-thread UAF bugs:
///   - Producers declare `TWrite<TEventChannel<FMyEvent>>` and call `Push(Event)`.
///   - Consumers declare `TRead<TEventChannel<FMyEvent>>` and iterate `for (const auto& E : *Channel)`.
///     `FMemoryAccessLedger` automatically schedules all producers before all consumers, and runs
///     all consumer modules (Audio, UI, Telemetry, ...) in parallel across worker cores!
///   - For simultaneous producers use `TParallelEventSink` and drain it into the channel.
///   - Call `Clear()` once per frame (or double-buffer K slots indexed by `Advance().Slot`) so events
///     never accumulate across frames.
#pragma once

#include <Runtime/Async/WorkerPool.h>
#include <Runtime/Async/Owner.h>
#include <string>

#include <cstddef>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace Maho
{

template <typename TEvent>
class TEventChannel
{
public:
	using FEvent = TEvent;

	TEventChannel() = default;

	/// @brief Single-writer append (used inside a `TWrite<TEventChannel<T>>` task). Zero lock overhead.
	void Push(const TEvent& Event)
	{
		Events.push_back(Event);
	}

	void Push(TEvent&& Event)
	{
		Events.push_back(std::move(Event));
	}

	template <typename... TArgs>
	TEvent& Emplace(TArgs&&... Args)
	{
		return Events.emplace_back(std::forward<TArgs>(Args)...);
	}

	/// @brief Clears all events while retaining allocated capacity for next frame.
	void Clear() noexcept
	{
		Events.clear();
	}

	[[nodiscard]] bool                    Empty() const noexcept { return Events.empty(); }
	[[nodiscard]] std::size_t             Size() const noexcept { return Events.size(); }
	[[nodiscard]] std::span<const TEvent> View() const noexcept { return Events; }

	[[nodiscard]] auto begin() const noexcept { return Events.begin(); }
	[[nodiscard]] auto end() const noexcept { return Events.end(); }

	[[nodiscard]] const TEvent& operator[](std::size_t Index) const noexcept { return Events[Index]; }

private:
	std::vector<TEvent> Events;
};

/// @brief Multi-producer event sink for parallel-for workloads (N workers emitting events concurrently).
///
/// Each worker appends into its own private bucket (`Pool.GetCurrentParallelSlot()`), requiring
/// zero cross-worker contention. A subsequent single task with `TRead<TParallelEventSink<T>>` +
/// `TWrite<TEventChannel<T>>` (or calling `FlushTo`) drains all buckets deterministically by bucket index.
template <typename TEvent>
class TParallelEventSink
{
public:
	explicit TParallelEventSink(const FWorkerPool& InPool)
		: Pool(&InPool)
		, Buckets(InPool.GetParallelSlotCount())
	{
	}

	/// @brief Thread-safe append from any worker of `Pool` (or an external thread).
	void PushConcurrent(TEvent Event) const
	{
		const std::size_t Slot = Pool->GetCurrentParallelSlot();
		FBucket& Bucket = Buckets[Slot];
		// The external-thread overflow bucket (last slot) may be hit by >1 external thread; worker
		// slots are 1-to-1 with OS threads, so this lock is uncontended on workers.
		std::lock_guard Lock(Bucket.Mutex);
		Bucket.Items.push_back(std::move(Event));
	}

	/// @brief Drains all buckets into `OutChannel` in deterministic slot order and resets buckets.
	void DrainTo(TEventChannel<TEvent>& OutChannel)
	{
		for (FBucket& Bucket : Buckets)
		{
			std::lock_guard Lock(Bucket.Mutex);
			for (TEvent& Item : Bucket.Items)
			{
				OutChannel.Push(std::move(Item));
			}
			Bucket.Items.clear();
		}
	}

	void Clear()
	{
		for (FBucket& Bucket : Buckets)
		{
			std::lock_guard Lock(Bucket.Mutex);
			Bucket.Items.clear();
		}
	}

private:
	struct alignas(64) FBucket
	{
		mutable std::mutex  Mutex;
		std::vector<TEvent> Items;
	};

	const FWorkerPool*          Pool = nullptr;
	mutable std::vector<FBucket> Buckets;
};

/// @brief Cross-domain thread-safe ownership-transfer mailbox (`TMailbox<T>`).
///
/// Bridges unordered execution domains (`FThreadedServer` <-> `FTaskSystem`, background `FTaskGraph`
/// <-> main `FTaskSystem`, or server <-> server):
///   - Producers from ANY thread call `Push(std::move(Msg))` (supports move-only types like `unique_ptr`).
///   - A single main-frame sync task calls `Drain(Out)` or `DrainTo(TEventChannel<T>&)` via O(1) swap,
///     bringing ownership cleanly under `FMemoryAccessLedger` for the rest of the frame.
template <typename TMessage>
class TMailbox
{
public:
	using FMessage = TMessage;

	// A project member may be constructed before the engine publishes its pool.
	// Bind on first delivery. As in Maho2, message construction/moves under
	// the inbox lock must not call back into the same mailbox.
	explicit TMailbox(std::string_view Module = Detail::AsyncModuleName)
		: Origin(Module), Inbox(std::make_shared<FInbox>()) {}

	TMailbox(const TMailbox&) = delete;
	TMailbox& operator=(const TMailbox&) = delete;

	void Push(TMessage Message)
	{
		std::lock_guard Lock(Inbox->Mutex);
		if (Accepting())
			Inbox->Incoming.push_back(std::move(Message));
	}

	template <typename... TArgs>
	void Emplace(TArgs&&... Args)
	{
		std::lock_guard Lock(Inbox->Mutex);
		if (Accepting())
			Inbox->Incoming.emplace_back(std::forward<TArgs>(Args)...);
	}

	/// @brief Atomically steals all queued messages via O(1) swap (minimal lock hold time).
	void Drain(std::vector<TMessage>& OutMessages)
	{
		std::vector<TMessage> Stolen;
		{
			std::lock_guard Lock(Inbox->Mutex);
			if (Inbox->Incoming.empty())
			{
				return;
			}
			Stolen.swap(Inbox->Incoming);
		}
		if (OutMessages.empty())
		{
			OutMessages = std::move(Stolen);
		}
		else
		{
			OutMessages.reserve(OutMessages.size() + Stolen.size());
			for (TMessage& Msg : Stolen)
			{
				OutMessages.push_back(std::move(Msg));
			}
		}
	}

	/// @brief Drains all queued messages directly into an in-domain `TEventChannel<TMessage>`.
	void DrainTo(TEventChannel<TMessage>& OutChannel)
	{
		std::vector<TMessage> Stolen;
		Drain(Stolen);
		for (TMessage& Msg : Stolen)
		{
			OutChannel.Push(std::move(Msg));
		}
	}

	[[nodiscard]] bool Empty() const
	{
		std::lock_guard Lock(Inbox->Mutex);
		return Inbox->Incoming.empty();
	}

	/// Number waiting at the instant of observation, not a synchronization fence.
	[[nodiscard]] std::size_t Size() const
	{
		std::lock_guard Lock(Inbox->Mutex);
		return Inbox->Incoming.size();
	}

	void Clear() { Inbox->Discard(false); }

private:
	struct FInbox final : Detail::IMailbox
	{
		std::mutex Mutex;
		TServiceLease<IAsyncRuntime> Runtime;
		IAsyncContext* Owner = nullptr;
		bool Closed = false;
		std::vector<TMessage> Incoming;

		void Close() noexcept override { Discard(true); }

		void Discard(bool Closing) noexcept
		{
			std::vector<TMessage> Released;
			std::lock_guard Lock(Mutex);
			Released.swap(Incoming); // release messages outside the lock
			if (Closing)
			{
				Closed = true;
				Owner = nullptr;
				Runtime.Reset();
			}
		}
	};

	bool Accepting()
	{
		if (Inbox->Closed)
			return false;
		if (Inbox->Owner)
			return Inbox->Owner->IsAccepting();
		auto Host = GetService<IAsyncRuntime>();
		if (!Host)
			return true; // ordinary data container outside an engine invocation
		auto* Scope = Origin.empty() ? &Host->Project() : Host->ForModule(Origin);
		if (!Scope || !Scope->RegisterMailbox(Inbox))
			return false;
		Inbox->Runtime = std::move(Host);
		Inbox->Owner = Scope;
		return true;
	}

	const std::string Origin;
	std::shared_ptr<FInbox> Inbox;
};

} // namespace Maho
