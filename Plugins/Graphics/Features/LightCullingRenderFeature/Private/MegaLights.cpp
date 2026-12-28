// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include "LightBuffers.h"
#include "MegaLightsShaders.h"
#include <algorithm>
#include <array>
#include <variant>

namespace Maho::GPUDriven::LightingShaders
{
struct FReservoirView
{
    FShaderMatrix4 Inverse{};
    FShaderFloat4 Eye{};
    std::array<std::uint32_t,4> Samples{}, Search{};
};
static_assert(sizeof(FReservoirView) == ReservoirRows * 16);

// Only the layout selected at attach time owns compiled programs. A pair
// keeps the two reservoir passes on exactly the same typed attribute list.
template<std::size_t N>
struct TMegaPrograms
{
    TCompiledShader<TMega<false,N>> Sample;
    TCompiledShader<TMega<true,N>> Reuse;

    bool Compile(const IShaderCompiler& Compiler, MaterialLighting::FModels Models, std::string& Error)
    {
        Sample = Compiler.CompileCompute<TMega<false,N>>(Models, Error);
        if (!Sample) return false;
        Reuse = Compiler.CompileCompute<TMega<true,N>>(Models, Error);
        return static_cast<bool>(Reuse);
    }

    bool Record(const FRenderFrameContext& Ctx, bool Spatial, FBuffer Table,
                FBuffer Params, const FSurfaceInputs& Bind, FLightingOutput& Result) const
    {
        if (!Sample || !Reuse) return false;
        const auto Words = std::uint64_t{Ctx.TargetExtent.Width} * Ctx.TargetExtent.Height * 2;
        const auto First = Storage(Ctx.Builder, Words, Spatial ? "GPUDriven.CandidatesRIS" : "GPUDriven.Reservoirs");
        const auto Attributes = Bind.ModelInputs<N>();
        if (!First.IsValid() || !Dispatch(Ctx, "GPUDriven.MegaLightsSampling", Sample,
                typename TMega<false,N>::FParameters{Params, Bind.Textures, Attributes, Table, Result.Counters, {}, First},
                Ctx.TargetExtent)) return false;
        Result.Reservoirs = First;
        if (Spatial)
        {
            Result.Reservoirs = Storage(Ctx.Builder, Words, "GPUDriven.Reservoirs");
            if (!Result.Reservoirs.IsValid() || !Dispatch(Ctx, "GPUDriven.MegaLightsReuse", Reuse,
                    typename TMega<true,N>::FParameters{Params, Bind.Textures, Attributes, Table, Result.Counters, {First}, Result.Reservoirs},
                    Ctx.TargetExtent)) return false;
        }
        return true;
    }
};

template<std::size_t... N>
auto MegaVariants(std::index_sequence<N...>) -> std::variant<TMegaPrograms<N>...>;

struct FMegaPasses::FPrograms
{
    using FCounts = std::make_index_sequence<FGBuffer::MaxAttributes+1>;
    decltype(MegaVariants(FCounts{})) Reservoirs;
    FSurfaceLayout Layout;
};

bool FMegaPasses::Initialize(const FRenderContext& Ctx, MaterialLighting::FModels Models)
{
    if (Programs || !Ctx.ShaderCompiler) return false;
    auto All = std::make_shared<FPrograms>();
    if (!All->Layout.Initialize(Models)) return false;
    std::string Error;
    const auto Build = [&]<std::size_t... N>(std::index_sequence<N...>)
    {
        return ((All->Layout.AttributeCount == N
            && All->Reservoirs.emplace<N>().Compile(*Ctx.ShaderCompiler,Models,Error)) || ...);
    };
    if (!Build(FPrograms::FCounts{})) return false;
    Programs = std::move(All);
    return true;
}

bool FMegaPasses::Record(const FRenderFrameContext& Ctx, const FView& View, std::size_t ViewIndex,
    std::uint64_t& CaptureFloor, FMegaLightList& Out) const
{
    const auto* Images = Ctx.Blackboard->Find<FRenderViews>();
    if (!Programs || !Images || ViewIndex > Images->Captures.size()) return false;
    const auto& From = ViewIndex ? Images->Captures[ViewIndex-1] : Images->Main;
    if (!Programs->Layout.Bind(Ctx, View, From, Out.Sampled)) return false;
    const auto& L = *View.Lighting;
    const auto& M = L.Mega;
    const auto& Caps = Ctx.Caps->Raw;
    FReservoirView U{Out.Sampled.Inverse, Out.Sampled.Eye,
        {Out.Count, M.Candidates, static_cast<std::uint32_t>(Ctx.FrameNumber), M.Seed},
        {M.SpatialSamples, M.Radius, 0, 0}};
    const auto Bytes = L.Mega.ReservoirBytesFor(Ctx.TargetExtent);
    const auto Single = Bytes / (L.Mega.SpatialSamples == 1 ? 1u : 2u);
    if (!Bytes || Single > Caps.MaxStorageBufferRange
        || (L.Mega.MaxReservoirBytes && Bytes > L.Mega.MaxReservoirBytes)
        || !Ctx.Budget.ReserveBytes(Bytes)) return false;
    const auto Pixels = std::uint64_t(Ctx.TargetExtent.Width)*Ctx.TargetExtent.Height;
    if (ViewIndex && Ctx.Budget.WorkItems != UINT64_MAX)
    {
        const auto Floor = CandidateFloor(L.Mega);
        if (Floor > CaptureFloor) return false;
        CaptureFloor -= Floor;
    }
    if (L.Mega.MinCandidates)
    {
        const auto PerPixel = Ctx.Budget.Remaining() / Pixels;
        const auto Available = PerPixel - std::min(PerPixel, CaptureFloor);
        U.Samples[1] = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(
            Available, L.Mega.MinCandidates, L.Mega.Candidates));
    }
    Ctx.Budget.Charge(Pixels*U.Samples[1]);
    const auto Params = Upload(Ctx.Builder, std::span(&U,1), EBuffer::Uniform, "GPUDriven.ReservoirView");
    return Params.IsValid() && std::visit([&](const auto& Pair)
    {
        return Pair.Record(Ctx, M.SpatialSamples > 1, Out.Table, Params, Out.Sampled, Out.Buffers);
    }, Programs->Reservoirs);
}
} // namespace Maho::GPUDriven::LightingShaders
