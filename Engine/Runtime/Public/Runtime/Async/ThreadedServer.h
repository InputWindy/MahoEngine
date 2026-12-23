// Adapted from InputWindy/Maho2 (73e19235), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Engine-managed dedicated-thread affinity server (`FThreadedServer`) with private FIFO mailbox,
///        move-only `FTaskCallable`, re-entrant `Invoke<R>()`, and quiescence `Flush()`.
#pragma once

#include <Runtime/Async/Owner.h>
#include <Runtime/Async/UniqueFunction.h>

#include <future>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

namespace Maho
{

class RUNTIME_API FThreadedServer
{
public:
	explicit FThreadedServer(std::string ThreadName = "ThreadedServer",
		std::string_view Module = Detail::AsyncModuleName);
	virtual ~FThreadedServer();

	FThreadedServer(const FThreadedServer&) = delete;
	FThreadedServer& operator=(const FThreadedServer&) = delete;

	bool Initialize();
	virtual void Shutdown();
	[[nodiscard]] bool IsRunning() const noexcept;
	[[nodiscard]] bool IsServerThread() const noexcept;

	/// @brief Enqueues a move-only task for FIFO execution.
	void Post(FTaskCallable Task);
	[[nodiscard]] bool TryPost(FTaskCallable Task);
	[[nodiscard]] bool IsIdle() const noexcept;

	/// @brief Blocks until all tasks posted so far have completed. Re-entrant safe on server thread.
	void Flush();

	/// @brief Re-entrant synchronous marshalling: runs inline if already on server thread,
	///        otherwise posts and waits for the return value. Supports move-only lambdas.
	template <typename TFn>
	auto Invoke(TFn&& Fn) -> std::invoke_result_t<TFn>
	{
		using FResult = std::invoke_result_t<TFn>;
		if (IsServerThread())
		{
			return std::forward<TFn>(Fn)();
		}

		std::promise<FResult> Result;
		auto Future = Result.get_future();
		if (!TryPost([Call = std::forward<TFn>(Fn), Reply = std::move(Result)]() mutable
		{
			try
			{
				if constexpr (std::is_void_v<FResult>)
				{
					Call();
					Reply.set_value();
				}
				else
					Reply.set_value(Call());
			}
			catch (...) { Reply.set_exception(std::current_exception()); }
		}))
			throw std::logic_error("FThreadedServer::Invoke rejected by stopped server");
		return Future.get();
	}

protected:
	[[nodiscard]] virtual bool OnInitialize();
	virtual void OnShutdown();

private:
	struct FImpl;
	FImpl* const Impl;
};

} // namespace Maho
