// Adapted from InputWindy/Maho2 (73e19235), Engine/Core/Private/Task/TaskTrace.cpp.
// Copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
#include <Runtime/Async/TaskTrace.h>
#include <Core/Diagnostics/Fatal.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <vector>

namespace Maho
{
namespace
{

const auto GTraceEpoch = std::chrono::steady_clock::now();

#if MAHO_WITH_TRACE
[[nodiscard]] std::uint64_t PackHandle(FTaskHandle Handle) noexcept
{
	return (static_cast<std::uint64_t>(Handle.Generation) << 32) | static_cast<std::uint64_t>(Handle.Index);
}
#endif

[[nodiscard]] std::string EscapeJson(std::string_view Input)
{
	std::string Out;
	Out.reserve(Input.size());
	for (char Ch : Input)
	{
		if (Ch == '"' || Ch == '\\')
		{
			Out.push_back('\\');
			Out.push_back(Ch);
		}
		else if (Ch == '\n')
		{
			Out += "\\n";
		}
		else if (static_cast<unsigned char>(Ch) >= 0x20)
		{
			Out.push_back(Ch);
		}
	}
	return Out;
}

} // namespace

struct FTaskTrace::FImpl
{
	struct FNodeEntry
	{
		std::uint64_t Graph    = 0;
		std::uint64_t PackedId = 0;
		std::uint64_t Frame    = 0;
		std::string   Name;
	};

	struct FEdgeEntry
	{
		std::uint64_t Graph  = 0;
		std::uint64_t FromId = 0;
		std::uint64_t ToId   = 0;
	};

	struct FSpanEntry
	{
		std::uint64_t PackedId   = 0;
		std::string   Name;
		std::uint32_t ThreadSlot = 0;
		std::int64_t  StartUs    = 0;
		std::int64_t  DurationUs = 0;
	};

