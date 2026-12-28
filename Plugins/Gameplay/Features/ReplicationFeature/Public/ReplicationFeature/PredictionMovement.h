// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ReplicationFeature/Prediction.h>
#include <ReplicationFeature/ReplicationModel.h>

namespace Maho::Gameplay
{
template<std::size_t N>
struct TMovementPose
{
    static_assert(N == 2 || N == 3);
    std::array<double, N> Position{}, Velocity{};
};

// ECS contains only the last committed state. Predicted and presented values
// stay local. Through and Grant travel only in the owner's correction domain.
template<std::size_t N>
struct TMovementState
{
    TMovementPose<N> Pose{};
    std::uint64_t Step = 0, Revision = 1, Teleport = 0, Through = 0, Grant = 0;
};

struct FMovementPresentation
{
    std::size_t MaxPending = 64;
    std::size_t RemoteSamples = 32;
    std::uint64_t MaxInterpolationGap = 12;
    double MaxExtrapolationSteps = 2;
    double CorrectionSeconds = 0.1;
    double SnapDistance = 10;
};

// Declare once per model before sealing its schema. Keep this descriptor
// alive through world shutdown. On registration failure discard that setup.
// The optional authority-only rule can reject or constrain the proposed
// motion. It must have no side effects. The normal command batch commits it.
template<std::size_t N>
class TMovementProtocol final
{
public:
    using FPose = TMovementPose<N>;
    using FState = TMovementState<N>;
    using FRule = std::function<bool(const FReplicationInvocation&, FPose&)>;

    explicit TMovementProtocol(double UnitsPerSecond = 5);
    TMovementProtocol(const TMovementProtocol&) = delete;
    TMovementProtocol& operator=(const TMovementProtocol&) = delete;
    [[nodiscard]] bool Bind(FReplicationModel& Model, std::uint32_t OwnerDomain,
        std::uint32_t RemoteDomain, std::uint32_t Command, FRule Rule = {});
    [[nodiscard]] const FGameplaySchema& Component() const noexcept { return *Type; }

    // Use on an authority-owned component at a legal simulation write point.
    // A teleport starts a new input series. Earlier in-flight moves cannot cross it.
    [[nodiscard]] static bool Correct(FState& Row, std::uint64_t Step, const FPose& Pose, bool Teleport = false);
private:
    template<std::size_t> friend class TMovementPrediction;
    [[nodiscard]] EReplicationDecision Handle(const FReplicationInvocation& Cmd, const FRule& Rule) const;
    const double Speed;
    std::unique_ptr<FGameplaySchema> Type;
};

// One subscriber object per instance. Call Sync after successful Apply, even
// for partial images and removals. Drive on the gameplay driver at a world
// barrier. Pass each newly confirmed decision range once, in either order
// relative to Sync. A reconnected session with a different epoch needs Sync.
template<std::size_t N>
class TMovementPrediction final
{
public:
    using FPose = TMovementPose<N>;
    using FAxis = std::array<float, N>;
    explicit TMovementPrediction(const TMovementProtocol<N>& Protocol, FMovementPresentation Config = {});

    // Discard simulation and presentation history, preserving issued input
    // numbers for this logical object until the session or authority changes.
    void Reset() noexcept;
    [[nodiscard]] EPredictionResult Sync(const FReplicationModel& Model, const IECSRegistry& World,
        FReplicationScope Session, std::uint64_t Object);
    // LocalStep = 0 selects the latest completed fixed step. For catch-up
    // supply each completed step in order.
    [[nodiscard]] ECommandResult Submit(FReplicationModel& Model, const IECSRegistry& World,
        FAxis Axis, std::uint64_t LocalStep = 0);
    [[nodiscard]] EPredictionResult Decisions(FReplicationScope Session, const FCommandDecisions& Range);
    [[nodiscard]] const FPose* Predicted() const noexcept { return Local ? &Local->Predicted() : nullptr; }
    [[nodiscard]] std::size_t Pending() const noexcept { return Local ? Local->Pending() : 0; }
    [[nodiscard]] std::uint64_t LastInput() const noexcept { return Local ? Local->Last() : 0; }
    [[nodiscard]] std::uint64_t Through() const noexcept { return Local ? Local->Through() : 0; }

    // Local smoothing affects presentation only. Remote time is the authority's
    // completed fixed step, with the desired presentation delay already applied.
    [[nodiscard]] std::optional<FPose> Present(double DeltaSeconds);
    [[nodiscard]] std::optional<FPose> Sample(std::uint64_t Step, double Fraction = 0) const;
private:
    struct FInput { FAxis Axis; double Dt; };
    using FDriver = TPredictionDriver<FPose, FInput>;
    bool Simulate(FPose& Pose, const FInput& Input) const;
    void Smooth(const FPose& Before);
    const TMovementProtocol<N>& Protocol;
    const FMovementPresentation Config;
    struct FIssued
    {
        FReplicationScope Scope{};
        std::uint64_t Object = 0, Grant = 0, Teleport = 0, Number = 0, Step = 0;
        std::uint32_t Generation = 0;
    } Issued;
    const FReplicationModel* Source = nullptr;
    FReplicationScope Scope{};
    FEntity Entity{};
    std::uint64_t ObjectId = 0, Grant = 0, LastStep = 0;
    std::uint32_t Generation = 0;
    TMovementState<N> Latest{};
    double FixedSeconds = 0, Remaining = 0;
    std::array<double, N> Offset{};
    std::unique_ptr<FDriver> Local;
    TInterpolationHistory<FPose> Remote;
};

extern template class TMovementProtocol<2>;
extern template class TMovementProtocol<3>;
extern template class TMovementPrediction<2>;
extern template class TMovementPrediction<3>;
} // namespace Maho::Gameplay
