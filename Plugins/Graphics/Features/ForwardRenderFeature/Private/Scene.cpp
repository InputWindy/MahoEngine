// Copyright (c) 2026 Maho Engine contributors.
#include "Scene.h"

#include <numeric>

namespace Maho::Forward::Detail
{
FMeshBuffers::FMeshBuffers(FMeshes Meshes) : Bank(std::move(Meshes)) {}

bool FMeshBuffers::Initialize(const FRenderContext& Context, FSurfacePolicy Surfaces)
{
    static_assert(sizeof(FVertex) == 44);
    if (!Context.RHI || Handles[0].IsValid() || Bank.Vertices.empty() || Bank.Vertices.size() > UINT32_MAX
        || Bank.Indices.empty() || Bank.Indices.size() > UINT32_MAX
        || Bank.Sections.empty() || Bank.Sections.size() > UINT32_MAX) return false;
    if (Surfaces.Programs.size() > 65535u || Surfaces.VertexChannels != !Bank.Channels.empty()
        || Bank.Channels.EndVertex() > Bank.Vertices.size()) return false;
    for (const auto& P : Surfaces.Programs)
    {
        const auto Usage = P.Inputs();
        if (!P.IsValid() || Usage.GraphResources || Usage.OpticalOpacity
            || (P.Body.empty() && P.Silhouette.Empty())) return false;
    }
    Policy = Surfaces;
    ValueWidths.clear();
    ValueWidths.reserve(1 + Policy.Programs.size());
    ValueWidths.push_back(0);
    MaxValues = 0;
    for (const auto& Program : Policy.Programs)
    {
        const auto Width = Program.Inputs().Values;
        ValueWidths.push_back(Width);
        MaxValues = std::max(MaxValues, Width);
    }
    for (const auto& V : Bank.Vertices)
        if (!Finite(V.Position) || !Unit(V.Normal) || !Nonnegative(V.Baked) || !Finite(V.UV)) return false;
    if (!Bank.Tangents.empty())
    {
        if (Bank.Tangents.size()!=Bank.Vertices.size()) return false;
        for (std::size_t I=0; I<Bank.Tangents.size(); ++I)
        {
            const auto& T = Bank.Tangents[I];
            const auto& N = Bank.Vertices[I].Normal;
            if (!Unit(FShaderFloat3{T[0],T[1],T[2]}) || std::abs(T[3])!=1.f
                || std::abs(T[0]*N[0]+T[1]*N[1]+T[2]*N[2])>.001f) return false;
        }
    }
    Centres.clear();
    Centres.reserve(Bank.Sections.size());
    Radii.clear();
    Radii.reserve(Bank.Sections.size());
    for (auto S : Bank.Sections)
    {
        if (!S.IndexCount || S.IndexCount % 3 || S.FirstIndex >= Bank.Indices.size()
            || S.IndexCount > Bank.Indices.size() - S.FirstIndex) return false;
        float Radius = 0;
        FShaderFloat3 Lo{}, Hi{};
        bool First = true;
        for (auto I : std::span(Bank.Indices).subspan(S.FirstIndex, S.IndexCount))
        {
            if (I >= Bank.Vertices.size()) return false;
            const auto& P = Bank.Vertices[I].Position;
            for (unsigned K = 0; K < 3; ++K)
            {
                Lo[K] = First ? P[K] : std::min(Lo[K], P[K]);
                Hi[K] = First ? P[K] : std::max(Hi[K], P[K]);
            }
            First = false;
            Radius = std::max(Radius, std::hypot(P[0], P[1], P[2]));
        }
        if (!std::isfinite(Radius)) return false;
        Centres.push_back({std::midpoint(Lo[0],Hi[0]), std::midpoint(Lo[1],Hi[1]), std::midpoint(Lo[2],Hi[2])});
        Radii.push_back(Radius);
    }
    FVertexChannelDirectory Directory;
    std::vector<std::uint32_t> Header;
    const auto Payload = Bank.Channels.Words();
    if (!Directory.Add(Bank.Channels) || !Directory.Build(Header,static_cast<std::uint32_t>(Payload.size())))
        return false;
    const auto ChannelBytes = Header.size() * sizeof(std::uint32_t) + Payload.size_bytes();
    if (ChannelBytes && (!Context.Caps || ChannelBytes > Context.Caps->Raw.MaxStorageBufferRange)) return false;
    const std::array Bytes{std::as_bytes(std::span(Bank.Vertices)), std::as_bytes(std::span(Bank.Indices)),
                           std::as_bytes(std::span(Bank.Tangents)), std::as_bytes(std::span(Header))};
    Descriptors[0] = {Bytes[0].size(), ERHIBufferUsage::Vertex, ERHIMemoryUsage::CpuToGpu, "Forward.Mesh"};
    Descriptors[1] = {Bytes[1].size(), ERHIBufferUsage::Index, ERHIMemoryUsage::CpuToGpu, "Forward.Indices"};
    Descriptors[2] = {Bytes[2].size(), ERHIBufferUsage::Vertex, ERHIMemoryUsage::CpuToGpu, "Forward.Tangents"};
    Descriptors[3] = {ChannelBytes, ERHIBufferUsage::Storage, ERHIMemoryUsage::CpuToGpu, "Forward.Channels"};
    std::array<FRHIHostBufferWrite, 5> Writes{};
    std::size_t Streams = 0;
    try
    {
        for (std::size_t I = 0; I < Bytes.size(); ++I)
        {
            if (Bytes[I].empty()) continue;
            Handles[I] = Context.RHI->CreateBuffer(Descriptors[I]);
            if (!Handles[I].IsValid()) { Release(Context); return false; }
            Writes[Streams++] = {Handles[I], Bytes[I]};
        }
        if (!Payload.empty()) Writes[Streams++] = {Handles[3], std::as_bytes(Payload), Bytes[3].size()};
        if (Context.RHI->WriteHostBuffers(std::span(Writes).first(Streams))) return true;
    }
    catch (...)
    {
        Release(Context);
        throw;
    }
    Release(Context);
    return false;
}

void FMeshBuffers::Release(const FRenderContext& Context) noexcept
{
    for (auto& Handle : Handles)
        if (Handle.IsValid()) Context.RHI->DestroyBuffer(std::exchange(Handle, {}));
}

bool FMeshBuffers::ValidObject(const FObject& O) const
{
    if (!O.Intent.IsValid() || O.Program >= ValueWidths.size() || O.Values.size() != ValueWidths[O.Program]
        || !std::ranges::all_of(O.Values, [](const auto& V){ return Finite(V); }) || O.Section >= Radii.size() || !Unit(O.Rotation) || !Finite(O.PositionScale)
        || O.PositionScale[3] <= 0 || !std::isfinite(Radius(O)) || !Nonnegative(O.Emission)
        || !Finite(O.Custom0) || !Finite(O.Custom1) || O.AtlasRegion>32767u
        || !(O.AlphaCutoff == -1.f || (Policy.Masked && !O.AlphaBlend && O.AlphaCutoff >= 0 && O.AlphaCutoff <= 1))
        || (O.Program && !Policy.Programs[O.Program-1].Silhouette.Coverage.empty()
            && !O.UsesAlpha() && O.AlphaCutoff < 0)
        || !(O.Roughness >= 0 && O.Roughness <= 1 && O.Metallic >= 0 && O.Metallic <= 1)
        || !std::ranges::all_of(O.AlbedoOpacity, [](float V) { return V >= 0 && V <= 1; })) return false;
    return true;
}

// Sort against the section centre, not a potentially shared pivot. The
// common eye offset cancels. Double intermediates preserve order for large
// positions, and all operands are checked before the comparator can run.
double FMeshBuffers::SortKey(const FObject& O, const FShaderFloat3& Forward) const
{
    const auto& P = O.PositionScale;
    const auto& Q = O.Rotation;
    const auto& C = Centres[O.Section];
    std::array<double,3> T{};
    for (unsigned I = 0; I < 3; ++I)
    {
        const unsigned A = (I+1)%3, B = (I+2)%3;
        T[I] = 2. * (double(Q[A])*C[B] - double(Q[B])*C[A]);
    }
    double Depth = 0;
    for (unsigned I = 0; I < 3; ++I)
    {
        const unsigned A = (I+1)%3, B = (I+2)%3;
        const auto Rotated = C[I] + Q[3]*T[I] + Q[A]*T[B] - Q[B]*T[A];
        Depth += (P[I] + P[3]*Rotated)*Forward[I];
    }
    return Depth;
}

bool FMeshBuffers::Import(const FRenderFrameContext& Context, const FView& View, FGeometry& Out,
                          std::span<const FSelectedObject> Selected) const
{
    struct FRow
    {
        FShaderFloat4 PositionScale, Rotation, AlbedoOpacity;
        FShaderFloat3 Emission;
        float Roughness, Metallic, Radius;
        std::uint32_t CommandAndFlags, Program;
        FShaderFloat4 Custom0, Custom1;
    };
    static_assert(sizeof(FRow) == 112 && offsetof(FRow, CommandAndFlags) == 72 && offsetof(FRow, Program) == 76);
    const auto Count = Selected.size();
    if (!Handles[0].IsValid() || !Context.Caps || !ValidView(View) || Count > MaxObjectRows(Context)) return false;
    // A clear-only view binds one row, referenced by no draw.
    std::vector<FRow> Packed;
    std::vector<float> Cutoffs;
    if (!Context.Budget.ReserveBytes(std::max<std::uint64_t>(1,Count)*sizeof(FRow))) return false;
    Context.Budget.Charge(Count);
    Packed.reserve(Count);
    const auto Width = MaxValues * 4u + (Policy.Masked ? 1u : 0u);
    if (Width)
    {
        if (Count > UINT32_MAX / Width || Count > Context.Caps->Raw.MaxStorageBufferRange / sizeof(float) / Width)
            return false;
        if (!Context.Budget.ReserveBytes(std::max<std::uint64_t>(1,Count*Width)*sizeof(float))) return false;
        Cutoffs.resize(Count * Width);
    }
    for (std::size_t I = 0; I < Count; ++I)
    {
        const auto& O = View.Objects[Selected[I].Source];
        // One material selector keeps both visibility shaders on the same 112-byte stride.
        if (Width)
        {
            auto It = Cutoffs.begin() + I * Width;
            if (Policy.Masked) *It++ = O.AlphaCutoff;
            if (O.Values.size() > MaxValues) return false;
            for (const auto& Value : O.Values) It = std::ranges::copy(Value,It).out;
        }
        const auto Surface = O.Program | (O.AtlasRegion<<16) | (O.UsesAlpha() ? 0x80000000u : 0u);
        // The 28-word row address limit leaves room for two instance bits
        // without reducing the program or atlas index range.
        using E = Gameplay::ERenderParticipation;
        const auto CommandAndFlags = (Selected[I].Command << 2)
            | (O.Intent.Allows(E::ReceiveShadow) ? 1u : 0u)
            | (O.Intent.Allows(E::VertexDisplacement) ? 2u : 0u);
        Packed.push_back({O.PositionScale, O.Rotation, O.AlbedoOpacity, O.Emission, O.Roughness, O.Metallic,
                          Radius(O), CommandAndFlags, Surface, O.Custom0, O.Custom1});
    }
    if (Packed.empty()) Packed.emplace_back();
    auto& Graph = Context.Builder;
    Out.Vertices = Graph.ImportExternalBuffer(Descriptors[0].DebugName, Handles[0], Descriptors[0],
                                               ERHIBufferState::VertexInput);
    Out.Indices = Graph.ImportExternalBuffer(Descriptors[1].DebugName, Handles[1], Descriptors[1],
                                              ERHIBufferState::IndexInput);
    if (Handles[2].IsValid())
    {
        Out.Tangents = Graph.ImportExternalBuffer(Descriptors[2].DebugName, Handles[2], Descriptors[2],
                                                   ERHIBufferState::VertexInput);
        if (!Out.Tangents.IsValid()) return false;
    }
    if (Handles[3].IsValid())
    {
        Out.Channels = Graph.ImportExternalBuffer(Descriptors[3].DebugName, Handles[3], Descriptors[3],
                                                  ERHIBufferState::ShaderRead);
        if (!Out.Channels.IsValid()) return false;
    }
    if (Width)
    {
        if (Cutoffs.empty()) Cutoffs.push_back(-1);
        Out.Cutoffs = Upload(Graph, Cutoffs, ERHIBufferUsage::Storage, "Forward.Cutoffs");
        if (!Out.Cutoffs.IsValid()) return false;
    }
    Out.Objects = Upload(Graph, Packed, ERHIBufferUsage::Storage, "Forward.Objects");
    Out.GraphId = Graph.GetGraphId();
    return Out.Vertices.IsValid() && Out.Indices.IsValid() && Out.Objects.IsValid();
}
} // namespace Maho::Forward::Detail
