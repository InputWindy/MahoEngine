// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeGraph/Expression.h>
#include <ComputeRDG/Record.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <StreamingCore/Readback.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace
{
using namespace Maho;
namespace Expr = Maho::Compute::Expr;
using FRing = Streaming::FStreamingReadbackRing;
using U = std::uint32_t;
#define CHECK(X) do { if (!(X)) throw std::runtime_error(#X); } while (false)

// Compile once. The unrequested output must require neither a host value nor a shader binding.
std::string BuildWave(Expr::FProgram& Program)
{
    Expr::FBuilder B;
    const auto X = B.Argument("X", 3);
    const auto R = B.Capture("Radius");
    const auto K = B.Capture("Strength");
    const auto W = B.Capture("Width");
    const auto D = Length(X);
    const auto Weight = K * Saturate(1.f - Abs(D - R) / Max(Abs(W), 0.125f));
    B.Output("Squared", Dot(X, X));
    B.Output("Kick", X * (Weight / Max(D, 0.125f)));
    B.Output("Unused", X * B.Capture("UnusedGain"));
    B.Output("Weight", Weight);

    std::string Code, Error;
    if (!B.Compile({"Weight", "Kick", "Squared"}, Program, Error)) throw std::runtime_error(Error);
    CHECK(Program.Inputs().size() == 4 && Program.Outputs().size() == 3);
    for (const auto& Input : Program.Inputs()) CHECK(Input.Name != "UnusedGain");
    CHECK(!Program.EmitGLSL({{"X", 3, "v"}, {"Strength", 1, "gain"}, {"Radius", 1, "radius"}},
                            {"weight", "kick", "squared"}, Code, Error));
    if (!Program.EmitGLSL({{"Width", 1, "width"}, {"X", 3, "v"}, {"Strength", 1, "gain"},
                           {"Radius", 1, "radius"}}, {"weight", "kick", "squared"}, Code, Error))
        throw std::runtime_error(Error);
    return Code;
}

struct FWave
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Points)
        MAHO_WRITE_BUFFER(Results)
        MAHO_SHADER_VALUE(U, Count)
        MAHO_SHADER_VALUE(float, Radius)
        MAHO_SHADER_VALUE(float, Strength)
        MAHO_SHADER_VALUE(float, Width)
    MAHO_END_SHADER_PARAMETERS()

    using FSourceInputs = std::string;
    static std::string BuildSource(const FSourceInputs& Body)
    {
        return R"glsl(#version 450
#include <Maho/Parameters.glsl>
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i >= Params.Count) return;
    vec3 v = vec3(uintBitsToFloat(Points[3u*i]), uintBitsToFloat(Points[3u*i+1u]),
                  uintBitsToFloat(Points[3u*i+2u]));
    float radius = Params.Radius, gain = Params.Strength, width = Params.Width;
    float weight, squared;
    vec3 kick;
)glsl" + Body + R"glsl(
    Results[5u*i] = floatBitsToUint(weight);
    Results[5u*i+1u] = floatBitsToUint(kick.x);
    Results[5u*i+2u] = floatBitsToUint(kick.y);
    Results[5u*i+3u] = floatBitsToUint(kick.z);
    Results[5u*i+4u] = floatBitsToUint(squared);
}
)glsl";
    }
};

struct FSettings { float Radius, Strength, Width; };
constexpr FSettings Waves[]{
    {2.f, 1.25f, 1.f}, {2.f, -0.75f, 0.5f}, {0.f, 3.f, 0.f},
    {1.f, -2.f, -0.25f}, {2.f, 0.f, 1.f}, {2.f, 1.25f, 1.f}
};
constexpr U PointCount = 131;
using FPoint = std::array<float, 3>;
constexpr auto Points = []
{
    std::array<FPoint, PointCount> P{{
        {0,0,0}, {0.0625f,0,0}, {-0.125f,0,0}, {0.999f,0,0}, {1,0,0}, {1.001f,0,0},
        {-1.5f,0,0}, {1.999f,0,0}, {2,0,0}, {2.001f,0,0}, {2.5f,0,0}, {2.999f,0,0},
        {3,0,0}, {3.001f,0,0}, {0,-2,0}, {0,0,-2}, {-1.2f,1.6f,0}, {8,-8,8}
    }};
    for (U I = 18; I < PointCount; ++I)
        P[I] = {(int(I % 37) - 18) / 8.f, (int(I % 11) - 5) / 4.f, (int(I % 23) - 11) / 8.f};
    return P;
}();
using FResults = std::array<float, 5 * PointCount>;
constexpr FRHIBufferDesc Download{sizeof(FResults), ERHIBufferUsage::TransferDst,
    ERHIMemoryUsage::GpuToCpu, "Wave.Readback"};

