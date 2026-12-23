#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <string>

namespace Lifecycle
{
// Exit directly on assertion failure. Unwinding a deliberately blocked manager
// must never produce the fatal diagnostic expected by the subprocess test.
#define EXPECT(expr) do { if (!(expr)) { std::fprintf(stderr, "Lifecycle %d: %s\n", __LINE__, #expr); std::exit(1); } } while (false)
enum class EHold { Work, Lease, Callback, Capture, StopFailure, None };
struct FValue { int Number = 42; };
struct FRetired { int Number = 17; };
template<char Id> struct TMarker {};

struct FProbe
{
    FProbe(EHold hold, bool fail) : Hold(hold), FailStartup(fail) {}
    EHold Hold;
    bool FailStartup;
    int Stops = 0;
    int Shutdowns = 0;
    std::string Destroyed;
    Maho::TServiceLease<FRetired> OldLease;
    std::function<void()> Retained;
    std::promise<void> Release;
    std::future<void> Worker;

    bool InFlight() const { return Worker.valid() && Worker.wait_for(std::chrono::milliseconds::zero()) != std::future_status::ready; }
};
} // namespace Lifecycle
