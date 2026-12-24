// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Shared pure-value vocabulary across all parallel Gameplay / World mechanisms:
///        - `FEntityGuid` (128-bit persistent identity, independent of WorldPartition)
///        - `FAssetKey` (128-bit persistent asset key)
///        - `FWorldOriginState`, `FWorldOriginRebaseEvent`, `FWorldOriginTracker` (LWC independent of streaming)
///        - `FSimulationClock` (frame number, variable dt, fixed dt, elapsed logical time)
///        - `FRenderSortComponent` (2D/2.5D sorting policy decoupled from Math transforms)
///        - `EGameplayStage` (standard composable frame pipeline stages)
///
/// Red line: zero plugin dependencies (Core + Math + C++20 STL only).
#pragma once

#include <Math/IMath.h>
#include <Math/SpaceTraits.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Persistent 128-bit Identity & Asset Keys
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief 128-bit stable persistent entity identity (`{High, Low}`), usable with or without WorldPartition.
struct FEntityGuid
{
    std::uint64_t High = 0;
    std::uint64_t Low  = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return High != 0 || Low != 0; }
    [[nodiscard]] constexpr bool operator==(const FEntityGuid&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FEntityGuid&) const noexcept = default;
    [[nodiscard]] constexpr bool operator<(const FEntityGuid& Rhs) const noexcept
    {
        return (High != Rhs.High) ? (High < Rhs.High) : (Low < Rhs.Low);
    }

    [[nodiscard]] constexpr std::uint64_t Hash() const noexcept
    {
        std::uint64_t Mixed = High * 0x9E3779B97F4A7C15ull
            ^ (Low + 0x7F4A7C159E3779B9ull + (High << 6) + (High >> 2));
        Mixed ^= Mixed >> 30;
        Mixed *= 0xBF58476D1CE4E5B9ull;
        Mixed ^= Mixed >> 27;
        Mixed *= 0x94D049BB133111EBull;
        Mixed ^= Mixed >> 31;
        return Mixed;
    }

    [[nodiscard]] std::string ToString() const
    {
        static constexpr char KDigits[] = "0123456789abcdef";
        std::string Text;
        Text.reserve(32);
        for (const std::uint64_t Half : { High, Low })
        {
            for (int Shift = 60; Shift >= 0; Shift -= 4)
            {
                Text.push_back(KDigits[(Half >> Shift) & 0x0Full]);
            }
        }
        return Text;
    }

    [[nodiscard]] static bool Parse(std::string_view Text, FEntityGuid& Out) noexcept
    {
        std::uint64_t Halves[2] = { 0, 0 };
        std::size_t   Digits    = 0;
        for (const char C : Text)
        {
            if (C == '-')
            {
                continue;
            }
            std::uint64_t Nibble = 0;
            if (C >= '0' && C <= '9')      { Nibble = static_cast<std::uint64_t>(C - '0'); }
            else if (C >= 'a' && C <= 'f') { Nibble = static_cast<std::uint64_t>(C - 'a') + 10ull; }
            else if (C >= 'A' && C <= 'F') { Nibble = static_cast<std::uint64_t>(C - 'A') + 10ull; }
            else { return false; }

            if (Digits >= 32) { return false; }
            Halves[Digits / 16] = (Halves[Digits / 16] << 4) | Nibble;
            ++Digits;
        }
        if (Digits != 32) { return false; }
        Out.High = Halves[0];
        Out.Low  = Halves[1];
        return true;
    }

    [[nodiscard]] static FEntityGuid FromName(std::string_view Name, std::uint64_t Salt = 0) noexcept
    {
        const auto Mix = [](std::uint64_t V) noexcept -> std::uint64_t
        {
            V ^= V >> 30; V *= 0xBF58476D1CE4E5B9ull;
            V ^= V >> 27; V *= 0x94D049BB133111EBull;
            V ^= V >> 31; return V;
        };
        std::uint64_t HLow  = 14695981039346656037ull;
        std::uint64_t HHigh = 14695981039346656037ull ^ 0x9E3779B97F4A7C15ull;
        for (const char C : Name)
        {
            const std::uint64_t B = static_cast<std::uint64_t>(static_cast<unsigned char>(C));
            HLow  = (HLow ^ B) * 1099511628211ull;
            HHigh = (HHigh ^ B) * 1099511628211ull;
        }
        HLow  ^= Salt;
        HHigh += Salt * 0x9E3779B97F4A7C15ull;
        FEntityGuid Result{ Mix(HHigh), Mix(HLow) };
        if (!Result.IsValid()) { Result.Low = 1; }
        return Result;
    }
};

