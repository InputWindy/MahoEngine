// Adapted from InputWindy/Maho2 (73e19235), Engine/Core/Private/Base/TypeToken.cpp.
// Copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
#include <Runtime/Async/TypeToken.h>
#include <Core/Diagnostics/Fatal.h>

#include <mutex>
#include <set>
#include <string>

namespace Maho
{
const void* InternTypeToken(std::string_view Spelling) noexcept
{
	// The resident runtime owns a copy of each spelling. Insertion preserves
	// node addresses, including when the plugin that first used a type unloads.
	try
	{
		static std::mutex Mutex;
		static std::set<std::string, std::less<>> Entries;
		std::lock_guard Lock(Mutex);
		const auto It = Entries.find(Spelling);
		return It == Entries.end() ? &*Entries.emplace(Spelling).first : &*It;
	}
	catch (...)
	{
		ReportFatal("Could not create a task type token");
	}
}

} // namespace Maho
