// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeFieldRDG/Water.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <StreamingCore/Readback.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <utility>

namespace Maho::ComputeTest
{
using namespace ComputeField;
using namespace ComputeRDG;
using namespace ComputeFieldRDG;
using FRing = Streaming::FStreamingReadbackRing;

#define CHECK(Expr) do { if (!(Expr)) { \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #Expr); \
    throw std::runtime_error(#Expr); } } while (false)

constexpr FRHIExtent2D Size{29,13}; // Partial workgroups on both axes.
constexpr std::size_t Bytes = Size.Width * Size.Height * sizeof(FCell);
constexpr FRHIBufferDesc DeviceDesc{Bytes, ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc,
    ERHIMemoryUsage::GpuOnly, "Water.Resident"};
constexpr FRHIBufferDesc ReadbackDesc{Bytes, ERHIBufferUsage::TransferDst,
    ERHIMemoryUsage::GpuToCpu, "Water.Result"};

// Test-only polling with a deadline. Completion of the CPU submission alone
// does not give us permission to inspect the destination.
inline FField ReadCompleted(FRing& Ring, const FRing::FTicket& Ticket, std::uint32_t Step)
{
    using E = FRing::EResult;
    auto Field = MakeField(Size.Width, Size.Height);
    Field.Step = Step;
    const auto Data = std::as_writable_bytes(std::span(Field.Cells));
    const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    E Status;
    do
    {
        Status = Ring.Poll(Ticket, Data);
        if (Status == E::Pending) std::this_thread::yield();
    } while (Status == E::Pending && std::chrono::steady_clock::now() < Deadline);
    CHECK(Status == E::Ready && Ring.Poll(Ticket, Data) == E::Invalid && IsValid(Field));
    return Field;
}

inline float MaxError(const FField& Field, const FField& Expected)
{
    CHECK(Field.Step == Expected.Step && Field.Width == Expected.Width && Field.Height == Expected.Height);
    CHECK(IsValid(Field) && IsValid(Expected));
    float Error = 0;
    for (std::size_t I=0; I<Field.Cells.size(); ++I)
    {
        const auto& A = Field.Cells[I];
        const auto& B = Expected.Cells[I];
        Error = std::max({Error, std::abs(A.Height-B.Height), std::abs(A.Velocity-B.Velocity)});
        if (Error > SampleTolerance)
        {
            std::fprintf(stderr, "step=%u cell=%zu GPU=(%g,%g) CPU=(%g,%g)\n",
                Expected.Step, I, A.Height, A.Velocity, B.Height, B.Velocity);
            CHECK(false);
        }
    }
    return Error;
}

class FWaterHost : public FEngineBase
{
protected:
    std::array<FRHIBufferHandle,2> Resident{};
    virtual void RunCase(IRHI& Device, IRDGService& RDG, const TComputePipeline<FIntegrate>& Pipeline,
                         FBufferState& State, FRing& Ring) = 0;

private:
    std::array<FRHIBufferHandle,2> Downloads{};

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
        try
        {
            CHECK(!Device->HasPresentationSurface() && Graphs->Initialize(WorkerPool()));
            CHECK(Graphs->GetSlotCount()==2 && TaskSystem().Advance(1).Frame==1);
            for (auto& B : Resident) CHECK((B=Device->CreateBuffer(DeviceDesc)).IsValid());
            for (auto& B : Downloads) CHECK((B=Device->CreateBuffer(ReadbackDesc)).IsValid());
            std::string Error;
            const auto Shader = Compiler->Compile<FIntegrate>(Error);
            if (!Shader) std::fprintf(stderr, "%s\n", Error.c_str());
            CHECK(Shader);
            const auto Pipeline = Graphs->GetOrCreateComputePipeline(Shader);
            CHECK(Pipeline.IsValid());
            FBufferState State(Resident, DeviceDesc);
            FRing Ring(*Device, Downloads, Bytes);
            RunCase(*Device, *Graphs, Pipeline, State, Ring);
            Ok = true;
        }
        catch (const std::exception& E) { std::fprintf(stderr, "ComputeRDG: %s\n", E.what()); }
        catch (...) { std::fprintf(stderr, "ComputeRDG: unexpected setup or execution failure\n"); }

        // Only teardown may drain the device. Release buffers after all
        // recorded commands, including exceptional paths, have retired.
        if (Graphs->IsInitialized() && !Graphs->WaitForSubmissions()) Ok = false;
        if (Device->WaitIdle())
        {
            for (auto B : Downloads) if (B.IsValid()) Device->DestroyBuffer(B);
            for (auto B : Resident) if (B.IsValid()) Device->DestroyBuffer(B);
        }
        else Ok = false;
        Graphs->Shutdown();
        const auto Counters = Device->GetCounters();
        Device->ShutdownDevice();
        return Ok && !Counters.ValidationErrors && !Counters.ValidationWarnings ? 0 : 1;
    }
};
}