struct FEntityGuidHasher
{
    [[nodiscard]] std::size_t operator()(const FEntityGuid& Guid) const noexcept
    {
        const std::uint64_t H = Guid.Hash();
        return static_cast<std::size_t>(H ^ (H >> 32));
    }
};

/// @brief 128-bit persistent asset key (mesh, material, navmesh, animation clip, etc.).
struct FInstanceAssetKey
{
    std::uint64_t High = 0;
    std::uint64_t Low  = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return High != 0 || Low != 0; }
    [[nodiscard]] constexpr bool operator==(const FInstanceAssetKey&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FInstanceAssetKey&) const noexcept = default;
    [[nodiscard]] constexpr bool operator<(const FInstanceAssetKey& Rhs) const noexcept
    {
        return (High != Rhs.High) ? (High < Rhs.High) : (Low < Rhs.Low);
    }

    [[nodiscard]] constexpr std::uint64_t Hash() const noexcept
    {
        std::uint64_t Mixed = High * 0x9E3779B97F4A7C15ull ^ (Low + 0x7F4A7C159E3779B9ull);
        Mixed ^= Mixed >> 30; Mixed *= 0xBF58476D1CE4E5B9ull;
        Mixed ^= Mixed >> 27; Mixed *= 0x94D049BB133111EBull;
        Mixed ^= Mixed >> 31; return Mixed;
    }
};

struct FInstanceAssetKeyHasher
{
    [[nodiscard]] std::size_t operator()(const FInstanceAssetKey& Key) const noexcept
    {
        const std::uint64_t H = Key.Hash();
        return static_cast<std::size_t>(H ^ (H >> 32));
    }
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Simulation Clock & Standard Frame Pipeline Stages
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Shared per-world simulation clock (stored as a world resource / ECS singleton).
struct FSimulationClock
{
    std::uint64_t FrameNumber    = 0;
    double        DeltaTime      = 0.0;
    double        FixedDeltaTime = 1.0 / 60.0;
    double        ElapsedTime    = 0.0;
    std::uint32_t FixedStepCount = 0;
};

/// @brief Standard composable frame stages orchestrated by `FGameplayFramework<Dim, GameType>`.
enum class EGameplayStage : std::uint8_t
{
    PreSimulation   = 0, ///< Origin tracking / streaming pump / input ingest
    FixedSimulation = 1, ///< Deterministic fixed-step physics / lockstep / MOBA ticks
    Simulation      = 2, ///< Variable-step gameplay, AI, Navigation, Animation logic
    PostSimulation  = 3, ///< Scene hierarchy transform propagation & spatial index sync
    Extraction      = 4, ///< Read-only snapshot extraction for Renderer / Audio / Net
    Count           = 5,
};

/// @brief 2D / 2.5D rendering sort policy component (decoupled from pure math transforms).
struct FRenderSortComponent
{
    std::int32_t SortingLayer = 0;
    std::int32_t OrderInLayer = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Standalone LWC Origin State, Rebase Event Ring & Tracker (usable with or without WorldPartition)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

inline constexpr double KDefaultLwcTileSize          = 16384.0;
inline constexpr double KDefaultLwcMaxRelativeOffset = 8192.0;

struct FWorldOriginState
{
    FVec3d              Origin{};
    ELwcPolicyType      Policy          = ELwcPolicyType::Disabled;
    ERebaseAxisMaskType RebaseAxes      = ERebaseAxisMaskType::XYZ;
    double              TileSize        = KDefaultLwcTileSize;
    double              RebaseThreshold = KDefaultLwcMaxRelativeOffset * 0.5;
    double              SnapCellSize    = 256.0;
    std::uint64_t       RebaseCount     = 0;

