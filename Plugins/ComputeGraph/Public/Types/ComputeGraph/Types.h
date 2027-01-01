// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

namespace Maho::Compute
{
namespace Detail { struct FDefinition; }
using FRevision = std::uint64_t;
using FViewKey = std::uint64_t;

// Identities outlive individual declarations. Ports from different graphs cannot be mixed.
class FPort
{
public:
    FPort() = default;
    [[nodiscard]] bool IsValid() const noexcept { return !Owner.expired(); }
private:
    friend class FGraph;
    friend class FRun;
    friend struct Detail::FDefinition;
    std::weak_ptr<const Detail::FDefinition> Owner;
    std::size_t Index = 0;
};

template<class T>
struct TResourceRef final : FPort
{
    using ValueType = T;
private:
    friend class FGraph;
    explicit TResourceRef(FPort Port) : FPort(Port) {}
};

// Transient declarations must run on the driver. Nothing downstream is reusable across graphs.
enum class EPolicy : std::uint8_t { Reusable, Transient, Batch, Evolution };
enum class ETransfer : std::uint8_t { None, Upload, Readback };

struct FCapabilities
{
    bool Recording = true;
    std::size_t MaxKernelBytes = static_cast<std::size_t>(-1);
};

struct FKernelDesc
{
    std::string_view Name;
    FRevision Revision = 1;
    EPolicy Policy = EPolicy::Reusable;
    std::size_t TemporaryBytes = 0;
    ETransfer Transfer = ETransfer::None;
};

// A selected operation. The name borrows storage from the compiled definition.
struct FPlannedKernel
{
    std::string_view Name;
    FViewKey View{};
    EPolicy Policy{};
    ETransfer Transfer{};
    std::size_t TemporaryBytes{};
};

struct FLimits
{
    std::size_t MaxWorkItems = 65536;
    std::size_t MaxTemporaryBytes = static_cast<std::size_t>(-1);
};

// Time is a demand constraint, independent of the content revision.
struct FSampleTime
{
    std::uint64_t Step{};
    std::uint64_t MaxLag{};
    [[nodiscard]] constexpr bool Accepts(std::uint64_t Actual) const noexcept
    {
        return Actual <= Step && Step - Actual <= MaxLag;
    }
};

// Host deadlines must be satisfiable before the driver begins recording device work.
enum class EDeadline : std::uint8_t { Recording, Host };

struct FDemand
{
    FPort Output;
    FViewKey View = 0;
    std::optional<FSampleTime> Time;
    EDeadline Deadline = EDeadline::Recording;
};

enum class EDecision : std::uint8_t { Bound, Reused, Cold, InputsChanged, Transient };
struct FDecision
{
    EDecision Reason{};
    FRevision KernelRevision{}, OutputRevision{};
    std::optional<std::uint64_t> OldestStep, NewestStep;
    std::size_t TemporaryBytes{};
};

template<class T>
struct TSample
{
    std::shared_ptr<const T> Value;
    FRevision Version{};
    std::uint64_t Step{};
};

struct FRunStats
{
    std::size_t Executed{}, Reused{}, Bound{}, TemporaryBytes{}, Tasks{}, Chunks{};
};
} // namespace Maho::Compute
