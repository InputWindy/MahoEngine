// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include "ParticleScene.h"
#include <bit>

namespace ParticleDraw
{
// Exercise the production ordering kernel in standalone graphs. No test
// readbacks are inserted between a particle producer and its consumers.
struct FOrderScale final : IRenderFeature
{
    // The last two graphs also retire timing queries for earlier slots.
    static constexpr std::array Counts{65537u,65u,128u,129u,31u};
    static constexpr U Merges(U N) { return std::bit_width((N-1)/64u); }
    static constexpr U Scratch(U N) { return N*(N<=64 ? 0u : N<=128 ? 8u : 16u); }
    static constexpr U Candidate(U I) { return 2+I+I/7; }
    static int Distance(U I,U N) { return int((137*I+17)%(N>4096 ? 4093u : 31u))-1; }
    static FRHIBufferDesc Readback(U N)
    {
        return {N*sizeof(U),ERHIBufferUsage::TransferDst,ERHIMemoryUsage::GpuToCpu,"OrderScale.Permutation"};
    }
    FDeviceDepthOrder Order;
    std::array<FRHIBufferHandle,Counts.size()> Hosts{};
    std::size_t Case{};

    std::string_view GetName() const noexcept override { return "ParticleDraw.OrderScale"; }
    bool OnAttach(const FRenderContext& C) override
    {
        std::string Error;
        Require(Order.Initialize(*C.ShaderCompiler,Error),Error);
        for (std::size_t I=0; I<Hosts.size(); ++I)
        {
            Hosts[I]=C.RHI->CreateBuffer(Readback(Counts[I]));
            if (!Hosts[I].IsValid()) { OnDetach(C); return false; }
        }
        return true;
    }
    void OnDetach(const FRenderContext& C) noexcept override
    {
        for (auto Host : Hosts) if (Host.IsValid()) C.RHI->DestroyBuffer(Host);
        Hosts={};
    }
    void OnDeviceFault() noexcept override { Hosts={}; }

    void OnRecord(const FRenderFrameContext& C) override
    {
        auto& G=C.Builder;
        const auto N=Counts.at(Case);
        std::vector<FVertexObjectData> Objects(N);
        std::vector<FCandidate> Candidates(Candidate(N-1)+1);
        std::vector<U> IDs(N);
        for (U I=0; I<N; ++I)
        {
            IDs[I]=Candidate(I);
            Candidates[IDs[I]].Draw.ObjectIndex=N-1-I;
            Objects[N-1-I].World[14]=-float(Distance(I,N));
        }
        const auto Upload=[&](const auto& Rows,std::string_view Label)
        {
            const auto Bytes=std::as_bytes(std::span(Rows));
            return G.CreateTransientBuffer({Bytes.size(),ERHIBufferUsage::Storage,ERHIMemoryUsage::CpuToGpu,Label},Bytes);
        };
        // Infinite reverse-Z perspective. Clip Z is constant, W is -world Z.
        const FOrderInputs In{{1,0,0,0, 0,1,0,0, 0,0,0,-1, 0,0,1,0},
            Upload(Objects,"OrderScale.Objects"),Upload(Candidates,"OrderScale.Candidates"),Upload(IDs,"OrderScale.IDs"),N};
        const auto Out=G.CreateTransientBuffer({N*sizeof(U),ERHIBufferUsage::Storage|ERHIBufferUsage::TransferSrc,
            ERHIMemoryUsage::GpuOnly,"OrderScale.Sorted"});
        if (!In.Objects.IsValid() || !In.Candidates.IsValid() || !In.Indices.IsValid() || !Out.IsValid()
            || !Order.Record(C,In,Out) || !ComputeRDG::RecordReadback(G,Out,Hosts[Case],Readback(N))) C.RequestAbort();
    }

