#include <ComputeSnow/Snow.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace Maho::ComputeSnow
{
namespace
{
bool Valid(FCell Cell) noexcept
{
    return Cell.Depth >= 0.f && std::isfinite(Cell.Depth) &&
           Cell.Compaction >= 0.f && Cell.Compaction <= 1.f &&
           (Cell.Depth > 0.f || Cell.Compaction == 0.f);
}

bool Grid(std::uint32_t W, std::uint32_t H, float Pitch) noexcept
{
    return W && H && std::uint64_t{W} * H <= MaxCells && Pitch > 0.f && std::isfinite(Pitch)
        && double(Pitch) * std::max(W,H) <= std::numeric_limits<float>::max();
}

bool Valid(const FField& Field) noexcept
{
    return Grid(Field.Width,Field.Height,Field.Spacing)
        && Field.Cells.size() == std::size_t{Field.Width} * Field.Height
        && std::all_of(Field.Cells.begin(),Field.Cells.end(),[](FCell C){ return Valid(C); });
}

bool Valid(const FFoot& Mark, std::uint64_t Cursor) noexcept
{
    return Mark.Id > Cursor && std::isfinite(Mark.X) && std::isfinite(Mark.Y)
        && Mark.RadiusX > 0.f && Mark.RadiusY > 0.f && std::isfinite(Mark.RadiusX)
        && std::isfinite(Mark.RadiusY) && Mark.Pressure >= 0.f && Mark.Pressure <= 1.f;
}

// Clip each ellipse to its grid rectangle before traversing affected nodes.
bool Stamp(const FField& Field, const std::vector<FFoot>& Marks, std::uint64_t& Cursor,
           std::vector<float>& Loads)
{
    const auto Bound = [&](double Position, std::uint32_t Limit)
    {
        return static_cast<std::uint32_t>(std::clamp(Position / Field.Spacing,0.,double(Limit-1)));
    };
    for (const auto& Mark : Marks)
    {
        if (!Valid(Mark,Cursor)) return false;
        Cursor = Mark.Id;
        const auto X0 = Bound(double(Mark.X)-Mark.RadiusX,Field.Width);
        const auto X1 = Bound(double(Mark.X)+Mark.RadiusX,Field.Width);
        const auto Y0 = Bound(double(Mark.Y)-Mark.RadiusY,Field.Height);
        const auto Y1 = Bound(double(Mark.Y)+Mark.RadiusY,Field.Height);
        for (auto Y = Y0; Y <= Y1; ++Y)
        for (auto X = X0; X <= X1; ++X)
        {
            const double U = (double(X)*Field.Spacing-Mark.X)/Mark.RadiusX;
            const double V = (double(Y)*Field.Spacing-Mark.Y)/Mark.RadiusY;
            const auto Weight = static_cast<float>(std::max(0.,1.-U*U-V*V));
            Loads[Y*Field.Width+X] += Weight*Mark.Pressure;
        }
    }
    return true;
}
}

FField MakeField(std::uint32_t Width, std::uint32_t Height, float Spacing, FCell Initial)
{
    if (!Grid(Width,Height,Spacing) || !Valid(Initial)) return {};
    return {Width,Height,Spacing,0,0,0,std::vector<FCell>(std::size_t{Width}*Height,Initial)};
}

bool HitTest(const FField& Previous, const FParticles& Particles, FHits& Hits)
{
    if (!Valid(Previous) || Previous.Step == UINT64_MAX || Particles.Step != Previous.Step+1
        || Particles.Flakes.size() > MaxBatch) return false;
    FHits Next{Particles.Step,Previous.LastFlake,{}};
    for (const auto& P : Particles.Flakes)
    {
        const FFoot Mark{P.Id,P.X,P.Y,P.Radius,P.Radius,P.Pressure};
        if (!Valid(Mark,Next.LastFlake) || !std::isfinite(P.FromZ) || !std::isfinite(P.ToZ)) return false;
        Next.LastFlake = P.Id;
        const double X = std::floor(double(P.X)/Previous.Spacing+.5);
        const double Y = std::floor(double(P.Y)/Previous.Spacing+.5);
        if (X < 0 || Y < 0 || X >= Previous.Width || Y >= Previous.Height) continue;
        const auto Index = std::size_t(Y)*Previous.Width + std::size_t(X);
        const float Z = Previous.Cells[Index].Depth;
        if (P.FromZ > Z && P.ToZ <= Z) Next.Contacts.push_back(Mark);
    }
    Hits = std::move(Next);
    return true;
}

bool Advance(const FField& Previous, const FTracks& Tracks, const FHits& Hits, FField& Next)
{
    if (&Previous == &Next || !Valid(Previous) || Previous.Step == UINT64_MAX
        || Tracks.Step != Previous.Step+1 || Hits.Step != Tracks.Step || Hits.LastFlake < Previous.LastFlake
        || !std::isfinite(Tracks.Snowfall) || Tracks.Snowfall < 0.f
        || Tracks.Feet.size() > MaxBatch || Hits.Contacts.size() > MaxBatch) return false;
    std::vector<float> Loads(Previous.Cells.size(),0.f);
    auto FootCursor = Previous.LastFoot;
    auto HitCursor = Previous.LastFlake;
    if (!Stamp(Previous,Tracks.Feet,FootCursor,Loads) || !Stamp(Previous,Hits.Contacts,HitCursor,Loads)
        || HitCursor > Hits.LastFlake) return false;

    FField Candidate{Previous.Width,Previous.Height,Previous.Spacing,Tracks.Step,FootCursor,Hits.LastFlake,{}};
    Candidate.Cells.resize(Previous.Cells.size());
    for (std::size_t I = 0; I < Previous.Cells.size(); ++I)
    {
        const auto C = Previous.Cells[I];
        const double LooseDepth = double(C.Depth) + Tracks.Snowfall;
        if (LooseDepth == 0.) continue;
        // Relative density is 1 + compaction. Loose snow has unit density.
        // After adding mass, relabel density under pressure and recover depth.
        const double Mass = C.Depth*(1.+C.Compaction)+Tracks.Snowfall;
        const double Mixed = C.Depth*double(C.Compaction)/LooseDepth;
        const double Packed = std::lerp(Mixed,1.,std::min(1.,double(Loads[I])));
        const double Depth = Mass/(1.+Packed);
        if (Depth > std::numeric_limits<float>::max()) return false;
        auto& Cell = Candidate.Cells[I];
        Cell = {static_cast<float>(Depth),static_cast<float>(Packed)};
        if (!Valid(Cell)) return false;
    }
    Next = std::move(Candidate);
    return true;
}

bool Probe(const FField& Field, FProbe Point, FCell& Out) noexcept
{
    if (!Grid(Field.Width,Field.Height,Field.Spacing) || Point.X >= Field.Width || Point.Y >= Field.Height
        || Field.Cells.size() != std::size_t{Field.Width}*Field.Height) return false;
    const auto Cell = Field.Cells[Point.Y*Field.Width+Point.X];
    if (!Valid(Cell)) return false;
    Out = Cell;
    return true;
}

bool Displace(const FField& Field, FSurface& Out)
{
    if (!Valid(Field)) return false;
    FSurface Surface(Field.Cells.size());
    const auto Height = [&](std::uint32_t X, std::uint32_t Y){ return double(Field.Cells[Y*Field.Width+X].Depth); };
    for (std::uint32_t Y = 0; Y < Field.Height; ++Y)
    for (std::uint32_t X = 0; X < Field.Width; ++X)
    {
        const auto Left = X ? X-1 : X;
        const auto Right = std::min(X+1,Field.Width-1);
        const auto Down = Y ? Y-1 : Y;
        const auto Up = std::min(Y+1,Field.Height-1);
        const double NX = Right == Left ? 0. : (Height(Left,Y)-Height(Right,Y))/((Right-Left)*double(Field.Spacing));
        const double NY = Up == Down ? 0. : (Height(X,Down)-Height(X,Up))/((Up-Down)*double(Field.Spacing));
        const double S = 1./std::hypot(NX,NY,1.);
        const auto Index = Y*Field.Width+X;
        Surface[Index] = {float(X)*Field.Spacing,float(Y)*Field.Spacing,Field.Cells[Index].Depth,
                          float(NX*S),float(NY*S),float(S)};
    }
    Out = std::move(Surface);
    return true;
}

bool Shade(const FField& Field, FMaterial& Out)
{
    if (!Valid(Field)) return false;
    FMaterial Result(Field.Cells.size());
    for (std::size_t I = 0; I < Field.Cells.size(); ++I)
    {
        const auto Cell = Field.Cells[I];
        Result[I] = {std::min(1.f,Cell.Depth/.25f),Cell.Compaction,.95f-.5f*Cell.Compaction};
    }
    Out = std::move(Result);
    return true;
}

bool Project(const FSurface& Surface, FView Camera, FProjection& Out)
{
    const double U = Camera.RightX, V = Camera.RightY;
    if (Surface.empty() || Surface.size() > MaxCells || !(std::abs(U*U+V*V-1.) < 1.e-5)) return false;
    FProjection Result(Surface.size());
    for (std::size_t I = 0; I < Surface.size(); ++I)
    {
        const auto& P = Surface[I];
        const double Forward = -V*P.X+U*P.Y;
        const double X = U*P.X+V*P.Y, Y = .6*Forward+.8*P.Z, Z = .8*Forward-.6*P.Z;
        if (!(std::max({std::abs(X),std::abs(Y),std::abs(Z)}) <= std::numeric_limits<float>::max())
            || !std::isfinite(P.Z)) return false;
        Result[I] = {float(X),float(Y),float(Z)};
    }
    Out = std::move(Result);
    return true;
}
}
