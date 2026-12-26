// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Log/ILog.h>

#if MAHO_WITH_LOGGING
#include <Core/Diagnostics/Fatal.h>
#include <sstream>

// The supported standard libraries do not all provide std::format. Build a
// message only for an enabled level. Logging must not unwind into a driver
// callback, turn a recording error into a partial submit or interrupt cleanup.
#define MAHO_RHI_LOG(Level, Category, Message) \
	do { \
		try { \
			constexpr auto Severity_ = ::Maho::ELogLevel::Level; \
			if (auto Log_ = ::Maho::GetLog(); Log_ && Severity_ >= Log_->GetLevel()) { \
				std::ostringstream Text_; \
				Text_.exceptions(std::ios::badbit | std::ios::failbit); \
				Text_ << std::boolalpha << Message; \
				Log_->LogRaw(Severity_, Category, Text_.str()); \
			} \
		} catch (...) { ::Maho::ReportError(Category " diagnostic failed: " #Message); } \
	} while (false)
#else
#define MAHO_RHI_LOG(Level, Category, Message) ((void)0)
#endif
