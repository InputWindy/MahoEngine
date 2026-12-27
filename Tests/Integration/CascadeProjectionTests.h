// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ShadowRenderFeature/CascadeProjection.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>

namespace Maho::Tests
{
inline void CheckCascadeProjections()
{
    using Shadow::BuildCascadeProjections;
    using Shadow::FCascadeProjectionInput;
    const auto Check = [](bool Value, const char* Message)
    {
        if (!Value) throw std::runtime_error(Message);
    };
    constexpr std::array Ends{2.f, 8.f, 32.f, 128.f};
    constexpr FShaderFloat3 Eye{37, -21, 93};
    constexpr FShaderFloat3 Sun{.6f, 0, -.8f};
    constexpr float Start = .125f, End = 128.f, Extension = 32.f;
    std::array<FShaderMatrix4, 4> Projections{};
    const auto Clip = [&](const FShaderMatrix4& M, FShaderFloat3 P)
    {
        FShaderFloat3 V{};
        for (std::size_t I = 0; I < V.size(); ++I)
            V[I] = M[I] * P[0] + M[4 + I] * P[1] + M[8 + I] * P[2] + M[12 + I];
        Check(M[3] == 0 && M[7] == 0 && M[11] == 0 && M[15] == 1
            && std::abs(V[0]) <= .97f && std::abs(V[1]) <= .97f && V[2] >= 0 && V[2] <= 1,
            "CSM receiver or upstream caster outside the shader coverage");
        return V;
    };

    // Off-centre perspective looking along +X. Reconstruct the expected
    // world corners analytically, independently of the production fitter.
    FCascadeProjectionInput Input{{}, Eye, Sun, Ends, Extension, 512};
    for (int Mode = 0; Mode < 3; ++Mode)
    {
        Input.ReverseZ = Mode != 0;
        const float Z = Mode == 2 ? 0.f : (Input.ReverseZ ? -Start : End) / (End - Start);
        const float Offset = Input.ReverseZ ? Start * (1.f - Z) : -Start * Z;
        const float Sy = Mode == 1 ? -2.f : 2.f;
        Input.ViewProjection = {.25f, -.125f, Z, 1, 0, Sy, 0, 0, 1, 0, 0, 0,
            -.25f * Eye[0] - Eye[2], .125f * Eye[0] - Sy * Eye[1], Offset - Z * Eye[0], -Eye[0]};
        Check(BuildCascadeProjections(Input, Projections), "CSM rejected a perspective projection");
        for (std::size_t I = 0; I < Ends.size(); ++I)
        {
            const auto& M = Projections[I];
            for (float D : {I ? Ends[I - 1] : Start, Ends[I]})
            for (float U : {-1.f, 1.f})
            for (float V : {-1.f, 1.f})
            {
                FShaderFloat3 P{Eye[0] + D, Eye[1] + (V + .125f) * D / Sy, Eye[2] + (U - .25f) * D};
                const auto Receiver = Clip(M, P);
                for (std::size_t K = 0; K < P.size(); ++K) P[K] -= Extension * Sun[K];
                const auto Caster = Clip(M, P);
                Check(Caster[2] < Receiver[2] && std::abs(Receiver[0] - Caster[0]) < 1.e-5f
                    && std::abs(Receiver[1] - Caster[1]) < 1.e-5f, "CSM forward depth or light basis changed");
            }
        }
    }

    // Check texel stability, including a light parallel to the reference up.
    const auto Ortho = [&](float X, bool Reverse)
    {
        FCascadeProjectionInput O{{.5f,0,0,0, 0,.5f,0,0, 0,0,Reverse ? .125f : -.125f,0,
            -.5f * X,0,Reverse ? 1.f : 0.f,1}, {X,0,0}, {0,0,-1},
            std::span(Ends).first(1), 0, 128, Reverse};
        FShaderMatrix4 M{};
        Check(BuildCascadeProjections(O, std::span(&M, 1)), "CSM rejected a parallel projection");
        (void)Clip(M, {X + 2.f, 2, -Ends[0]});
        return M;
    };
    const auto A = Ortho(0, true);
    Check(A == Ortho(0, false) && A == Ortho(.001f, true), "CSM unstable across depth mode or subtexel motion");
    const float Texel = 2.f / (128.f * std::hypot(A[0], A[1]));
    const auto B = Ortho(Texel, true);
    Check(std::abs(std::hypot(B[12] - A[12], B[13] - A[13]) - 2.f / 128.f) < 1.e-6f,
        "CSM one-texel motion did not advance by one texel");

    const auto Saved = Projections;
    const auto Reject = [&](FCascadeProjectionInput Bad)
    {
        Check(!BuildCascadeProjections(Bad, Projections) && Saved == Projections,
            "CSM accepted malformed projection input or modified the previous result");
    };
    constexpr float NaN = std::numeric_limits<float>::quiet_NaN();
    constexpr float Inf = std::numeric_limits<float>::infinity();
    auto Bad = Input;
    Bad.ViewProjection[10] = NaN; Reject(Bad);
    Bad.ViewProjection = {}; Reject(Bad);
    Bad = Input; Bad.ViewProjection[6] = .1f; Reject(Bad);
    Bad = Input; Bad.Camera[0] += 1; Reject(Bad);
    Bad = Input; Bad.Direction = {}; Reject(Bad);
    Bad.Direction[2] = Inf; Reject(Bad);
    Bad = Input; Bad.ReverseZ = false; Reject(Bad);
    Bad = Input; Bad.CasterExtension = -1; Reject(Bad);
    Bad.CasterExtension = Inf; Reject(Bad);
    Bad = Input; Bad.TileResolution = 0; Reject(Bad);
    Bad.TileResolution = UINT32_MAX; Reject(Bad);
    Bad = Input; Bad.Distances = std::span(Ends).first(3); Reject(Bad);
    auto InvalidEnds = Ends;
    Bad.Distances = InvalidEnds;
    InvalidEnds[0] = .0625f; Reject(Bad);
    InvalidEnds = Ends;
    InvalidEnds[3] = Ends[2]; Reject(Bad);
    InvalidEnds[3] = NaN; Reject(Bad);
    InvalidEnds[3] = std::numeric_limits<float>::max(); Reject(Bad);
    Bad.Distances = {};
    Check(!BuildCascadeProjections(Bad, {}), "CSM accepted zero levels");
    constexpr std::array TooMany{1.f, 2.f, 3.f, 4.f, 5.f};
    std::array<FShaderMatrix4, 5> Five{};
    Bad.Distances = TooMany;
    Check(!BuildCascadeProjections(Bad, Five), "CSM accepted five levels");

    constexpr unsigned Count = 4096;
    auto Begin = std::chrono::steady_clock::now();
    double Sum = 0;
    for (unsigned I = 0; I < Count; ++I)
    {
        Input.Direction = {float(I % 71) / 35.f - 1.f, float(I % 67) / 33.f - 1.f, -1};
        Check(BuildCascadeProjections(Input, Projections), "CSM failed on a moving light");
        Sum += Projections[I % Ends.size()][14];
    }
    const auto Elapsed = std::chrono::steady_clock::now() - Begin;
    Check(std::isfinite(Sum), "CSM non-finite depth");
    std::printf("CSM fit levels=4 views=%u cpu_avg_us=%.3f checksum=%.3f\n", Count,
        std::chrono::duration<double, std::micro>(Elapsed).count() / Count, Sum);
}
} // namespace Maho::Tests