    void Check(IRHI& Device,std::size_t Index) const
    {
        const auto N=Counts[Index];
        std::vector<U> Actual(N);
        Require(Device.ReadbackBuffer(Hosts[Index],std::as_writable_bytes(std::span(Actual))),"order readback");
        // Independent integer oracle. Farthest first, nonpositive W last.
        // Input IDs increase, so a stable sort fixes every depth tie.
        std::vector<std::pair<int,U>> Reference;
        Reference.reserve(N);
        for (U I=0; I<N; ++I) Reference.emplace_back(std::max(0,Distance(I,N)),Candidate(I));
        std::stable_sort(Reference.begin(),Reference.end(),[](auto A,auto B){return A.first>B.first;});
        for (U I=0; I<N; ++I)
        {
            if (Actual[I]==Reference[I].second) continue;
            std::fprintf(stderr,"order count=%u lane=%u actual=%u expected=%u\n",N,I,Actual[I],Reference[I].second);
            throw std::runtime_error("incorrect device permutation");
        }
    }

    void Run(auto& Renderer,IRHI& Device,auto& Tasks)
    {
        Require(Renderer.AttachExternalFeature(this),"attach scale check");
        std::array<std::uint64_t,Counts.size()> Graphs{};
        std::array<std::optional<double>,Counts.size()> Times{};
        for (Case=0; Case<Counts.size(); ++Case)
        {
            const auto N=Counts[Case];
            const auto Number=Tasks.Frame()+1;
            Require(Tasks.Advance(Number).Frame==Number,"order clock");
            std::array Limits{FRenderAllocation{.Feature=this,.Bytes=Scratch(N)}};
            const auto Submitted=Renderer.RenderFrame(Tasks,{.Budget={.Allocations=Limits}});
            if (!Submitted) throw std::runtime_error("order scale "+std::string(Renderer.GetLastError()));
            Require(Renderer.WaitForSubmissions() && Submitted.GetStatus()==ERDGSubmitStatus::Accepted
                && Submitted.GetSubmitResult().Presentation==ERHIPresentationResult::NotRequested
                && Limits[0].Usage.Bytes==Scratch(N),"order submission or scratch budget");
            Graphs[Case]=Submitted.GraphId;
            auto& Service=*Renderer.GetRDG();
            FRDGGraphInspectSnapshot Graph;
            Require(Service.GetLastCompiledGraphSnapshot(Graph) && Graph.GraphId==Submitted.GraphId,"order inspect");
            U Local=0, Merge=0;
            for (const auto& P : Graph.Passes) if (P.bAlive)
            {
                if (P.Name=="Compute.OrderDepth") ++Local;
                if (P.Name=="Compute.MergeDepth") ++Merge;
            }
            Require(Local==1 && Merge==Merges(N),"order passes");
            // Timestamps may refer to a retired graph. Sum only complete
            // samples from the same ID and omit the readback copy.
            std::vector<FRDGPassGpuTiming> Samples;
            if (Service.GetLastGraphGpuTimings(Samples))
            for (std::size_t I=0; I<=Case; ++I)
            {
                U Keys=0, Runs=0;
                double Ms=0;
                for (const auto& S : Samples) if (S.GraphId==Graphs[I])
                {
                    if (S.PassName=="Compute.OrderDepth") ++Keys;
                    else if (S.PassName=="Compute.MergeDepth") ++Runs;
                    else continue;
                    Ms+=S.DurationMs;
                }
                if (Keys==1 && Runs==Merges(Counts[I])) Times[I]=1000.*Ms;
            }
        }
        Require(Device.WaitIdle(),"order scale completion");
        for (std::size_t I=0; I<Counts.size(); ++I)
        {
            Check(Device,I);
            const auto N=Counts[I];
            std::printf("PASS device order n=%u rows=%u passes=%u scratch=%u",N,Candidate(N-1)+1,1+Merges(N),Scratch(N));
            if (Times[I]) std::printf(" gpu_sample_us=%.2f",*Times[I]);
            std::printf("\n");
        }
        Require(Renderer.DetachExternalFeature(this),"retire scale check");
    }
};
} // namespace ParticleDraw