    [[nodiscard]] constexpr FVec3 ToRelativeFloat(const FVec3d& Absolute) const noexcept
    {
        if (Policy == ELwcPolicyType::Disabled)
        {
            return Absolute.ToFloat();
        }
        return {
            static_cast<float>(Absolute.X - Origin.X),
            static_cast<float>(Absolute.Y - Origin.Y),
            static_cast<float>(Absolute.Z - Origin.Z)
        };
    }

    [[nodiscard]] constexpr FVec3d ToAbsoluteDouble(const FVec3& Relative) const noexcept
    {
        if (Policy == ELwcPolicyType::Disabled)
        {
            return FVec3d::FromFloat(Relative);
        }
        return {
            Origin.X + static_cast<double>(Relative.X),
            Origin.Y + static_cast<double>(Relative.Y),
            Origin.Z + static_cast<double>(Relative.Z)
        };
    }

    [[nodiscard]] constexpr FVec2 ToRelativeFloat2D(const FVec2d& Absolute) const noexcept
    {
        if (Policy == ELwcPolicyType::Disabled)
        {
            return Absolute.ToFloat();
        }
        return {
            static_cast<float>(Absolute.X - Origin.X),
            static_cast<float>(Absolute.Y - Origin.Y)
        };
    }

    [[nodiscard]] constexpr FVec2d ToAbsoluteDouble2D(const FVec2& Relative) const noexcept
    {
        if (Policy == ELwcPolicyType::Disabled)
        {
            return FVec2d::FromFloat(Relative);
        }
        return {
            Origin.X + static_cast<double>(Relative.X),
            Origin.Y + static_cast<double>(Relative.Y)
        };
    }
};

struct FWorldOriginRebaseEvent
{
    std::uint64_t Sequence    = 0;
    FVec3d        OldOrigin{};
    FVec3d        NewOrigin{};
    FVec3d        Delta{};
    FVec3d        Focus{};
    std::uint64_t RebaseCount = 0;
};

/// @brief Multi-consumer ring buffer for LWC origin rebase events with explicit overflow detection.
class FOriginRebaseEventRing
{
public:
    static constexpr std::size_t KCapacity = 64;

    void Clear() noexcept
    {
        NextSequence = 1;
        Count        = 0;
    }

    std::uint64_t Push(const FVec3d& OldOrigin, const FVec3d& NewOrigin,
        const FVec3d& Focus, std::uint64_t RebaseCount) noexcept
    {
        FWorldOriginRebaseEvent Ev{};
        Ev.Sequence    = NextSequence++;
        Ev.OldOrigin   = OldOrigin;
        Ev.NewOrigin   = NewOrigin;
        Ev.Delta       = NewOrigin - OldOrigin;
        Ev.Focus       = Focus;
        Ev.RebaseCount = RebaseCount;

        const std::size_t Slot = static_cast<std::size_t>((Ev.Sequence - 1u) % KCapacity);
        Buffer[Slot] = Ev;
        if (Count < KCapacity)
        {
            ++Count;
        }
        return Ev.Sequence;
    }

