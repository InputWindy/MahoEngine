#pragma once

#include <Log/ILog.h>

// Some supported libc++ targets lack std::format. Keep diagnostics out of
// Shipping and never let an allocation or sink failure interrupt rollback.
#if MAHO_WITH_LOGGING
#include <sstream>
#define MAHO_RDG_LOG(Level, Message) \
	do { \
		try { \
			if (auto Sink = ::Maho::GetLog(); Sink && Level >= Sink->GetLevel()) \
			{ \
				std::ostringstream Text; \
				Text << Message; \
				Sink->LogRaw(Level, "RDG", Text.str()); \
			} \
		} catch (...) {} \
	} while (false)
#else
#define MAHO_RDG_LOG(Level, Message) ((void)0)
#endif
