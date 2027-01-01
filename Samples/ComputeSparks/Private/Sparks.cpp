#include <ComputeSparks/Sparks.h>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <utility>

namespace Maho::ComputeSparks
{
namespace
{
FVector Add(FVector A, FVector B) { return {A.X+B.X, A.Y+B.Y, A.Z+B.Z}; }
FVector Scale(FVector A, float S) { return {A.X*S, A.Y*S, A.Z*S}; }
float Dot(FVector A, FVector B) { return A.X*B.X + A.Y*B.Y + A.Z*B.Z; }
FVector Cross(FVector A, FVector B)
{
    return {A.Y*B.Z-A.Z*B.Y, A.Z*B.X-A.X*B.Z, A.X*B.Y-A.Y*B.X};
}
bool Finite(FVector V) { return std::isfinite(V.X) && std::isfinite(V.Y) && std::isfinite(V.Z); }
bool Unit(FVector V) { return Finite(V) && std::abs(Dot(V,V)-1.f) <= 1.e-5f; }
bool Valid(FLight C)
{
    return Finite({C.R, C.G, C.B}) && C.R>=0.f && C.G>=0.f && C.B>=0.f && C.A>=0.f && C.A<=1.f;
}

bool Valid(const FRecipe& R)
{
    if (!R.Frequency || R.Capacity>MaxRows ||
        !ComputeParticles::FSchedule{R.Steps,R.SourcesPerStep,R.RaysPerSource,R.Capacity}.Valid() ||
        !(R.LowSpeed>=0.f && R.LowSpeed<=R.HighSpeed && std::isfinite(R.HighSpeed)) ||
        !(R.ApertureDegrees>=0.f && R.ApertureDegrees<=90.f) || !Finite(R.Acceleration) ||
        R.Ramp.size()<2 || R.Ramp.size()>256 || R.Ramp.front().Fraction!=0.f ||
        R.Ramp.back().Fraction!=1.f) return false;
    float Last=-1.f;
    for (const auto& Key:R.Ramp)
    {
        if (!(Key.Fraction>Last) || !Valid(Key.Light)) return false;
        Last=Key.Fraction;
    }
    return true;
}

// Stateless counter sampling. No stream is advanced by visibility, iteration order or retry.
std::uint64_t Mix(std::uint64_t X)
{
    X+=0x9e3779b97f4a7c15ULL;
    X=(X^(X>>30))*0xbf58476d1ce4e5b9ULL;
    X=(X^(X>>27))*0x94d049bb133111ebULL;
    return X^(X>>31);
}
float Sample(std::uint64_t Counter)
{
    return static_cast<float>(Mix(Counter)>>40)*0x1p-24f;
}

FLight Interpolate(const std::vector<FKey>& Ramp, float T, float Intensity)
{
    const auto End=std::lower_bound(Ramp.begin()+1, Ramp.end(), T,
        [](const FKey& Key, float Age){ return Key.Fraction<Age; });
    const auto& A=*(End-1);
    const auto& B=*End;
    const float W=(T-A.Fraction)/(B.Fraction-A.Fraction);
    return {std::lerp(A.Light.R,B.Light.R,W)*Intensity,
            std::lerp(A.Light.G,B.Light.G,W)*Intensity,
            std::lerp(A.Light.B,B.Light.B,W)*Intensity,
            std::lerp(A.Light.A,B.Light.A,W)};
}

template<bool AlongVelocity>
bool Expand(const FDataSet& D, FCamera View, FSize Size, FBatch& Out)
{
    const auto Count=D.Size();
    if (Count>MaxRows || !Unit(View.Right) || !Unit(View.Up) ||
        std::abs(Dot(View.Right,View.Up))>1.e-5f || !(Size.Width>0.f && Size.Height>0.f) ||
        !std::isfinite(Size.Width) || !std::isfinite(Size.Height)) return false;

    FBatch Next;
    Next.reserve(Count);
    for (std::size_t I=0; I<Count; ++I)
    {
        const auto V=D.Column<Velocities>()[I];
        const auto P=D.Column<Centers>()[I];
        if (!Finite(V) || !Finite(P) || !Valid(D.Column<Lights>()[I])) return false;
        auto Right=View.Right;
        auto Up=View.Up;
        if constexpr (AlongVelocity)
        {
            const float U=Dot(V,View.Right), W=Dot(V,View.Up);
            const float Length2=U*U+W*W;
            if (!std::isfinite(Length2)) return false;
            if (Length2>1.e-12f)
            {
                const float Inv=1.f/std::sqrt(Length2);
                Up=Add(Scale(View.Right,U*Inv),Scale(View.Up,W*Inv));
                Right=Add(Scale(View.Right,W*Inv),Scale(View.Up,-U*Inv));
            }
        }
        const auto HalfX=Scale(Right,Size.Width*.5f);
        const auto HalfY=Scale(Up,Size.Height*.5f);
        const auto Lo=Add(P,Scale(HalfY,-1.f)), Hi=Add(P,HalfY);
        FQuad Q{D.Keys()[I], {Add(Lo,Scale(HalfX,-1.f)),Add(Lo,HalfX),
                            Add(Hi,HalfX),Add(Hi,Scale(HalfX,-1.f))}, D.Column<Lights>()[I]};
        if (!std::all_of(Q.Corners.begin(),Q.Corners.end(),Finite)) return false;
        Next.push_back(Q);
    }
    Out=std::move(Next);
    return true;
}
}

bool CollectSources(const FRecipe& R, const FWindow& W, ComputeParticles::TEventHistory<FSource>& Out)
{
    if (!Valid(R) || W.Sources.size()>R.Capacity/R.RaysPerSource) return false;
    ComputeParticles::TEventHistory<FSource> Live;
    for (const auto& Source:W.Sources)
        if (!Unit(Source.Axis) || !Finite(Source.Center) ||
            !std::isfinite(Source.Radiance) || Source.Radiance<0.f) return false;
    if (!Live.Merge({R.Steps,R.SourcesPerStep,R.RaysPerSource,R.Capacity},W.Now,W.Sources)) return false;
    Out=std::move(Live);
    return true;
}

bool Evaluate(const FRecipe& R, const FWindow& W, FDataSet& Out)
{
    ComputeParticles::TEventHistory<FSource> Live;
    if (!CollectSources(R,W,Live)) return false;
    FDataSet Next(R.Capacity);
    if (!Next.Reserve(Live.Events().size()*R.RaysPerSource)) return false;
    const float CosLimit=std::cos(R.ApertureDegrees*std::numbers::pi_v<float>/180.f);
    for (const auto& S:Live.Events())
    {
        const float Age=static_cast<float>(W.Now-S.Step);
        const float Time=Age/static_cast<float>(R.Frequency);
        const auto Light=Interpolate(R.Ramp,Age/static_cast<float>(R.Steps),S.Radiance);
        if (!Valid(Light)) return false;
        const auto Axis=Scale(S.Axis,1.f/std::sqrt(Dot(S.Axis,S.Axis)));
        const auto Aux=std::abs(Axis.Z)<.9f?FVector{0,0,1}:FVector{1,0,0};
        auto X=Cross(Aux,Axis);
        X=Scale(X,1.f/std::sqrt(Dot(X,X)));
        const auto Y=Cross(Axis,X);
        const auto Counter=Mix(Mix(S.Step)^Mix(S.Sequence+0x632be59bd9b4e019ULL)^S.Seed);
        if (!ComputeParticles::EmitBurst(S,1,R.RaysPerSource,Next,[&](FIdentity Key,FDataSet::FRow& Row)
        {
            const auto Base=Counter+3ULL*Key.Ordinal;
            const float Speed=std::lerp(R.LowSpeed,R.HighSpeed,Sample(Base));
            const float Z=std::lerp(CosLimit,1.f,Sample(Base+1));
            const float Radius=std::sqrt(std::max(0.f,1.f-Z*Z));
            const float Theta=2.f*std::numbers::pi_v<float>*Sample(Base+2);
            const auto Radial=Add(Scale(X,std::cos(Theta)),Scale(Y,std::sin(Theta)));
            const auto Initial=Scale(Add(Scale(Axis,Z),Scale(Radial,Radius)),Speed);
            const auto Center=Add(Add(S.Center,Scale(Initial,Time)),Scale(R.Acceleration,.5f*Time*Time));
            const auto Velocity=Add(Initial,Scale(R.Acceleration,Time));
            if (!Finite(Center) || !Finite(Velocity)) return false;
            Row={Center,Velocity,Light};
            return true;
        })) return false;
    }
    Out=std::move(Next);
    return true;
}

bool FaceCamera(const FDataSet& D, FCamera C, FSize S, FBatch& Out)
{
    return Expand<false>(D,C,S,Out);
}

bool FollowVelocity(const FDataSet& D, FCamera C, FSize S, FBatch& Out)
{
    return Expand<true>(D,C,S,Out);
}
}
