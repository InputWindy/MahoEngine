// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeParticles/Emitter.h>
#include <array>
#include <stdexcept>

namespace Example
{
using namespace Maho::ComputeParticles;
inline void Check(bool Ok,const char* Message)
{
    if (!Ok) throw std::runtime_error(Message);
}

// Only these external inputs are recorded. A playback starts before step 1.
struct FDrive
{
    std::uint64_t Step{};
    std::uint32_t Wind{}, JetOn{}, Drops{};
    bool operator==(const FDrive&) const = default;
};
constexpr std::array<FDrive,6> Script{{
    {1,0,1,2}, {2,1,1,0}, {3,2,0,0}, {4,1,0,0}, {5,1,0,0}, {6,0,0,0}
}};
constexpr FSchedule Schedule{3,8,3,72};
constexpr FBirthRate Rate{3,2};
enum class EKind { Jet, Drop, Splash };
struct FSource
{
    std::uint64_t Step{}, Sequence{};
    std::uint32_t Count{};
    int X{}, Y{}, Velocity{};
    EKind Kind{};
    std::uint32_t Wind{}; // Drive identity for same-tick conflict detection.
    bool operator==(const FSource&) const = default;
};

using FColumns=TDataSet<int,int,int,EKind>;
using FState=TSimulation<FSource,FColumns>;
using FDraws=TDataSet<int,int,EKind>;
constexpr std::uint32_t Count(const FSource& E) { return E.Count; }
inline bool Spawn(const FSource& E,FIdentity Key,FColumns::FRow& Row)
{
    Row={E.X+4*int(Key.Ordinal),E.Y,E.Velocity,E.Kind};
    return true;
}

inline bool Advance(const FState& State,FStepTicket At,const FDrive& Input,FState& Next)
{
    if (!Input.Step || At.Step!=Input.Step || Input.Wind>4 || Input.JetOn>1 ||
        (!State.Events().Ready() && Input.Step!=1)) return false;
    // Sequence partitions for rate, burst and next-tick children are disjoint.
    const std::array<FSource,2> External{{
        {At.Step,20,Input.Drops,12,1,-2,EKind::Drop,Input.Wind},
        {At.Step,10,*Rate.At(At.Step-1)*Input.JetOn,3,8+2*int(At.Step%4),0,EKind::Jet}
    }};
    const auto Integrate=[&](FIdentity Key,FColumns::FRow& Row,const auto& Send)
    {
        auto& [X,Y,DY,Kind]=Row;
        X+=int(Input.Wind);
        Y+=DY;
        if (Kind==EKind::Drop && Y<0)
        {
            // Every drop crosses the floor on its first update, so the ordinal
            // is unique among contacts in this destination step.
            return Send(FSource{At.Step+1,100+Key.Ordinal,1,X,2,1,EKind::Splash})
                ? EResponse::Retire : EResponse::Reject;
        }
        return EResponse::Keep;
    };
    return State.Advance(Schedule,At,External,Count,Spawn,Integrate,Next);
}

inline bool Project(const FState& State,int CameraX,FDraws& Draws)
{
    if (CameraX<0 || CameraX>32) return false;
    return ProjectRows(State.Rows(),Draws,[CameraX](FIdentity,const FColumns::FRow& In,FDraws::FRow& Out)
    {
        const auto [X,Y,DY,Kind]=In;
        (void)DY;
        if (X<CameraX || X+2>CameraX+32 || Y<0 || Y+2>24) return EResponse::Retire;
        Out={X-CameraX,Y,Kind};
        return EResponse::Keep;
    });
}
} // namespace Example
