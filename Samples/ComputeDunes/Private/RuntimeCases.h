// Copyright (c) 2026 Maho Engine contributors.
#pragma once

bool Grid()
{
    using ComputeField::LocateTriangleBC;
    ComputeField::FGridTriangle Triangle;
    CHECK(LocateTriangleBC(4, 3, 2.75f, 1.75f, Triangle));
    CHECK((Triangle.Indices == std::array<std::size_t, 3>{10, 7, 11}));
    CHECK(Triangle.Mix(1.f, 0.f, 1.f) == .75f);
    CHECK(LocateTriangleBC(4, 3, 3.f, 2.f, Triangle) && Triangle.Weights[2] == 1.f);
    CHECK(!LocateTriangleBC(1, 2, 0.f, 0.f, Triangle));
    CHECK(!LocateTriangleBC(4, 3, 0.f, -1.f, Triangle));
    CHECK(!LocateTriangleBC(UINT32_MAX, 2, 4294967296.f, 0.f, Triangle));
    CHECK(!LocateTriangleBC(4, 3, 0.f, std::numeric_limits<float>::infinity(), Triangle));
    CHECK(Triangle.Weights[2] == 1.f);

    FField State;
    CHECK(Advance(Generate(), FirstStep(), State));
    FCell Probe;
    CHECK(SampleAt(State, 8.5f, 8.5f, Probe) && std::abs(Probe.Height - .53139651f) < 1.e-6f);
    const auto& Cells = State.Cells;
    const auto Bilinear = (Cells[Center].Height + Cells[Center + 1].Height + Cells[Center + Side].Height
                          + Cells[Center + Side + 1].Height) * .25f;
    CHECK(std::abs(Probe.Height - Bilinear) > .017f);
    // Give the second attribute an independent non-planar pattern.
    for (std::size_t I = 0; I < Cells.size(); ++I)
        State.Cells[I].Wetness = static_cast<float>((I * I) % 17) / 16.f;
    for (unsigned Y = 0; Y + 1 < Side; ++Y)
    for (unsigned X = 0; X + 1 < Side; ++X)
    for (const auto P : {FPoint{.125f, .25f}, FPoint{.5f, .5f}, FPoint{.875f, .625f}, FPoint{1.f, 1.f}})
    {
        const auto I = Y * Side + X;
        const auto Plane = [&](float FCell::* Member)
        {
            const auto A = Cells[I].*Member, B = Cells[I + 1].*Member;
            const auto C = Cells[I + Side].*Member, D = Cells[I + Side + 1].*Member;
            return P.X + P.Y <= 1.f ? A + P.X * (B - A) + P.Y * (C - A)
                                    : D + (1.f - P.X) * (C - D) + (1.f - P.Y) * (B - D);
        };
        CHECK(SampleAt(State, static_cast<float>(X) + P.X, static_cast<float>(Y) + P.Y, Probe));
        CHECK(std::abs(Probe.Height - Plane(&FCell::Height)) < 1.e-6f);
        CHECK(std::abs(Probe.Wetness - Plane(&FCell::Wetness)) < 1.e-6f);
    }
    return true;
}

bool RejectCorruption(FDuneRuntime& World, const std::vector<std::byte>& Bytes)
{
    const auto Held = World.Current();
    CHECK(!World.Restore({4, 35}, Bytes));
    auto Bad = Bytes;
    Bad[44] ^= std::byte{1};
    CHECK(!World.Restore({}, Bad));
    Bad.resize(MaxCheckpointBytes + 1);
    CHECK(!World.Restore({}, Bad));
    // Bypass the checksum to exercise schema, chronology, grid, event count
    // and trailing data validation independently. The source has four inputs.
    constexpr unsigned Prints = 44 + Side * Side * 8 + 8;
    for (const auto Offset : {0u, 4u, 8u, 16u, 20u, 24u, 32u, 40u, 47u, Prints, 0xffffu})
    {
        Bad = Bytes;
        Bad.resize(Bad.size() - 8);
        if (Offset == 0xffffu) Bad.push_back(std::byte{0});
        else if (Offset == 47u) Bad[Offset] = std::byte{0xff};
        else if (Offset == Prints) Bad[Offset] = std::byte{MaxPrints + 1};
        else Bad[Offset] ^= std::byte{1};
        FAssetBinaryWriter Writer(Bad);
        Writer.WriteU64(ComputeAssetHash64(Bad.data(), Bad.size()));
        CHECK(!World.Restore({}, Bad) && World.Current() == Held);
    }
    return true;
}

