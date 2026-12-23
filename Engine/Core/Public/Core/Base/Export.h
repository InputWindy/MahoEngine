#pragma once

#include <CoreExport.h>

#if !MAHO_MODULAR
#  define MAHO_EXPORT
#elif defined(_WIN32)
#  define MAHO_EXPORT __declspec(dllexport)
#else
#  define MAHO_EXPORT __attribute__((visibility("default")))
#endif