// Independent double-precision oracle catches mistakes common to both expression backends.
void Compare(const Expr::FProgram& Program, FRing& Ring, FRing::FTicket Ticket, FSettings S)
{
    FResults GPU{};
    auto Bytes = std::as_writable_bytes(std::span(GPU));
    const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    FRing::EResult Status;
    do
    {
        Status = Ring.Poll(Ticket, Bytes);
        if (Status == FRing::EResult::Pending) std::this_thread::yield();
    } while (Status == FRing::EResult::Pending && std::chrono::steady_clock::now() < Deadline);
    CHECK(Status == FRing::EResult::Ready && Ring.Poll(Ticket, Bytes) == FRing::EResult::Invalid);

    std::string Error;
    for (U I = 0; I < PointCount; ++I)
    {
        const auto [X, Y, Z] = Points[I];
        const std::array<Expr::FValue, 4> Args{Expr::FValue(X,Y,Z), S.Radius, S.Strength, S.Width};
        std::array<Expr::FValue, 3> Out{};
        if (!Program.Evaluate(Args, Out, Error)) throw std::runtime_error(Error);
        CHECK(Out[0].Width == 1 && Out[1].Width == 3 && Out[2].Width == 1);
        const float CPU[]{Out[0].Data[0], Out[1].Data[0], Out[1].Data[1], Out[1].Data[2], Out[2].Data[0]};
        const double D2 = double(X)*X + double(Y)*Y + double(Z)*Z;
        const double D = std::sqrt(D2);
        const double T = std::abs(D - S.Radius) / std::max(0.125, std::abs(double(S.Width)));
        const double Weight = S.Strength * std::clamp(1.0 - T, 0.0, 1.0);
        const double Scale = Weight / std::max(D, 0.125);
        const double Ref[]{Weight, X*Scale, Y*Scale, Z*Scale, D2};
        for (U J = 0; J < 5; ++J)
        {
            const auto G = GPU[5*I + J], C = CPU[J];
            const auto Limit = 3e-5 + 2e-5 * std::abs(Ref[J]);
            if (!(std::abs(G - C) <= Limit && std::abs(G - Ref[J]) <= Limit && std::abs(C - Ref[J]) <= Limit))
            {
                std::fprintf(stderr, "wave=(%g,%g,%g) point=%u channel=%u GPU=%g CPU=%g reference=%g\n",
                    S.Radius, S.Strength, S.Width, I, J, G, C, Ref[J]);
                CHECK(false);
            }
        }
    }
}

class FExpressionDeviceCases final : public FEngineBase
{
    void Run(IRDGService& Graphs, const TComputePipeline<FWave>& Pipeline, const Expr::FProgram& Program, FRing& Ring)
    {
        FRing::FTicket Prior{};
        FSettings Previous{};
        for (auto S : Waves)
        {
            FRDGBuilder Graph(Graphs, {ERDGQueuePolicy::AllowAsyncCompute, false});
            CHECK(Graph && !Graph.GetPresentSource().IsValid());
            const auto Input = Graph.CreateTransientBuffer({sizeof(Points), ERHIBufferUsage::Storage,
                ERHIMemoryUsage::CpuToGpu, "Wave.Points"}, std::as_bytes(std::span(Points)));
            const auto Output = Graph.CreateTransientBuffer({sizeof(FResults),
                ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc, ERHIMemoryUsage::GpuOnly, "Wave.Output"});
            CHECK(Input.IsValid() && Output.IsValid());
            const FWave::FParameters Params{Input, Output, PointCount, S.Radius, S.Strength, S.Width};
            CHECK(Graph.AddPass("Wave.Apply", Pipeline, Params, Dispatch2D({PointCount, 1}), ERDGPassFlags::AsyncCompute));
            const auto Ticket = Ring.Acquire(sizeof(FResults));
            CHECK(Ticket && ComputeRDG::RecordReadback(Graph.View(), Output, Ticket.Destination, Download));
            const auto Execution = Graph.Execute(TaskSystem());
            CHECK(Execution && Ring.Commit(Ticket, Execution));
            TaskSystem().Wait(Execution.Task);
            CHECK(Execution.GetStatus() == ERDGSubmitStatus::Accepted && Graphs.GetLastCompileStats().ExecutedPassCount == 2);
            if (Prior) Compare(Program, Ring, Prior, Previous);
            Prior = Ticket;
            Previous = S;
        }
        Compare(Program, Ring, Prior, Previous);
        std::printf("ComputeExpressionDevice waves=%zu points=%u channels=5 checked=%zu mismatch=0\n",
            std::size(Waves), PointCount, std::size(Waves)*PointCount*5);
    }

    int OnRun() override
    {
        auto Device = GetRHI();
        auto Compiler = GetShaderCompiler();
        auto Graphs = GetRDGService();
        if (!Device || !Graphs || !Compiler) return 1;
        FRHIInitDesc Init{};
        Init.FramesInFlight = 2;
        Init.ParallelWorkerSlots = WorkerPool().GetParallelSlotCount();
        if (!Device->Initialize(std::move(Init))) return 1;
        bool Ok = false;
        std::array<FRHIBufferHandle, 2> Downloads{};
        try
        {
            CHECK(!Device->HasPresentationSurface() && Graphs->Initialize(WorkerPool()));
            CHECK(Graphs->GetSlotCount() == 2 && TaskSystem().Advance(1).Frame == 1);
            for (auto& B : Downloads) CHECK((B = Device->CreateBuffer(Download)).IsValid());
            Expr::FProgram Program;
            std::string Error;
            const auto Shader = Compiler->CompileCompute<FWave>(BuildWave(Program), Error);
            if (!Shader) throw std::runtime_error(Error);
            const auto Pipeline = Graphs->GetOrCreateComputePipeline(Shader);
            CHECK(Pipeline.IsValid());
            FRing Ring(*Device, Downloads, sizeof(FResults));
            Run(*Graphs, Pipeline, Program, Ring);
            Ok = true;
        }
        catch (const std::exception& E) { std::fprintf(stderr, "ComputeExpressionDevice: %s\n", E.what()); }
        catch (...) { std::fprintf(stderr, "ComputeExpressionDevice: unexpected failure\n"); }
        if (Graphs->IsInitialized() && !Graphs->WaitForSubmissions()) Ok = false;
        if (Device->WaitIdle())
        {
            for (auto B : Downloads) if (B.IsValid()) Device->DestroyBuffer(B);
        }
        else Ok = false;
        Graphs->Shutdown();
        const auto Counters = Device->GetCounters();
        Device->ShutdownDevice();
        return Ok && !Counters.ValidationErrors && !Counters.ValidationWarnings ? 0 : 1;
    }
};
}
MAHO_IMPLEMENT_ENGINE(FExpressionDeviceCases)
