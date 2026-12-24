// Adapted from InputWindy/Maho2 (73e19235), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <Runtime/Async/ThreadedServer.h>

#include <Core/Diagnostics/Assertion.h>
#include <Runtime/Async/TaskTrace.h>

#include <atomic>
#include <condition_variable>
#include <list>
#include <mutex>
#include <thread>
#include <utility>

#include <Runtime/Async/ThreadPool.h>

namespace Maho
{
struct FThreadedServer::FImpl
{
	FImpl(std::string InName, std::string_view InModule)
		: Name(std::move(InName)), Module(InModule)
	{
	}

	std::string               Name;
	std::string               Module;
	TServiceLease<IAsyncRuntime> Runtime;
	IAsyncContext*            Owner = nullptr;
	Detail::FThreadPool::FThread Thread;
	std::thread::id           ThreadId{};
	mutable std::mutex        Mutex;
	std::condition_variable   WorkCv;
	std::condition_variable   DrainCv;
	std::list<FTaskCallable>  Queue;
	// Some standard libraries allocate a sentinel for an empty list.
	// Construct it before starting the thread, where errors can propagate.
	std::list<FTaskCallable>  Current;
	std::uint64_t             Pending   = 0;
	bool                      bStopping = false;
	std::atomic<bool>         bRunning{ false };

	void RunLoop()
	{
		{
			std::lock_guard Lock(Mutex);
			ThreadId = std::this_thread::get_id();
		}

		for (;;)
		{
			{
				std::unique_lock Lock(Mutex);
				WorkCv.wait(Lock, [this]() { return bStopping || !Queue.empty(); });
				if (Queue.empty())
				{
					if (bStopping)
					{
						ThreadId = std::thread::id{};
						return;
					}
					continue;
				}
				Current.splice(Current.end(), Queue, Queue.begin());
			}

			auto& Task = Current.front();
#if MAHO_WITH_TRACE
			FTaskTrace& Trace   = GetTaskTrace();
			const bool bTraceOn = Trace.HasServerTaskObserver();
			const std::int64_t StartUs = bTraceOn ? FTaskTrace::NowMicros() : 0;
#endif
			try
			{
				if (Task)
				{
					Task();
				}
			}
			catch (const std::exception& Error)
			{
				ReportError(Error.what());
			}
			catch (...)
			{
				ReportError("FThreadedServer: unknown exception escaped task");
			}

			// Destroy captured objects BEFORE signalling Flush() waiters so resources can be freed safely.
			Current.clear();

#if MAHO_WITH_TRACE
			if (bTraceOn)
			{
				const std::int64_t EndUs = FTaskTrace::NowMicros();
				Trace.NotifyServerTaskExecution(Name, StartUs, EndUs - StartUs);
			}
#endif

			{
				std::lock_guard Lock(Mutex);
				--Pending;
				Owner->EndPost();
				if (Pending == 0)
				{
					DrainCv.notify_all();
				}
			}
		}
	}
};

FThreadedServer::FThreadedServer(std::string ThreadName, std::string_view Module)
	: Impl(new FImpl(std::move(ThreadName), Module))
{
}

FThreadedServer::~FThreadedServer()
{
	Shutdown();
	delete Impl;
}

bool FThreadedServer::Initialize()
{
	if (Impl->bRunning.load(std::memory_order_acquire))
	{
		return true;
	}
	auto Runtime = GetService<IAsyncRuntime>();
	if (!Runtime)
		return false;
	auto* Owner = Impl->Module.empty() ? &Runtime->Project() : Runtime->ForModule(Impl->Module);
	if (!Owner || !Owner->IsAccepting() || !OnInitialize())
		return false;
	Impl->Runtime = std::move(Runtime);
	Impl->Owner = Owner;
	{
		std::lock_guard Lock(Impl->Mutex);
		Impl->bStopping = false;
	}
	try
	{
		Impl->Thread = Owner->Threads().Start(Impl->Name, [State = Impl] { State->RunLoop(); });
	}
	catch (...)
	{
		Impl->Owner = nullptr;
		Impl->Runtime.Reset();
		OnShutdown();
		throw;
	}
	Impl->bRunning.store(true, std::memory_order_release);
	return true;
}

void FThreadedServer::Shutdown()
{
	if (!IsRunning())
		return;
	MAHO_VERIFY(!IsServerThread());
	// Seal before draining, so a racing Invoke either runs or fails immediately.
	{
		std::lock_guard Lock(Impl->Mutex);
		Impl->bStopping = true;
	}
	Impl->WorkCv.notify_all();
	Impl->Owner->Threads().Join(Impl->Thread);
	Impl->bRunning.store(false, std::memory_order_release);
	Impl->Owner = nullptr;
	Impl->Runtime.Reset();
	OnShutdown();
}

bool FThreadedServer::IsRunning() const noexcept
{
	return Impl->bRunning.load(std::memory_order_acquire);
}

bool FThreadedServer::IsServerThread() const noexcept
{
	if (!Impl->bRunning.load(std::memory_order_acquire))
	{
		return false;
	}
	std::lock_guard Lock(Impl->Mutex);
	return Impl->ThreadId != std::thread::id{} && Impl->ThreadId == std::this_thread::get_id();
}

void FThreadedServer::Post(FTaskCallable Task)
{
	if (!TryPost(std::move(Task)))
		ReportError("FThreadedServer::Post rejected by stopped server");
}

bool FThreadedServer::TryPost(FTaskCallable Task)
{
	if (!IsRunning())
		return false;
	// Moving an inline callable can execute its move constructor and destructor.
	// Splice a prepared node so neither operation runs under the server mutex.
	std::list<FTaskCallable> Ready;
	Ready.push_back(std::move(Task));
	{
		std::lock_guard Lock(Impl->Mutex);
		if (!IsRunning() || Impl->bStopping || !Impl->Owner->BeginPost())
			return false;
		Impl->Queue.splice(Impl->Queue.end(), Ready);
		++Impl->Pending;
	}
	Impl->WorkCv.notify_one();
	return true;
}

bool FThreadedServer::IsIdle() const noexcept
{
	std::unique_lock Lock(Impl->Mutex, std::try_to_lock);
	return Lock && Impl->Pending == 0;
}

void FThreadedServer::Flush()
{
	if (!Impl->bRunning.load(std::memory_order_acquire) || IsServerThread())
	{
		return;
	}
	std::unique_lock Lock(Impl->Mutex);
	Impl->DrainCv.wait(Lock, [this]() { return Impl->Pending == 0; });
}

bool FThreadedServer::OnInitialize()
{
	return true;
}

void FThreadedServer::OnShutdown()
{
}

} // namespace Maho