bool Persistent()
{
    FDuneRuntime World, Other;
    FDust Direct, Joined;
    std::vector<std::byte> Bytes, Repacked;
    CHECK(!World.Current() && !World.Prepare(1, {}) && !World.Save(Bytes));
    CHECK(World.Reset({}) && World.Save(Bytes) && Other.Restore({}, Bytes));
    CHECK(Joined.Restore(Other.History(), *Other.Current()) && Joined.Grains().empty());
    const auto Original = World.Current();
    CHECK(!World.Reset({4, 35}, Original) && World.Current() == Original);
    CHECK(!World.Prepare(0, {}) && !World.Prepare(2, {}) && !World.Prepare(1, {2.f, 0.f, {}}));
    const auto Foreign = Other.Prepare(1, WalkStep(1));
    CHECK(Foreign);
    auto Reference = Generate();
    std::weak_ptr<const FField> First;
    const std::array Probes{FPoint{8.5f, 8.5f}, FPoint{16.f, 0.f}, FPoint{1.5f, 4.75f}};
    const std::array Reverse{Probes[2], Probes[1], Probes[0]};
    std::array<FCell, Probes.size()> A{}, B{};
    for (std::uint64_t Step = 1; Step <= 4096; ++Step)
    {
        const auto Input = WalkStep(Step);
        FField Expected;
        CHECK(Advance(Reference, Input, Expected));
        const auto Before = World.Current();
        auto Candidate = World.Prepare(Step, Input);
        CHECK(Candidate && *Candidate == Expected && World.Current() == Before);
        if (Step == 1 || Step % 127 == 0)
        {
            CHECK(!World.Prepare(Step, Input) && !World.Save(Bytes));
            CHECK(!World.Cancel(Foreign) && !World.Confirm(Foreign));
            const auto Stale = Candidate;
            CHECK(World.Cancel(Stale) && World.Current() == Before);
            Candidate = World.Prepare(Step, Input);
            CHECK(Candidate && *Candidate == *Stale && Candidate != Stale);
            CHECK(!World.Confirm(Stale) && !World.Cancel(Stale));
        }
        CHECK(World.Confirm(Candidate) && !World.Confirm(Candidate) && World.Current() == Candidate);
        if (Step == 1) First = Candidate;
        if (Step == 32) CHECK(First.expired());
        if (Step <= 128)
        {
            unsigned Dirty{};
            for (std::size_t I = 0; I < Expected.Cells.size(); ++I)
                if (Expected.Cells[I] != Reference.Cells[I]) ++Dirty;
            CHECK(Dirty && Dirty <= 9);
        }
        CHECK(World.Query(Probes, A) && World.Query(Reverse, B));
        CHECK(std::equal(A.begin(), A.end(), B.rbegin()));
        CHECK(B[1] == Expected.Cells[Side - 1]);
        CHECK(World.History().Inputs.size() == std::min<std::uint64_t>(Step, DustLifetime));
        CHECK(World.History().Base.Step == Step - World.History().Inputs.size());
        CHECK(Direct.Advance(Expected, Input));
        if (Step <= 4 || Step % 127 == 0)
        {
            CHECK(World.Save(Bytes) && Bytes.size() <= MaxCheckpointBytes);
            CHECK(Other.Restore({}, Bytes) && !Other.Confirm(Foreign));
            CHECK(Joined.Restore(Other.History(), *Other.Current()));
        }
        else
        {
            CHECK(Other.Confirm(Other.Prepare(Step, Input)));
            CHECK(Joined.Advance(*Other.Current(), Input));
        }
        CHECK(*Other.Current() == Expected && std::ranges::equal(Direct.Grains(), Joined.Grains()));
        Reference = Expected;
    }
    CHECK(*Original == Generate());
    CHECK(World.Save(Bytes) && Other.Save(Repacked) && Bytes == Repacked);
    CHECK(Bytes.size() == 44 + Side * Side * 8 + DustLifetime * (12 + MaxPrints * 12) + 8);
    CHECK(RejectCorruption(World, Bytes));
    const auto Held = A;
    auto Invalid = Probes;
    Invalid.back().Y = 17.f;
    CHECK(!World.Query(Invalid, A) && Held == A);
    std::array<FPoint, MaxProbes + 1> AllPoints{};
    std::array<FCell, MaxProbes + 1> AllResults{};
    CHECK(!World.Query(AllPoints, AllResults) && !World.Query(Probes, AllResults));
    CHECK(World.Query(std::span(AllPoints).first(MaxProbes), std::span(AllResults).first(MaxProbes)));
    const FRecipe NewRecipe{4, 35};
    const auto Old = World.Prepare(4097, {});
    CHECK(Old && World.Reset(NewRecipe) && !World.Confirm(Old));
    CHECK(*World.Current() == Generate(NewRecipe) && !World.Restore(NewRecipe, Bytes));
    CHECK(Joined.Restore(World.History(), *World.Current()) && Joined.Grains().empty());
    CHECK(World.Confirm(World.Prepare(1, FirstStep())) && Joined.Advance(*World.Current(), FirstStep()));
    CHECK(!Joined.Grains().empty());
    return true;
}

// Consumer process receives a checkpoint only. FirstStep and the following
// calm step are evaluated separately to check the restored field and grains.
bool Join(const std::filesystem::path& Path)
{
    const auto Size = std::filesystem::file_size(Path);
    CHECK(Size && Size <= MaxCheckpointBytes);
    std::ifstream File(Path, std::ios::binary);
    std::vector<std::byte> Bytes(static_cast<std::size_t>(Size));
    CHECK(File.read(reinterpret_cast<char*>(Bytes.data()), static_cast<std::streamsize>(Size)));
    FDuneRuntime World;
    FDust Late, Direct;
    FField A, B;
    CHECK(World.Restore({}, Bytes) && World.Current()->Step == 2);
    CHECK(Advance(Generate(), FirstStep(), A) && Advance(A, {}, B));
    CHECK(Direct.Advance(A, FirstStep()) && Direct.Advance(B, {}));
    CHECK(*World.Current() == B && Late.Restore(World.History(), B));
    CHECK(Late.Grains().size() == 9 && std::ranges::equal(Direct.Grains(), Late.Grains()));
    std::puts("joined step=2 grains=9");
    return true;
}
