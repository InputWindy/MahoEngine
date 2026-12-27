// Copyright (c) 2026 Maho Engine contributors.
#include <ShadowRenderFeature/VSMSampling.h>
#include <RenderFramework/IRenderFeature.h>

#include <string>
#include <utility>

namespace Maho::Shadow
{
bool FVSMSampling::IsValidFor(const FRDGGraphView& Graph) const noexcept
{
    return IsEnabled() && Graph.GetGraphId() == GraphId;
}

bool FVSMSampling::MatchesLocalLight(std::uint32_t Id, ELocal Kind,
                                    const FShaderFloat3& Position, float Radius) const noexcept
{
    if (!Locals || !Id || Id > Locals->size() || !(Radius > 0)) return false;
    const auto& Key = (*Locals)[Id-1];
    return Key.Kind == Kind && Key.Params == FShaderFloat4{Position[0], Position[1], Position[2], Radius};
}

const char* FVSMSampling::Source()
{
    static const auto Text = std::string(VirtualShadow::SamplingSource()) + R"glsl(
float SampleDirectionalShadow(vec3 world, vec3 normal, vec2 pixel) {
    return VsmSunVisibility(world,normal,pixel);
}
float SampleLocalShadow(uint projection, vec3 world, vec2 pixel) {
    return VsmLocalVisibility(projection,world,pixel);
}
)glsl";
    return Text.c_str();
}

bool BindSampling(const FRenderFrameContext& Ctx, const VirtualShadow::FVirtualShadows& Source, FVSMSampling& Out)
{
    FVSMSampling::FParameters Inputs{};
    if (Out.IsEnabled() || !Ctx.Caps
        || !VirtualShadow::BindSampling(Ctx.Builder, Ctx.Caps->Raw, Source, Inputs)) return false;

    // The provider validates the whole projection packet while uploading it.
    // Keep a key only at each emitter's first projection. Other point faces,
    // sun levels and unused indices have radius zero and cannot match.
    if (Source.SunLevels < Source.Projections.size())
    {
        auto Keys = std::make_shared<FVSMSampling::FLocalTable>();
        for (auto I = Source.SunLevels; I < Source.Projections.size(); )
        {
            const auto& P = Source.Projections[I].LightParams;
            const FShaderFloat3 Position{P[0], P[1], P[2]};
            const auto Id = I + 1u;
            if (VirtualShadow::MatchesLocalLight(Source, Id, VirtualShadow::ELocal::Point, Position, P[3]))
            {
                (*Keys)[I] = {P, ELocal::Point};
                I += 6;
            }
            else if (VirtualShadow::MatchesLocalLight(Source, Id, VirtualShadow::ELocal::Spot, Position, P[3]))
            {
                (*Keys)[I] = {P, ELocal::Spot};
                ++I;
            }
            else return false;
        }
        Out.Locals = std::move(Keys);
    }
    Out.Inputs = Inputs;
    Out.GraphId = Ctx.Builder.GetGraphId();
    return true;
}
} // namespace Maho::Shadow
