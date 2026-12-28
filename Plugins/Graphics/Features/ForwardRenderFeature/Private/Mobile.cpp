// Copyright (c) 2026 Maho Engine contributors.
#include "Scene.h"

namespace Maho::Forward
{
namespace
{
// Matrix rows define the six homogeneous clip inequalities. Normalize the
// plane tests once per view. A zero normal handles an infinite far plane.
struct FFrustum
{
    struct FPlane { double X, Y, Z, W, Length; };
    std::array<FPlane, 6> Planes{};
    explicit FFrustum(const FShaderMatrix4& M)
    {
        for (unsigned I = 0; I < 6; ++I)
        {
            const auto Term = [&](unsigned C)
            {
                const double A = M[4*C+I/2], W = M[4*C+3];
                return I == 4 ? A : (I & 1) ? W - A : W + A;
            };
            Planes[I] = {Term(0), Term(1), Term(2), Term(3), std::hypot(Term(0),Term(1),Term(2))};
        }
    }
    bool Intersects(const FShaderFloat4& P, float Radius) const
    {
        for (const auto& Plane : Planes)
        {
            const auto X = Plane.X*P[0], Y = Plane.Y*P[1], Z = Plane.Z*P[2];
            const auto Margin = 1.e-5 * (1 + std::abs(X) + std::abs(Y) + std::abs(Z) + std::abs(Plane.W));
            if (X + Y + Z + Plane.W < -Radius * Plane.Length - Margin) return false;
        }
        return true;
    }
};
} // namespace

bool FCPUVisibility::Record(const FRenderFrameContext& Context, const FInput& View, FOutput& Out) const
{
    if (!Context.Caps || !Detail::ValidView(View) || View.Objects.size() > UINT32_MAX) return false;
    FOutput Result;
    const FFrustum Frustum(View.ViewProjection);
    const auto Limit = Detail::MaxObjectRows(Context);
    std::vector<Detail::FSelectedObject> Visible;
    std::vector<Detail::FAlphaKey> Transparent;
    const auto Draw = [&](std::uint32_t I)
    {
        const auto& Section = Mesh.GetSection(View.Objects[I].Section);
        const auto Row = static_cast<std::uint32_t>(Visible.size());
        Visible.push_back({I,0});
        return FRHIDrawIndexedIndirectCommand{Section.IndexCount, 1, Section.FirstIndex, 0, Row};
    };
    for (std::uint32_t I = 0; I < View.Objects.size(); ++I)
    {
        const auto& Object = View.Objects[I];
        if (!Mesh.ValidObject(Object)) return false;
        if (!View.Includes(Object) || !Frustum.Intersects(Object.PositionScale, Mesh.Radius(Object))) continue;
        // An authored coverage program can turn zero base alpha into coverage.
        if (Object.UsesAlpha() && !Object.Program && Object.AlbedoOpacity[3] == 0) continue;
        if (Visible.size() + Transparent.size() >= Limit) return false;
        if (Object.UsesAlpha()) Transparent.push_back({Mesh.SortKey(Object,View.Forward),I});
        else Result.Opaque.push_back(Draw(I));
    }
    Detail::SortAlpha(Transparent);
    Result.Alpha.reserve(Transparent.size());
    for (auto Key : Transparent) Result.Alpha.push_back(Draw(Key.Row));
    if (!Mesh.Import(Context, View, Result, Visible)) return false;
    Out = std::move(Result);
    return true;
}

const char* FDirectDraws::VertexSource()
{
    return "uint instanceRow() { return uint(gl_InstanceIndex); }\n";
}

bool FSimpleLights::Record(const FRenderFrameContext& Context, const FInput& View, FOutput& Out) const
{
    if (!Detail::ValidView(View)) return false;
    const FFrustum Frustum(View.ViewProjection);
    struct FData
    {
        std::array<std::uint32_t, 4> Count{};
        std::array<FShaderFloat4, FOutput::Capacity * 2> Rows{};
    } Data;
    for (const auto& L : View.Lights)
    {
        if (!Detail::Valid(L)) return false;
        if (!Frustum.Intersects(L.PositionRadius, L.PositionRadius[3])) continue;
        auto& N = Data.Count[0];
        if (N == FOutput::Capacity) return false;
        Data.Rows[2*N] = L.PositionRadius;
        Data.Rows[2*N+1] = {L.Radiance[0], L.Radiance[1], L.Radiance[2], 0};
        ++N;
    }
    if (!Context.Budget.ReserveBytes(sizeof(Data))) return false;
    Context.Budget.Charge(Data.Count[0]);
    const auto Buffer = Detail::Upload(Context.Builder, std::span(&Data, 1), ERHIBufferUsage::Uniform, "Forward.List");
    if (!Buffer.IsValid()) return false;
    Out = {Context.Builder.GetGraphId(), {Buffer}, Data.Count[0]};
    return true;
}

const char* FSimpleList::FragmentSource()
{
    return R"glsl(
vec3 localLights(vec3 n, vec3 v) {
    vec3 sum = vec3(0);
    for (uint i = 0u; i < ForwardLights[0].x; ++i)
        sum += pointLight(n, v, uintBitsToFloat(ForwardLights[1u+2u*i]), uintBitsToFloat(ForwardLights[2u+2u*i]).rgb);
    return sum;
}
)glsl";
}
} // namespace Maho::Forward
