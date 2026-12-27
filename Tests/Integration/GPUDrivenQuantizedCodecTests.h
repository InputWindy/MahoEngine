// Copyright (c) 2026 Maho Engine contributors.
#pragma once

void TestGPUDrivenQuantizedCodec()
{
    constexpr FQuantizedBounds Bounds{{-10.f, 0.f, 3.f}, {20.f, 0.f, 5.f}};
    FStaticMeshVertex V;
    V.Position[2] = 8.f;
    V.Normal[1] = 0.f;
    V.Normal[2] = -1.f;
    V.UV0[0] = -3.25f;
    V.UV0[1] = 4.5f;
    FQuantizedPosition P{0, 0, 0, 42};
    FQuantizedNormal N;
    FQuantizedUV UV;
    CHECK(QuantizeVertex(V, Bounds, P, N, UV));
    CHECK(P.X == 32768 && P.Y == 0 && P.Z == 65535 && P.Pad == 0);
    CHECK(N.X == 32767 && N.Y == 32767 && DecodeQuantizedNormal(N)[2] == -1.f);
    CHECK(UV.X == 0xc280 && UV.Y == 0x4480);
    const auto Before = DecodeQuantizedPosition(P, Bounds);
    P.Pad = 65535;
    CHECK(DecodeQuantizedPosition(P, Bounds) == Before);
    CHECK(Before[1] == 0.f && Before[2] == 8.f);
    CHECK(QuantizePosition(V.Position, Bounds, P) && P.Pad == 0);

    // A rejected attribute may be the last one in the stream. None of the
    // caller's pre-existing records may be replaced, including the domain.
    const auto Reject = [](const FStaticMeshVertex& Bad, const FQuantizedBounds& Domain)
    {
        FQuantizedPosition Pos{1, 2, 3, 4};
        FQuantizedNormal Normal{-5, 6};
        FQuantizedUV Tex{7, 8};
        CHECK(!QuantizeVertex(Bad, Domain, Pos, Normal, Tex));
        CHECK(Pos.X == 1 && Pos.Y == 2 && Pos.Z == 3 && Pos.Pad == 4);
        CHECK(Normal.X == -5 && Normal.Y == 6 && Tex.X == 7 && Tex.Y == 8);
    };
    constexpr float Max = std::numeric_limits<float>::max();
    constexpr float NaN = std::numeric_limits<float>::quiet_NaN();
    constexpr float Inf = std::numeric_limits<float>::infinity();
    for (float Bad : {NaN, Inf, -Inf})
    {
        auto Broken = V;
        Broken.Position[2] = Bad;
        Reject(Broken, Bounds);
        Broken = V;
        Broken.Normal[1] = Bad;
        Reject(Broken, Bounds);
        Broken = V;
        Broken.UV0[1] = Bad;
        Reject(Broken, Bounds);
        auto Domain = Bounds;
        Domain.Min[0] = Bad;
        Reject(V, Domain);
        Domain = Bounds;
        Domain.Extent[1] = Bad;
        Reject(V, Domain);
    }
    auto Broken = V;
    Broken.Normal[2] = 0.f;
    Reject(Broken, Bounds);
    Broken = V;
    Broken.UV0[0] = 65520.f;
    Reject(Broken, Bounds);
    Broken.UV0[0] = -65520.f;
    Reject(Broken, Bounds);
    Broken = V;
    Broken.Position[0] = -11.f;
    Reject(Broken, Bounds);
    Broken.Position[0] = 11.f;
    Reject(Broken, Bounds);
    Broken = V;
    Broken.Position[1] = 1.f;
    Reject(Broken, Bounds);
    P = {1, 2, 3, 4};
    CHECK(!QuantizePosition(Broken.Position, Bounds, P));
    CHECK(P.X == 1 && P.Y == 2 && P.Z == 3 && P.Pad == 4);
    auto Domain = Bounds;
    Domain.Extent[2] = -1.f;
    Reject(V, Domain);
    Domain = Bounds;
    Domain.Min[0] = Domain.Extent[0] = Max;
    Broken = V;
    Broken.Position[0] = Max;
    Reject(Broken, Domain);
    Domain.Min[0] = -Max;
    Reject(Broken, Domain);

    // Delta*65535 and the normal's L1 norm both overflow binary32 here.
    auto Large = V;
    Large.Normal[0] = Large.Normal[1] = Large.Normal[2] = Max;
    Large.UV0[1] = std::nextafter(65520.f, 0.f);
    CHECK(QuantizeVertex(Large, Domain, P, N, UV) && P.X == 65535 && UV.Y == 0x7bff);
    CHECK(DecodeQuantizedPosition(P, Domain)[0] == 0.f);
    CHECK(std::abs(DecodeQuantizedNormal(N)[2] - 1.f / std::sqrt(3.f)) < .0001f);
    Large = V;
    Large.Normal[2] = std::numeric_limits<float>::min();
    CHECK(QuantizeVertex(Large, Bounds, P, N, UV) && N.X == 0 && N.Y == 0);
    Domain.Min[0] = -1.f;
    Large.Position[0] = .3f; // The producer's binary32 extent rounds inward.
    Domain.Extent[0] = Large.Position[0] - Domain.Min[0];
    CHECK(static_cast<double>(Large.Position[0]) - Domain.Min[0] > Domain.Extent[0]);
    CHECK(QuantizePosition(Large.Position, Domain, P) && P.X == 65535);

    // Independent binary16 reference. Sweep every finite code with both
    // signs, every adjacent midpoint, and its two binary32 neighbours.
    const auto Reference = [](unsigned Code)
    {
        const auto Exponent = static_cast<int>(Code >> 10);
        const auto Mantissa = (Code & 1023u) + (Exponent ? 1024u : 0u);
        return std::ldexp(static_cast<float>(Mantissa), Exponent ? Exponent - 25 : -24);
    };
    const auto CheckUV = [&](float Value, unsigned Expected)
    {
        V.UV0[0] = Value;
        V.UV0[1] = -Value;
        CHECK(QuantizeVertex(V, Bounds, P, N, UV));
        CHECK(UV.X == Expected && UV.Y == (Expected | 0x8000u));
    };
    for (unsigned Code = 0; Code <= 0x7bffu; ++Code)
    {
        const float Exact = Reference(Code);
        CheckUV(Exact, Code);
        const auto Decoded = DecodeQuantizedUV(UV);
        CHECK(Decoded[0] == Exact && Decoded[1] == -Exact);
        CHECK(!std::signbit(Decoded[0]) && std::signbit(Decoded[1]));
        if (Code == 0x7bffu) break;
        const float Mid = (Exact + Reference(Code + 1)) * .5f;
        CheckUV(std::nextafter(Mid, 0.f), Code);
        CheckUV(Mid, Code + (Code & 1u));
        CheckUV(std::nextafter(Mid, 65504.f), Code + 1);
    }

    // Exercise every position code and both hemispheres of the normal map.
    constexpr FQuantizedBounds Grid{{0.f, 0.f, -1.f}, {65535.f, 1.f, 2.f}};
    const auto Start = std::chrono::steady_clock::now();
    float MaxError = 0.f;
    for (unsigned I = 0; I < 65536u; ++I)
    {
        V.Position[0] = static_cast<float>(I);
        V.Position[1] = V.Position[0] / 65535.f;
        V.Position[2] = V.Position[1] * 2.f - 1.f;
        V.Normal[0] = static_cast<float>(static_cast<int>((I * 28933u) & 65535u) - 32768);
        V.Normal[1] = static_cast<float>(static_cast<int>((I * 31987u + 345u) & 65535u) - 32768);
        V.Normal[2] = static_cast<float>(I) - 32768.f;
        CHECK(QuantizeVertex(V, Grid, P, N, UV));
        CHECK(P.X == I && P.Y == I && P.Z == I && P.Pad == 0);
        CHECK(N.X != -32768 && N.Y != -32768);
        const auto Point = DecodeQuantizedPosition(P, Grid);
        const auto Unit = DecodeQuantizedNormal(N);
        const float Length = std::sqrt(V.Normal[0] * V.Normal[0] + V.Normal[1] * V.Normal[1]
                                     + V.Normal[2] * V.Normal[2]);
        CHECK(std::abs(Point[0] - V.Position[0]) < .01f);
        for (unsigned Axis = 0; Axis < 3; ++Axis)
        {
            CHECK(Axis == 0 || std::abs(Point[Axis] - V.Position[Axis]) < 2.e-7f);
            const float Error = std::abs(Unit[Axis] - V.Normal[Axis] / Length);
            CHECK(Error < .0001f);
            MaxError = std::max(MaxError, Error);
        }
    }
    const auto Ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - Start);
    std::printf("GPUDriven codec 65536 vertex round trips with checks %.3f ms, max normal error %.7f\n",
                Ms.count(), MaxError);
}