	std::atomic<bool>       bEnabled{ false };
	std::atomic<bool>       bHasTaskObserver{ false };
	std::atomic<bool>       bHasServerObserver{ false };
	mutable std::shared_mutex ObserverMutex;
	FTaskSubmitObserverFn   SubmitObserver   = nullptr;
	FTaskExecObserverFn     ExecObserver     = nullptr;
	void*                   TaskObserverUser = nullptr;
	FServerTaskObserverFn   ServerObserver   = nullptr;
	void*                   ServerObserverUser = nullptr;
	mutable std::mutex      Mutex;
	std::vector<FNodeEntry> Nodes;
	std::vector<FEdgeEntry> Edges;
	std::vector<FSpanEntry> Spans;
};

FTaskTrace::FTaskTrace()
	: Impl(std::make_unique<FImpl>())
{
}

FTaskTrace::~FTaskTrace() = default;

void FTaskTrace::SetEnabled(bool bInEnabled) noexcept
{
#if MAHO_WITH_TRACE
	Impl->bEnabled.store(bInEnabled, std::memory_order_release);
#else
	(void)bInEnabled;
#endif
}

bool FTaskTrace::IsEnabled() const noexcept
{
#if MAHO_WITH_TRACE
	return Impl->bEnabled.load(std::memory_order_acquire);
#else
	return false;
#endif
}

void FTaskTrace::Clear()
{
	std::lock_guard Lock(Impl->Mutex);
	Impl->Nodes.clear();
	Impl->Edges.clear();
	Impl->Spans.clear();
}

void FTaskTrace::RecordSubmit(FTaskHandle Handle, std::uint64_t Frame, std::string_view Name,
	const FTaskHandle* Predecessors, std::size_t PredCount)
{
	RecordGraphSubmit(0, Handle, Frame, Name, Predecessors, PredCount);
}

void FTaskTrace::RecordGraphSubmit(std::uint64_t Graph, FTaskHandle Handle, std::uint64_t Frame,
	std::string_view Name, const FTaskHandle* Predecessors, std::size_t PredCount)
{
#if MAHO_WITH_TRACE
	if (!Handle.IsValid())
	{
		return;
	}
	if (Impl->bEnabled.load(std::memory_order_acquire))
	{
		const std::uint64_t ToId = PackHandle(Handle);
		std::lock_guard Lock(Impl->Mutex);
		Impl->Nodes.push_back(FImpl::FNodeEntry{ Graph, ToId, Frame, Name.empty() ? std::string("(unnamed)") : std::string(Name) });
		if (Predecessors != nullptr)
		{
			for (std::size_t I = 0; I < PredCount; ++I)
			{
				if (Predecessors[I].IsValid())
				{
					Impl->Edges.push_back(FImpl::FEdgeEntry{ Graph, PackHandle(Predecessors[I]), ToId });
				}
			}
		}
	}
	if (Impl->bHasTaskObserver.load(std::memory_order_acquire))
	{
		std::shared_lock Lock(Impl->ObserverMutex);
		if (Impl->SubmitObserver != nullptr)
		{
			Impl->SubmitObserver(Impl->TaskObserverUser, Graph, Handle, Frame, Name, Predecessors, PredCount);
		}
	}
#else
	(void)Graph;
	(void)Handle;
	(void)Frame;
	(void)Name;
	(void)Predecessors;
	(void)PredCount;
#endif
}

void FTaskTrace::RecordExecution(FTaskHandle Handle, std::string_view Name, std::uint32_t ThreadSlot,
	std::int64_t StartUs, std::int64_t DurationUs)
{
	RecordGraphExecution(0, Handle, Name, ThreadSlot, StartUs, DurationUs);
}

void FTaskTrace::RecordGraphExecution(std::uint64_t Graph, FTaskHandle Handle, std::string_view Name,
	std::uint32_t ThreadSlot, std::int64_t StartUs, std::int64_t DurationUs)
{
#if MAHO_WITH_TRACE
	if (Impl->bEnabled.load(std::memory_order_acquire))
	{
		std::lock_guard Lock(Impl->Mutex);
		Impl->Spans.push_back(FImpl::FSpanEntry{
			PackHandle(Handle),
			Name.empty() ? std::string("(unnamed)") : std::string(Name),
			ThreadSlot,
			StartUs,
			DurationUs
		});
	}
	if (Impl->bHasTaskObserver.load(std::memory_order_acquire))
	{
		std::shared_lock Lock(Impl->ObserverMutex);
		if (Impl->ExecObserver != nullptr)
		{
			Impl->ExecObserver(Impl->TaskObserverUser, Graph, Handle, Name, ThreadSlot, StartUs, DurationUs);
		}
	}
#else
	(void)Graph;
	(void)Handle;
	(void)Name;
	(void)ThreadSlot;
	(void)StartUs;
	(void)DurationUs;
#endif
}

void FTaskTrace::SetServerTaskObserver(FServerTaskObserverFn Callback, void* UserData) noexcept
{
#if MAHO_WITH_TRACE
	std::unique_lock Lock(Impl->ObserverMutex);
	Impl->ServerObserver     = Callback;
	Impl->ServerObserverUser = UserData;
	Impl->bHasServerObserver.store(Callback != nullptr, std::memory_order_release);
#else
	(void)Callback;
	(void)UserData;
#endif
}

void FTaskTrace::SetTaskObservers(FTaskSubmitObserverFn SubmitCallback,
	FTaskExecObserverFn ExecCallback, void* UserData) noexcept
{
#if MAHO_WITH_TRACE
	std::unique_lock Lock(Impl->ObserverMutex);
	Impl->SubmitObserver   = SubmitCallback;
	Impl->ExecObserver     = ExecCallback;
	Impl->TaskObserverUser = UserData;
	Impl->bHasTaskObserver.store(SubmitCallback != nullptr || ExecCallback != nullptr, std::memory_order_release);
#else
	(void)SubmitCallback;
	(void)ExecCallback;
	(void)UserData;
#endif
}

bool FTaskTrace::IsCapturingTasks() const noexcept
{
#if MAHO_WITH_TRACE
	return Impl->bEnabled.load(std::memory_order_acquire)
		|| Impl->bHasTaskObserver.load(std::memory_order_acquire);
#else
	return false;
#endif
}

bool FTaskTrace::HasServerTaskObserver() const noexcept
{
#if MAHO_WITH_TRACE
	return Impl->bHasServerObserver.load(std::memory_order_acquire);
#else
	return false;
#endif
}

void FTaskTrace::NotifyServerTaskExecution(std::string_view ServerName,
	std::int64_t StartUs, std::int64_t DurationUs) noexcept
{
#if MAHO_WITH_TRACE
	if (!Impl->bHasServerObserver.load(std::memory_order_acquire))
	{
		return;
	}
	std::shared_lock Lock(Impl->ObserverMutex);
	if (Impl->ServerObserver != nullptr)
	{
		Impl->ServerObserver(Impl->ServerObserverUser, ServerName, StartUs, DurationUs);
	}
#else
	(void)ServerName;
	(void)StartUs;
	(void)DurationUs;
#endif
}

std::string FTaskTrace::ExportChromeTraceJson() const
{
	std::lock_guard Lock(Impl->Mutex);
	std::ostringstream Out;
	Out << "{\"traceEvents\":[\n";
	for (std::size_t I = 0; I < Impl->Spans.size(); ++I)
	{
		const auto& Span = Impl->Spans[I];
		Out << "  {\"name\":\"" << EscapeJson(Span.Name)
			<< "\",\"cat\":\"task\",\"ph\":\"X\",\"pid\":1,\"tid\":" << Span.ThreadSlot
			<< ",\"ts\":" << Span.StartUs
			<< ",\"dur\":" << Span.DurationUs << "}";
		if (I + 1 < Impl->Spans.size())
		{
			Out << ',';
		}
		Out << '\n';
	}
	Out << "]}\n";
	return Out.str();
}

std::string FTaskTrace::ExportGraphvizDot() const
{
	std::lock_guard Lock(Impl->Mutex);
	std::ostringstream Out;
	Out << "digraph MahoTaskGraph {\n";
	Out << "  rankdir=LR;\n";
	for (const auto& Node : Impl->Nodes)
	{
		Out << "  g" << Node.Graph << "_n" << Node.PackedId << " [label=\"" << EscapeJson(Node.Name)
			<< "\\nF" << Node.Frame << "\"];\n";
	}
	for (const auto& Edge : Impl->Edges)
	{
		Out << "  g" << Edge.Graph << "_n" << Edge.FromId
			<< " -> g" << Edge.Graph << "_n" << Edge.ToId << ";\n";
	}
	Out << "}\n";
	return Out.str();
}

bool FTaskTrace::WriteChromeTraceFile(std::string_view FilePath) const
{
	std::ofstream Out{ std::string(FilePath) };
	if (!Out)
	{
		return false;
	}
	Out << ExportChromeTraceJson();
	return Out.good();
}

bool FTaskTrace::WriteGraphvizDotFile(std::string_view FilePath) const
{
	std::ofstream Out{ std::string(FilePath) };
	if (!Out)
	{
		return false;
	}
	Out << ExportGraphvizDot();
	return Out.good();
}

std::size_t FTaskTrace::RecordedEventCount() const noexcept
{
	std::lock_guard Lock(Impl->Mutex);
	return Impl->Spans.size();
}

std::size_t FTaskTrace::RecordedEdgeCount() const noexcept
{
	std::lock_guard Lock(Impl->Mutex);
	return Impl->Edges.size();
}

std::int64_t FTaskTrace::NowMicros() noexcept
{
	const auto Delta = std::chrono::steady_clock::now() - GTraceEpoch;
	return std::chrono::duration_cast<std::chrono::microseconds>(Delta).count();
}

FTaskTrace& GetTaskTrace() noexcept
{
	try
	{
		static FTaskTrace Instance;
		return Instance;
	}
	catch (...) { ReportFatal("Cannot initialize task trace storage"); }
}

} // namespace Maho