    /// @brief Reads unread events after `InOutCursor`. Sets `OutOverflowed = true` if events were lost
    ///        (caller should do a full absolute->relative refresh instead of incremental delta shift).
    std::size_t ReadSince(std::uint64_t& InOutCursor,
        std::vector<FWorldOriginRebaseEvent>& OutEvents,
        bool* OutOverflowed = nullptr) const
    {
        OutEvents.clear();
        if (OutOverflowed != nullptr) { *OutOverflowed = false; }

        if (Count == 0)
        {
            return 0;
        }

        const std::uint64_t LatestSeq = NextSequence - 1u;
        const std::uint64_t OldestSeq = LatestSeq - static_cast<std::uint64_t>(Count) + 1u;

        if (InOutCursor >= LatestSeq)
        {
            return 0;
        }

        if (InOutCursor > 0 && (InOutCursor + 1u) < OldestSeq)
        {
            if (OutOverflowed != nullptr) { *OutOverflowed = true; }
        }

        const std::uint64_t StartSeq = (InOutCursor + 1u < OldestSeq) ? OldestSeq : (InOutCursor + 1u);
        OutEvents.reserve(static_cast<std::size_t>(LatestSeq - StartSeq + 1u));
        for (std::uint64_t Seq = StartSeq; Seq <= LatestSeq; ++Seq)
        {
            const std::size_t Slot = static_cast<std::size_t>((Seq - 1u) % KCapacity);
            OutEvents.push_back(Buffer[Slot]);
        }
        InOutCursor = LatestSeq;
        return OutEvents.size();
    }

    [[nodiscard]] std::uint64_t GetLatestSequence() const noexcept
    {
        return (Count == 0) ? 0u : (NextSequence - 1u);
    }

    [[nodiscard]] std::uint64_t GetOldestSequence() const noexcept
    {
        return (Count == 0) ? 0u : (NextSequence - static_cast<std::uint64_t>(Count));
    }

    [[nodiscard]] std::uint32_t GetStoredCount() const noexcept
    {
        return static_cast<std::uint32_t>(Count);
    }

private:
    std::array<FWorldOriginRebaseEvent, KCapacity> Buffer{};
    std::uint64_t                                  NextSequence = 1;
    std::size_t                                    Count        = 0;
};

/// @brief Standalone LWC world-origin tracker: symmetric round-snap, per-axis rebasing,
///        ping-pong prevention (`RebaseThreshold >= SnapCellSize`), and explicit rebase events
///        on `Reset` / `Configure(Disabled)`.
class FWorldOriginTracker
{
public:
    void Configure(ELwcPolicyType Policy, ERebaseAxisMaskType RebaseAxes,
        double TileSize = KDefaultLwcTileSize,
        double RebaseThreshold = KDefaultLwcMaxRelativeOffset * 0.5,
        double SnapCellSize = 256.0) noexcept
    {
        const FVec3d OldOrigin = State.Origin;
        State.Policy           = Policy;
        State.RebaseAxes       = RebaseAxes;
        State.TileSize         = (std::isfinite(TileSize) && TileSize > 0.0) ? TileSize : KDefaultLwcTileSize;
        State.SnapCellSize     = (std::isfinite(SnapCellSize) && SnapCellSize > 0.0) ? SnapCellSize : 256.0;

        // Prevent ping-pong rebasing: threshold must be strictly greater than half-snap + margin (>= SnapCellSize).
        const double MinThreshold = State.SnapCellSize;
        if (std::isfinite(RebaseThreshold) && RebaseThreshold >= MinThreshold)
        {
            State.RebaseThreshold = RebaseThreshold;
        }
        else
        {
            State.RebaseThreshold = MinThreshold;
        }

        if (Policy == ELwcPolicyType::Disabled && OldOrigin != FVec3d{})
        {
            State.Origin = {};
            ++State.RebaseCount;
            (void)Ring.Push(OldOrigin, State.Origin, {}, State.RebaseCount);
        }
    }

    void Reset() noexcept
    {
        const FVec3d OldOrigin = State.Origin;
        State.Origin      = {};
        State.RebaseCount = 0;
        if (OldOrigin != FVec3d{})
        {
            (void)Ring.Push(OldOrigin, State.Origin, {}, 0);
        }
        else
        {
            Ring.Clear();
        }
    }

    /// @brief Evaluates `FocusWorldPos` per enabled axis; emits a rebase event if origin moves.
    /// @return True if an origin rebase occurred.
    bool Update(const FVec3d& FocusWorldPos) noexcept
    {
        if (State.Policy == ELwcPolicyType::Disabled || !FocusWorldPos.IsFinite())
        {
            return false;
        }

        const FVec3d Rel   = FocusWorldPos - State.Origin;
        const double Thres = State.RebaseThreshold;
        FVec3d       Next  = State.Origin;
        bool         bMove = false;

        const auto MaybeSnap = [&](bool bAxisEnabled, double FocusVal, double RelVal, double& OutAxis) noexcept
        {
            if (!bAxisEnabled || std::abs(RelVal) < Thres)
            {
                return;
            }
            const double Quot = FocusVal / State.SnapCellSize;
            if (!std::isfinite(Quot))
            {
                return;
            }
            const double Snapped = std::round(Quot) * State.SnapCellSize;
            if (std::isfinite(Snapped) && Snapped != OutAxis)
            {
                OutAxis = Snapped;
                bMove   = true;
            }
        };

        MaybeSnap(HasRebaseAxis(State.RebaseAxes, ERebaseAxisMaskType::X), FocusWorldPos.X, Rel.X, Next.X);
        MaybeSnap(HasRebaseAxis(State.RebaseAxes, ERebaseAxisMaskType::Y), FocusWorldPos.Y, Rel.Y, Next.Y);
        MaybeSnap(HasRebaseAxis(State.RebaseAxes, ERebaseAxisMaskType::Z), FocusWorldPos.Z, Rel.Z, Next.Z);

        if (!bMove)
        {
            return false;
        }

        const FVec3d OldOrigin = State.Origin;
        State.Origin           = Next;
        ++State.RebaseCount;
        (void)Ring.Push(OldOrigin, Next, FocusWorldPos, State.RebaseCount);
        return true;
    }

    [[nodiscard]] const FWorldOriginState& GetState() const noexcept { return State; }
    [[nodiscard]] FVec3 ToRelative(const FVec3d& Abs) const noexcept { return State.ToRelativeFloat(Abs); }
    [[nodiscard]] FVec3d ToAbsolute(const FVec3& Rel) const noexcept { return State.ToAbsoluteDouble(Rel); }

    std::size_t ReadRebaseEvents(std::uint64_t& InOutCursor,
        std::vector<FWorldOriginRebaseEvent>& OutEvents,
        bool* OutOverflowed = nullptr) const
    {
        return Ring.ReadSince(InOutCursor, OutEvents, OutOverflowed);
    }

    [[nodiscard]] std::uint64_t GetLatestEventSequence() const noexcept { return Ring.GetLatestSequence(); }
    [[nodiscard]] std::uint32_t GetStoredEventCount() const noexcept { return Ring.GetStoredCount(); }

private:
    FWorldOriginState      State{};
    FOriginRebaseEventRing Ring{};
};

static_assert(std::is_trivially_copyable_v<FEntityGuid> && sizeof(FEntityGuid) == 16,
    "FEntityGuid must stay a 16-byte POD");
static_assert(std::is_trivially_copyable_v<FInstanceAssetKey> && sizeof(FInstanceAssetKey) == 16,
    "FInstanceAssetKey must stay a 16-byte POD");
static_assert(std::is_trivially_copyable_v<FSimulationClock>,
    "FSimulationClock must stay trivially copyable");
static_assert(std::is_trivially_copyable_v<FRenderSortComponent>,
    "FRenderSortComponent must stay trivially copyable");
static_assert(std::is_trivially_copyable_v<FWorldOriginState>,
    "FWorldOriginState must stay trivially copyable");

} // namespace Maho
