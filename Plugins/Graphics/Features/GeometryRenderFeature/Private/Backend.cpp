// Copyright (c) 2026 Maho Engine contributors.
#include <GPUDriven/Backend.h>
#include <GPUDriven/Detail/QuantizedStreams.h>

#include <RenderScene/IRenderScene.h>
#include <RenderScene/RenderSceneGraphics.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <compare>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace Maho::GPUDriven
{
namespace
{
using namespace Gameplay;
using FRevisionKey = std::pair<FAssetGuid, std::uint64_t>;
constexpr auto KMaxScreen = std::numeric_limits<float>::max();

// The shader addresses uint words. Check addressability before narrowing a
// vector offset, independently of each device's (possibly lower) byte limits.
template<class T>
constexpr std::size_t MaxRecords = UINT32_MAX / (sizeof(T) / sizeof(std::uint32_t));

// Preflight a complete instance range. Only reserve for a group larger
// than the existing capacity so many small groups retain geometric growth.
template<class T>
bool ReserveGroup(TSceneRows<T>& Records, std::uint64_t Count)
{
    if (Count > MaxRecords<T> - Records.size()) return false;
    if (Count > Records.capacity()) Records.reserve(Records.size() + static_cast<std::size_t>(Count));
    return true;
}

struct FProxyHash
{
    std::size_t operator()(FRenderProxyKey Key) const noexcept
    {
        return std::hash<std::uint64_t>{}(Key.Object) ^ (static_cast<std::size_t>(Key.Kind) * 0x9e3779b9u);
    }
};

struct FWindow
{
    std::uint32_t Level = 0;
    float Low = -1;
    float High = KMaxScreen;
};

// Invert SelectMeshLod once per proxy, independently of camera and instance.
// A raw level covers (next hint, current hint]. Bias and inclusive clamps may
// collapse several adjacent intervals to the same physical level.
struct FLodWindows
{
    std::array<FWindow, KMaxMeshLods> Items{};
    std::size_t Count = 0;

    template<class Hint>
    bool Build(FRenderLod Lod, std::size_t Levels, Hint ScreenSizeHint)
    {
        if (!Lod.IsValid() || Lod.Min >= Levels || Levels > Items.size()) return false;
        const int Last = std::min<int>(Lod.Max, static_cast<int>(Levels) - 1);
        for (std::size_t I = 0; I < Levels; ++I)
        {
            const float HintValue = ScreenSizeHint(I);
            if (!std::isfinite(HintValue) || HintValue <= 0 || (I && HintValue >= ScreenSizeHint(I - 1))) return false;
            const auto Level = static_cast<std::uint32_t>(std::clamp<int>(static_cast<int>(I) + Lod.Bias, Lod.Min, Last));
            if (Count && Items[Count - 1].Level == Level) continue;
            if (Count) Items[Count - 1].Low = HintValue;
            Items[Count++] = {Level, -1, I ? HintValue : KMaxScreen};
        }
        return true;
    }

    const FWindow* begin() const noexcept { return Items.data(); }
    const FWindow* end() const noexcept { return Items.data() + Count; }
};

FShaderFloat3 Pack(FVec3 V) noexcept { return {V.X, V.Y, V.Z}; }

bool ValidMatrix(const FShaderMatrix4& M)
{
    if (!std::ranges::all_of(M, [](float V) { return std::isfinite(V); })
        || M[3] != 0 || M[7] != 0 || M[11] != 0 || M[15] != 1) return false;
    const FVec3 X{M[0], M[1], M[2]}, Y{M[4], M[5], M[6]}, Z{M[8], M[9], M[10]};
    const float Det = X.Dot(Y.Cross(Z));
    return std::isfinite(Det) && Det != 0;
}

// RegularBlend reads only these two attributes. Keep the exact UNorm16
// values and the original addition order, including repeated indices.
// Even zero-weight lanes retain their original positions. Only identical
// tuples are merged, with no tolerance, remapping or renormalization.
struct FBlendInputs
{
    std::array<std::uint16_t,4> BoneIndices{}, BoneWeights{};
    auto operator<=>(const FBlendInputs&) const = default;
};

using FBlendSet = std::shared_ptr<const std::vector<FBlendInputs>>;
FBlendSet CollectBlends(std::span<const FSkinnedMeshVertex> Vertices)
{
    std::vector<FBlendInputs> Inputs;
    for (const auto& V : Vertices)
    {
        unsigned Active = 0;
        for (auto Weight : V.BoneWeights) Active += Weight != 0;
        // Mesh validation already rejects empty weights and bounds every
        // nonzero index. Single influences need only ValidMatrix per bone.
        if (Active > 1) Inputs.push_back({std::to_array(V.BoneIndices), std::to_array(V.BoneWeights)});
    }
    std::ranges::sort(Inputs);
    const auto End = std::unique(Inputs.begin(), Inputs.end());
    return std::make_shared<const std::vector<FBlendInputs>>(Inputs.begin(), End);
}

// Mirror FSkinVertexFactory's normalized UNorm16 weights. The affine
// translation has no effect on the normal transform's determinant.
template<class T>
bool RegularBlend(const T& V, const FPoseSource& Pose)
{
    std::array<float, 4> Weights{};
    float Total = 0;
    unsigned Active = 0;
    for (unsigned I = 0; I < 4; ++I)
    {
        if (!V.BoneWeights[I]) continue;
        ++Active;
        Weights[I] = V.BoneWeights[I] / 65535.f;
        Total += Weights[I];
    }
    // Single influences use a matrix already checked when indexing poses.
    if (Active <= 1) return Active == 1;
    for (auto& Weight : Weights) Weight /= Total;
    FVec3 X{}, Y{}, Z{};
    for (unsigned I = 0; I < 4; ++I)
    {
        const auto W = Weights[I];
        if (W == 0) continue;
        const auto& M = Pose.Bones[V.BoneIndices[I]];
        X += FVec3{M[0], M[1], M[2]} * W;
        Y += FVec3{M[4], M[5], M[6]} * W;
        Z += FVec3{M[8], M[9], M[10]} * W;
    }
    const float Det = X.Dot(Y.Cross(Z));
    return std::isfinite(Det) && Det != 0;
}

// Use the full affine product, including shear from an instance rotating
// inside a non-uniformly scaled parent. Do not transform the batch AABB.
FAabb3 LocalBounds(const FMeshAssetMeta& Meta)
{
    return {{Meta.BoundsMin[0], Meta.BoundsMin[1], Meta.BoundsMin[2]},
            {Meta.BoundsMax[0], Meta.BoundsMax[1], Meta.BoundsMax[2]}};
}

FAabb3 InstanceBounds(const FAabb3& Local, const FMat4& World)
{
    const auto E = Local.HalfExtent();
    const auto Extent = [&](int Row)
    {
        return std::abs(World.At(0, Row)) * E.X + std::abs(World.At(1, Row)) * E.Y
            + std::abs(World.At(2, Row)) * E.Z;
    };
    return FAabb3::FromCenterExtent(World.TransformPoint(Local.Center()), {Extent(0), Extent(1), Extent(2)});
}

struct FOffsets
{
    std::uint32_t Vertex = 0;
    std::uint32_t Index = 0;
    bool Stored = false;
};

// A tight world AABB may enclose the original vertices but miss a reconstructed
// endpoint. Bound the extra reach by both the decoded box and the projected
// quantization error. Preserve authored margins (and thus ordinary LOD sizes).
bool CoverDecodedPositions(FCandidate& Draw, const FShaderMatrix4& M, const FQuantizedBounds& Box)
{
    for (unsigned R = 0; R < 3; ++R)
    {
        double Low = M[12 + R], High = Low, Error = 0;
        for (unsigned I = 0; I < 3; ++I)
        {
            const double Scale = M[4 * I + R];
            const auto Min = Box.Min[I], Span = Box.Extent[I];
            const double A = Scale * Min, B = Scale * (Min + Span);
            Low += std::min(A, B);
            High += std::max(A, B);
            if (Span > 0)
                Error += std::abs(Scale) * (Span / 131070.0 + 4.0 * std::numeric_limits<float>::epsilon()
                    * (std::abs(double(Min)) + Span));
        }
        const double Reach = std::max(High - Draw.Center[R], Draw.Center[R] - Low);
        auto& Half = Draw.HalfSize[R];
        if (Reach <= Half) continue;
        const double Needed = std::min(Reach, Half + Error);
        if (Needed > KMaxScreen) return false;
        Half = static_cast<float>(Needed);
        if (Half < Needed) Half = std::nextafter(Half, KMaxScreen);
    }
    return true;
}

struct FMeshEntry
{
    const FMeshSource& Source;
    std::array<FOffsets, KMaxMeshLods> Levels{};
    std::uint32_t RequiredBones = 0;
    std::bitset<KMaxMeshLods> Blended{};
    FQuantizedBounds Bounds{};
    std::uint32_t Domain = UINT32_MAX;

    template<class Payload>
    bool Validate(std::span<const Payload> Data)
    {
        if (Data.size() != Source.Meta->Lods.size()
            || (!Source.Channels.empty() && Data.size() != Source.Channels.size())) return false;
        Bounds.Min.fill(KMaxScreen);
        FShaderFloat3 Max{-KMaxScreen, -KMaxScreen, -KMaxScreen};
        for (std::size_t I = 0; I < Data.size(); ++I)
        {
            const auto& Desc = Source.Meta->Lods[I];
            const auto& L = Data[I];
            if (L.Vertices.size() != Desc.VertexCount || L.Indices.size() != Desc.IndexCount
                || std::ranges::any_of(L.Indices, [&](auto Index) { return Index >= Desc.VertexCount; })) return false;
            for (const auto& V : L.Vertices)
            {
                const auto Finite = [](float Value) { return std::isfinite(Value); };
                if (!std::ranges::all_of(V.Position, Finite) || !std::ranges::all_of(V.Normal, Finite)
                    || !std::ranges::all_of(V.Tangent, Finite)
                    || !(std::abs(V.UV0[0]) < 65520.f && std::abs(V.UV0[1]) < 65520.f)) return false;
                const FVec3 Normal{V.Normal[0], V.Normal[1], V.Normal[2]};
                const FVec3 Tangent{V.Tangent[0], V.Tangent[1], V.Tangent[2]};
                const float Area = Normal.Cross(Tangent).LengthSq();
                if (!std::isfinite(Area) || Area == 0 || V.Tangent[3] == 0) return false;
                if constexpr (std::is_same_v<Payload, FSkinnedMeshLodPayload>)
                {
                    unsigned Active = 0;
                    for (int K = 0; K < 4; ++K)
                    {
                        if (!V.BoneWeights[K]) continue;
                        RequiredBones = std::max(RequiredBones, V.BoneIndices[K] + 1u);
                        ++Active;
                    }
                    if (!Active) return false;
                    if (Active > 1) Blended.set(I);
                }
                else
                {
                    if (!FQuantizedStreams::ValidBasis(V)) return false;
                    for (unsigned Axis = 0; Axis < 3; ++Axis)
                    {
                        Bounds.Min[Axis] = std::min(Bounds.Min[Axis], V.Position[Axis]);
                        Max[Axis] = std::max(Max[Axis], V.Position[Axis]);
                    }
                }
            }
        }
        if constexpr (std::is_same_v<Payload, FStaticMeshLodPayload>)
        {
            for (unsigned Axis = 0; Axis < 3; ++Axis)
            {
                const auto Min = Bounds.Min[Axis];
                const auto Width = double(Max[Axis]) - Min;
                if (Width < 0 || Width > KMaxScreen) return false;
                auto& Span = Bounds.Extent[Axis];
                Span = static_cast<float>(Width);
                if (Min + Span < Max[Axis]) Span = std::nextafter(Span, KMaxScreen);
                if (double(Min) + Span > KMaxScreen) return false;
            }
        }
        return true;
    }

    template<class Payload, class Vertex>
    static bool Store(const Payload& Data, std::vector<Vertex>& Vertices,
                      std::vector<std::uint32_t>& Indices, FOffsets& Offsets)
    {
        if (Offsets.Stored) return true;
        if (Data.Vertices.size() > MaxRecords<Vertex> - Vertices.size()
            || Data.Indices.size() > UINT32_MAX - Indices.size()) return false;
        Offsets = {static_cast<std::uint32_t>(Vertices.size()), static_cast<std::uint32_t>(Indices.size()), true};
        Vertices.insert(Vertices.end(), Data.Vertices.begin(), Data.Vertices.end());
        Indices.insert(Indices.end(), Data.Indices.begin(), Data.Indices.end());
        return true;
    }

    bool StoreChannels(FVertexChannelStore& Dest, std::uint32_t Level) const
    {
        return Source.Channels.empty() || Dest.Append(Levels[Level].Vertex,
            Source.Meta->Lods[Level].VertexCount, Source.Channels[Level].Streams);
    }

    bool Upload(FScene& Output, std::uint32_t Level)
    {
        if (Levels[Level].Stored) return true;
        if (Source.Meta->bIsSkinned)
        {
            if (!Store(Source.Skinned[Level], Output.SkinVertices.Edit(), Output.Indices.Edit(), Levels[Level])) return false;
            // Skin keeps its float2 attribute binding, but silhouette input
            // must equal the half2 seen by the shadow casters. Round once on
            // publication, before any camera, velocity or depth pass.
            for (auto& V : std::span(Output.SkinVertices).subspan(Levels[Level].Vertex))
            {
                for (auto& UV : V.UV0)
                {
                    std::uint16_t Half;
                    if (!QuantizedVertexDetail::EncodeHalf(UV, Half)) return false;
                    UV = QuantizedVertexDetail::DecodeHalf(Half);
                }
            }
            return StoreChannels(Output.SkinChannels, Level);
        }
        if (Domain == UINT32_MAX)
        {
            if (Output.QuantizationBounds.size() > UINT16_MAX) return false;
            Domain = static_cast<std::uint32_t>(Output.QuantizationBounds.size());
            Output.QuantizationBounds.push_back(Bounds);
        }
        if (!Store(Source.Rigid[Level], Output.Vertices.Edit(), Output.Indices.Edit(), Levels[Level])) return false;
        Output.VertexDomains.resize(Output.Vertices.size(), static_cast<std::uint16_t>(Domain));
        return StoreChannels(Output.Channels, Level);
    }
};

bool PrepareSpline(const FSplineMeshSegment& Segment, const FMeshEntry& Mesh,
                   const FLodWindows& Windows, FSplineVertexData& Out)
{
    const auto& Source = Mesh.Source;
    auto& Curve = Out.Current;
    Curve.ForwardAxis = static_cast<std::uint32_t>(Segment.ForwardAxis);
    Curve.Min = Source.Meta->BoundsMin[Curve.ForwardAxis];
    const float Length = Source.Meta->BoundsMax[Curve.ForwardAxis] - Curve.Min;
    if (!std::isfinite(Length) || Length <= 0) return false;
    Curve.InverseLength = 1.f / Length;
    if (!std::isfinite(Curve.InverseLength)) return false;
    Curve.Start = Pack(Segment.Start);
    Curve.End = Pack(Segment.End);
    Curve.StartRollRad = Segment.StartRollRad;
    Curve.EndRollRad = Segment.EndRollRad;
    Curve.StartTangent = Pack(Segment.StartTangent);
    Curve.EndTangent = Pack(Segment.EndTangent);

    // A single reference must remain transverse at every sampled vertex.
    // Start with the source mesh's local up axis, then try the other axes.
    const auto Delta = Segment.End - Segment.Start;
    const auto A = Segment.StartTangent + Segment.EndTangent - Delta * 2.f;
    const auto B = Delta * 3.f - Segment.StartTangent * 2.f - Segment.EndTangent;
    if (!std::isfinite(Curve.EndRollRad - Curve.StartRollRad)) return false;
    const auto X = Curve.ForwardAxis, Y = (X + 1u) % 3u, Z = (X + 2u) % 3u;
    const bool Linear = A == FVec3{} && B == FVec3{};
    constexpr std::array<FVec3, 3> Axes{{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    for (std::uint32_t I = 0; I < 3; ++I)
    {
        const auto Up = Axes[(X + 2u + I) % 3u];
        bool Transverse = true;
        bool Regular = true;
        for (const auto& Window : Windows)
        {
            for (const auto& V : Source.Rigid[Window.Level].Vertices)
            {
                FQuantizedPosition Position;
                if (!QuantizePosition(V.Position, Mesh.Bounds, Position)) return false;
                const auto P = DecodeQuantizedPosition(Position, Mesh.Bounds);
                const float T = (P[X] - Curve.Min) * Curve.InverseLength;
                const auto Velocity = Segment.StartTangent + (B * 2.f + A * (3.f * T)) * T;
                const float SpeedSq = Velocity.LengthSq();
                if (!std::isfinite(SpeedSq) || SpeedSq == 0) return false;
                const auto Side = Up.Cross(Velocity);
                const float SideSq = Side.LengthSq();
                if (SideSq <= KMathEpsilonSq * SpeedSq)
                {
                    Transverse = false;
                    break;
                }
                if (Linear || (P[Y] == 0 && P[Z] == 0)) continue;

                // In FSplineVertexFactory, the two rolled cross-section axes
                // span the plane normal to velocity. Differentiating
                // dot(offset, velocity) == 0 gives the Jacobian determinant
                // up to the positive scale InverseLength / speed. Roll
                // derivatives cancel, so no full frame derivative is needed.
                const auto UnitSide = Side / std::sqrt(SideSq);
                const auto Upward = (Velocity / std::sqrt(SpeedSq)).Cross(UnitSide);
                const float Roll = (1.f - T) * Curve.StartRollRad + T * Curve.EndRollRad;
                const float C = std::cos(Roll), S = std::sin(Roll);
                const auto Offset = UnitSide * (C * P[Y] - S * P[Z]) + Upward * (S * P[Y] + C * P[Z]);
                const auto Acceleration = B * 2.f + A * (6.f * T);
                const float Area = SpeedSq - Offset.Dot(Acceleration);
                if (!std::isfinite(Area) || std::abs(Area) <= KMathEpsilon * SpeedSq) Regular = false;
            }
            if (!Transverse) break;
        }
        if (!Transverse) continue;
        // Do not rotate a singular surface into a different deformation.
        if (!Regular) return false;
        Curve.ReferenceUp = Pack(Up);
        Out.Previous = Curve;
        return true;
    }
    return false;
}

// Immutable mesh facts for pose-only publication. No source payloads,
// snapshots, bone palettes or pointers into an asset lease are retained.
struct FSkinBinding
{
    FAssetGuid Skeleton;
    std::uint32_t Batch, RequiredBones;
    std::vector<FBlendSet> Blends;
};

class FBuild
{
public:
    std::map<std::size_t, FAabb3> InstanceBoxes;
    std::map<std::size_t, FSkinBinding> Skins;
    bool KnownInstances = true;
    FBuild(FScene& Scene, std::string& Diagnostic) : Out(Scene), Error(Diagnostic) {}

    bool Run(const FSceneInput& Input)
    {
        Out.Snapshot = Input.Snapshot;
        if (!Out.Snapshot || !Out.Snapshot->Revision || Out.Snapshot->Dimension != ESpaceDimType::Space3D
            || !Out.Snapshot->Origin.IsFinite()) return Fail("Expected a published 3D render scene");
        if (!IndexSources(Input)) return false;
        std::unordered_set<FRenderProxyKey, FProxyHash> Seen;
        std::vector<std::size_t> Fixed;
        const auto& Pages = Out.Snapshot->Pages;
        if (!Pages.empty() && !Pages.back()) return Fail("Null scene page");
        Seen.reserve(Out.Snapshot->Size());
        for (std::size_t I = 0; I < Pages.size(); ++I)
        {
            const auto& Page = Pages[I];
            if (!Page || Page->Proxies.empty() || Page->Proxies.size() > FRenderProxyPage::Capacity
                || (I + 1 < Pages.size() && Page->Proxies.size() != FRenderProxyPage::Capacity))
                return Fail("Invalid render scene pagination");
            for (std::size_t J = 0; J < Page->Proxies.size(); ++J)
            {
                const auto& Proxy = Page->Proxies[J];
                ProxyIndex = I * FRenderProxyPage::Capacity + J;
                if (!IsValidRenderProxy(Proxy) || !Seen.insert(Proxy.Key()).second)
                    return Fail("Invalid or duplicate render proxy");
                switch (Proxy.Key().Kind)
                {
                case ERenderProxyKind::Sprite:
                case ERenderProxyKind::Billboard:
                case ERenderProxyKind::Camera:
                case ERenderProxyKind::Light:
                case ERenderProxyKind::Decal: break;
                case ERenderProxyKind::SkeletalMesh:
                case ERenderProxyKind::SplineMesh:
                case ERenderProxyKind::Landscape: Fixed.push_back(ProxyIndex); break;
                default:
                    if (Out.Batches.empty()) Out.Batches.emplace_back();
                    if (!Emit(Proxy)) return false;
                }
            }
        }
        // The GPU appends to one contiguous rigid range. Fixed streams then
        // use one draw range per object, in original scene order.
        for (const auto Index : Fixed)
        {
            ProxyIndex = Index;
            auto& Batch = Out.Batches.emplace_back();
            Batch.First = static_cast<std::uint32_t>(Out.Candidates.size());
            Batch.ObjectIndex = static_cast<std::uint32_t>(Out.Objects.size());
            if (!Emit((*Out.Snapshot)[Index])) return false;
        }
        // Selected LODs were validated during packing. Validate every
        // remaining source without allocating any additional vertex payload.
        for (const auto& [Key, Mesh] : Meshes)
            for (std::size_t I = 0; I < Mesh.Source.Channels.size(); ++I)
                if (!Mesh.Levels[I].Stored && !FVertexChannelStore::Validate(
                        Mesh.Source.Meta->Lods[I].VertexCount, Mesh.Source.Channels[I].Streams))
                    return Fail("Invalid vertex channels on unselected LOD");
        if (!Out.MaterialDisplacements.empty() && !ExpandDisplacements(Out.Candidates.Edit())) return false;
        // Keep the GPU draw order untouched. The identity rows double as the
        // duplicate check and merge index. Already ordered input stays linear.
        const auto Key = [&](const FObjectIdentity& Row) { return Row.Key(*Out.Snapshot); };
        if (!std::ranges::is_sorted(Out.Identities, {}, Key))
            std::ranges::sort(Out.Identities, {}, Key);
        for (std::size_t I = 1; I < Out.Identities.size(); ++I)
            if (Out.Identities[I].Instance.IsKnown() && Key(Out.Identities[I]) == Key(Out.Identities[I-1]))
                return Fail("Duplicate instance identity in proxy");
        return true;
    }

private:
    bool Fail(const char* Message)
    {
        Error = Message;
        return false;
    }

public:
    bool ExpandDisplacements(std::span<FCandidate> Remaining)
    {
        // Sections of the same instance are contiguous. Use one envelope
        // across all its LODs, including per-instance material overrides.
        while (!Remaining.empty())
        {
            const auto ObjectId = Remaining.front().Draw.ObjectIndex;
            std::size_t Count = 0;
            float Limit = 0;
            for (const auto& Draw : Remaining)
            {
                if (Draw.Draw.ObjectIndex != ObjectId) break;
                if (Draw.Intent.Allows(ERenderParticipation::VertexDisplacement))
                    Limit = std::max(Limit, Out.MaterialDisplacements[Draw.Draw.MaterialIndex]);
                ++Count;
            }
            if (Limit > 0)
            {
                auto Bounds = Remaining.front().HalfSize;
                for (unsigned Axis = 0; Axis < 3; ++Axis)
                {
                    auto& Half = Bounds[Axis];
                    // Compare the residual. Adding a tiny displacement to a
                    // very large bound directly can lose it even in double.
                    const float Large = std::max(Half, Limit), Small = std::min(Half, Limit);
                    if (Small > double(KMaxScreen) - Large) return Fail("Unrepresentable material displacement");
                    Half = Large + Small;
                    if (double(Half) - Large < Small) Half = std::nextafter(Half, KMaxScreen);
                    const auto Origin = std::abs(Remaining.front().Center[Axis]);
                    if (std::min(Origin, Half) > double(KMaxScreen) - std::max(Origin, Half))
                        return Fail("Displaced object bound overflow");
                }
                for (auto& Draw : Remaining.first(Count)) std::copy_n(Bounds.begin(), 3, Draw.HalfSize.begin());
            }
            Remaining = Remaining.subspan(Count);
        }
        return true;
    }

private:
    bool IndexSources(const FSceneInput& Input)
    {
        if (Input.Materials.size() > UINT32_MAX) return Fail("Material table overflow");
        Rows.reserve(Input.Materials.size());
        for (const auto Id : Input.Materials)
        {
            if (!Id.IsValid() || !Rows.emplace(Id, static_cast<std::uint32_t>(Rows.size())).second)
                return Fail("Invalid or duplicate material row");
        }
        Out.Materials.assign(Input.Materials.begin(), Input.Materials.end());
        for (const auto& [Key, Surface] : Input.LandscapeBindings)
        {
            const auto Row = Rows.find(Surface);
            if (!Key.IsValid() || Row == Rows.end()
                || !Painted.emplace(std::pair{Key.Material, Key.Weightmap}, Surface).second
                || !PaintedRows.insert(Row->second).second)
                return Fail("Missing or ambiguous landscape material binding");
        }
        if (!Input.MaterialDisplacements.empty())
        {
            if (Input.MaterialDisplacements.size() != Input.Materials.size()
                || !std::ranges::all_of(Input.MaterialDisplacements, [](float X) { return X >= 0 && std::isfinite(X); }))
                return Fail("Invalid material displacement table");
            Out.MaterialDisplacements.assign(Input.MaterialDisplacements.begin(), Input.MaterialDisplacements.end());
        }
        for (const auto& Mesh : Input.Meshes)
        {
            if (!Mesh.Mesh.IsValid() || !Mesh.Meta || !IsValidMeshMeta(*Mesh.Meta))
                return Fail("Invalid mesh metadata");
            auto [It, Inserted] = Meshes.emplace(FRevisionKey{Mesh.Mesh, Mesh.Revision}, FMeshEntry{Mesh});
            if (!Inserted) return Fail("Duplicate mesh revision");
            const bool Valid = Mesh.Meta->bIsSkinned
                ? Mesh.Rigid.empty() && It->second.Validate(Mesh.Skinned)
                : Mesh.Skinned.empty() && It->second.Validate(Mesh.Rigid);
            if (!Valid) return Fail("Invalid mesh payload, vertex or index range");
        }
        for (const auto& Stream : Input.Instances)
        {
            if (!Stream.Stream.IsValid() || !Streams.emplace(FRevisionKey{Stream.Stream, Stream.Revision}, &Stream).second)
                return Fail("Invalid or duplicate instance stream revision");
        }
        for (const auto& Pose : Input.Poses)
        {
            if (!Pose.Pose.IsValid() || !Pose.Skeleton.IsValid() || Pose.Bones.empty()
                || Pose.Bones.size() > MaxRecords<FShaderMatrix4>
                || !std::ranges::all_of(Pose.Bones, ValidMatrix)
                || !Poses.emplace(FRevisionKey{Pose.Pose, Pose.Revision}, &Pose).second)
                return Fail("Invalid or duplicate bone palette");
        }
        for (const auto& Height : Input.Heights)
        {
            if (!Height.Heightmap.IsValid() || !Heights.emplace(Height.Heightmap, &Height).second)
                return Fail("Invalid or duplicate heightmap");
        }
        return true;
    }

    bool Emit(const FRenderProxy& P)
    {
        Candidate.Intent = P.Intent;
        Candidate.VisibilityMask = P.VisibilityMask;
        const auto World = FMat4::MakeTRS(P.RelativePosition, P.Rotation, P.Scale);
        return std::visit([&](const auto& Proxy)
        {
            using T = std::decay_t<decltype(Proxy)>;
            if constexpr (std::is_same_v<T, FLandscapeProxy>) return EmitLandscape(P, Proxy, World);
            else if constexpr (requires { Proxy.Mesh; }) return EmitMesh(P, Proxy, World);
            else return Fail("Unsupported mesh proxy");
        }, P.Payload);
    }

    bool Object(const FMat4& World, FAabb3 Bounds, FMeshInstanceId Instance = {})
    {
        if (Out.Objects.size() >= MaxRecords<FVertexObjectData>) return Fail("Object address overflow");
        auto& Data = Out.Objects.emplace_back();
        std::ranges::copy(World.M, Data.World.begin());
        Data.PreviousWorld = Data.World;
        if (!ValidMatrix(Data.World)) return Fail("Singular or non-finite object transform");
        const auto Center = Bounds.Center();
        const auto Half = Bounds.HalfExtent();
        if (!Bounds.IsValid() || !Center.IsFinite() || !Half.IsFinite()) return Fail("Invalid object bounds");
        Candidate.Center = {Center.X, Center.Y, Center.Z, 0};
        Candidate.HalfSize = {Half.X, Half.Y, Half.Z, 0};
        Candidate.Draw.ObjectIndex = static_cast<std::uint32_t>(Out.Objects.size() - 1);
        Candidate.Batch = static_cast<std::uint32_t>(Out.Batches.size() - 1);
        Out.Identities.push_back({ProxyIndex, Candidate.Draw.ObjectIndex, Candidate.Batch, Instance,
                                 Candidate.Intent, Candidate.VisibilityMask,
                                 static_cast<std::uint32_t>(Out.Candidates.size()), 0});
        return true;
    }

    bool Section(const FWindow& Window, std::uint32_t Vertex, std::uint32_t Index,
                 std::uint32_t Count, FAssetGuid Material)
    {
        const auto Row = Rows.find(Material);
        if (Row == Rows.end()) return Fail("Missing section material row");
        if (!PaintedRows.empty() && !Out.Batches.back().Landscape.IsValid() && PaintedRows.contains(Row->second))
            return Fail("Painted landscape row used without a weightmap");
        if (Out.Candidates.size() >= MaxRecords<FCandidate>) return Fail("Candidate address overflow");
        Candidate.Center[3] = Window.Low;
        Candidate.HalfSize[3] = Window.High;
        Candidate.Draw.VertexOffset = Vertex;
        Candidate.Draw.IndexOffset = Index;
        Candidate.Draw.MaterialIndex = Row->second;
        Candidate.IndexCount = Count;
        Out.Candidates.push_back(Candidate);
        ++Out.Identities.back().SectionCount;
        ++Out.Batches.back().Count;
        return true;
    }

    bool Skin(const FSkeletalMeshProxy& Proxy, const FMeshEntry& Mesh, const FLodWindows& Windows, FBatch& Batch)
    {
        Batch.Geometry = EGeometry::Skin;
        if (!Proxy.Pose.IsValid())
        {
            Batch.Bones.assign(Mesh.RequiredBones, FVertexObjectData::Identity);
            return true;
        }
        const auto It = Poses.find({Proxy.Pose, Proxy.PoseRevision});
        if (It == Poses.end() || It->second->Skeleton != Mesh.Source.Meta->SkeletonGuid
            || It->second->Bones.size() < Mesh.RequiredBones) return Fail("Missing or incompatible bone palette");
        const auto& Pose = *It->second;
        // Validate each reachable blended LOD once per mesh and pose revision
        // in this build. Sections and other objects share the same palette.
        if (Mesh.Blended.any())
        {
            auto& Checked = CheckedBlends[{Proxy.Mesh, Pose.Pose, Pose.Revision}];
            for (const auto& Window : Windows)
            {
                const auto Level = Window.Level;
                if (!Mesh.Blended[Level] || Checked[Level]) continue;
                for (const auto& V : Mesh.Source.Skinned[Level].Vertices)
                    if (!RegularBlend(V, Pose)) return Fail("Singular or non-finite skinning blend");
                Checked.set(Level);
            }
        }
        Batch.Bones.assign(Pose.Bones.begin(), Pose.Bones.end());
        return true;
    }

    template<class T>
    bool EmitMesh(const FRenderProxy& P, const T& Proxy, const FMat4& Parent)
    {
        constexpr bool Instanced = std::is_base_of_v<FInstancedStaticMeshProxy, T>;
        constexpr bool Skinned = std::is_same_v<T, FSkeletalMeshProxy>;
        std::uint64_t Revision = 0;
        if constexpr (std::is_same_v<T, FDynamicMeshProxy>) Revision = Proxy.GeometryRevision;
        const auto Found = Meshes.find({Proxy.Mesh, Revision});
        if (Found == Meshes.end()) return Fail("Missing mesh revision");
        auto& Mesh = Found->second;
        const auto& Meta = *Mesh.Source.Meta;
        if (Meta.bIsSkinned != Skinned) return Fail("Unexpected mesh vertex layout");
        FLodWindows Windows;
        if (!Windows.Build(Proxy.Lod, Meta.Lods.size(), [&](auto I) { return Meta.Lods[I].ScreenSizeHint; }))
            return Fail("Invalid mesh LOD thresholds or range");
        auto& Batch = Out.Batches.back();
        [[maybe_unused]] const FMeshInstanceStreamView* Stream = nullptr;
        std::uint32_t Count = 1;
        if constexpr (Instanced)
        {
            const auto& Range = Proxy.Instances;
            const auto It = Streams.find({Range.Stream, Range.Revision});
            if (It == Streams.end() || !It->second->Find(Range, 0)) return Fail("Missing or incomplete instance range");
            Stream = It->second;
            Count = Range.Count;
            InstanceBoxes.emplace(ProxyIndex, LocalBounds(Meta));
        }
        else if constexpr (Skinned)
        {
            if (!Skin(Proxy, Mesh, Windows, Batch)) return false;
        }
        else if constexpr (std::is_same_v<T, FSplineMeshProxy>)
        {
            Batch.Geometry = EGeometry::Spline;
            if (!PrepareSpline(Proxy.Segment, Mesh, Windows, Batch.Spline)) return Fail("Degenerate spline");
        }
        std::uint64_t SectionsPerObject = 0;
        for (const auto& Window : Windows) SectionsPerObject += Meta.Lods[Window.Level].Submeshes.size();
        if (!ReserveGroup(Out.Objects, Count) || !ReserveGroup(Out.Candidates, SectionsPerObject * Count))
            return Fail("Instance range exceeds shader address space");
        if (Count > Out.Identities.capacity()) Out.Identities.reserve(Out.Objects.capacity());
        for (const auto& Window : Windows)
            if (!Mesh.Upload(Out, Window.Level)) return Fail("Mesh buffer or 16-bit domain address overflow");
        if constexpr (Skinned)
        {
            auto& Binding = Skins[ProxyIndex];
            Binding.Skeleton = Meta.SkeletonGuid;
            Binding.RequiredBones = Mesh.RequiredBones;
            Binding.Batch = static_cast<std::uint32_t>(Out.Batches.size()-1);
            for (const auto& Window : Windows)
                if (Mesh.Blended[Window.Level])
                {
                    // A stored skin LOD has exactly one nonempty vertex
                    // interval. Share this set across all its scene proxies.
                    auto& Set = BlendsByOffset[Mesh.Levels[Window.Level].Vertex];
                    if (!Set) Set = CollectBlends(Mesh.Source.Skinned[Window.Level].Vertices);
                    Binding.Blends.push_back(Set);
                }
        }
        for (std::uint32_t I = 0; I < Count; ++I)
        {
            if constexpr (Instanced)
            {
                const auto* Item = Stream->Find(Proxy.Instances, I);
                if (!Item || !Item->IsValid()) return Fail("Invalid instance transform or intent");
                KnownInstances &= Item->Identity.IsKnown();
                Candidate.Intent = Item->Intent.Resolve(P.Intent);
                Candidate.VisibilityMask = P.VisibilityMask & Item->VisibilityMask;
                const auto World = Parent * Item->LocalTransform.ToRelativeMatrix();
                if (!Object(World, InstanceBounds(LocalBounds(Meta), World), Item->Identity)) return false;
            }
            else if (!Object(Parent, P.RelativeWorldAabb)) return false;
            if constexpr (!Skinned && !std::is_same_v<T, FSplineMeshProxy>)
            {
                if (!CoverDecodedPositions(Candidate, Out.Objects.back().World, Mesh.Bounds))
                    return Fail("Unrepresentable decoded mesh bounds");
            }
            for (const auto& Window : Windows)
            {
                using Bridge = FRenderSceneGraphics;
                const auto Level = Window.Level;
                bool Ok;
                if constexpr (Instanced)
                    Ok = Bridge::ResolveInstanceSections(Proxy, Meta, Level, *Stream, I, Sections);
                else if constexpr (std::is_same_v<T, FDynamicMeshProxy>)
                    Ok = Bridge::ResolveSections(Proxy, {Mesh.Source.Mesh, Revision, Meta}, Level, Sections);
                else
                    Ok = Bridge::ResolveSections(Proxy, Meta, Level, Sections);
                if (!Ok) return Fail("Unresolved mesh section or material override");
                const auto& Base = Mesh.Levels[Level];
                for (const auto& S : Sections)
                    if (!Section(Window, Base.Vertex, Base.Index + S.IndexOffset, S.IndexCount, S.Material)) return false;
            }
        }
        return true;
    }

    bool EmitLandscape(const FRenderProxy& P, const FLandscapeProxy& Proxy, const FMat4& World)
    {
        auto Material = Proxy.Material;
        if (Proxy.Weightmap.IsValid())
        {
            const auto Found = Painted.find({Proxy.Material, Proxy.Weightmap});
            if (Found == Painted.end()) return Fail("Unbound landscape material and weightmap");
            Material = Found->second;
        }
        const auto It = Heights.find(Proxy.Heightmap);
        if (It == Heights.end()) return Fail("Missing landscape heightmap");
        const auto& Source = *It->second;
        const auto Hints = Source.LodHints;
        FLodWindows Windows;
        if (!Windows.Build(Proxy.Lod, Hints.empty() ? 1 : Hints.size(),
            [&](auto I) { return Hints.empty() ? 1.f : Hints[I]; })) return Fail("Invalid landscape LOD range");
        if (!Object(World, P.RelativeWorldAabb)) return false;
        auto& Batch = Out.Batches.back();
        Batch.Geometry = EGeometry::Landscape;
        if (Proxy.Weightmap.IsValid()) Batch.Landscape = {Proxy.Material, Proxy.Weightmap};
        Batch.Heightmap = Source.Heightmap;
        Batch.Width = Source.Width;
        Batch.Height = Source.Height;
        Batch.Tile = {Out.Objects.back(), Proxy.QuadsX, Proxy.QuadsY, Source.OffsetX, Source.OffsetY,
                      Source.Spacing, Source.HeightScale, Source.HeightBias};
        if (!Batch.Tile.Fits(Source.Width, Source.Height)) return Fail("Invalid landscape tile extent");
        Candidate.VisibilityMask = P.VisibilityMask;

        // Grid IDs are local to a tile, independent of atlas and transforms.
        // Include the last row/column even when the step does not divide the tile.
        const auto X = Proxy.QuadsX, Y = Proxy.QuadsY;
        for (const auto& Window : Windows)
        {
            const auto Step = 1u << Window.Level;
            const auto Columns = 1u + (X - 1u) / Step;
            const auto RowsY = 1u + (Y - 1u) / Step;
            const auto Size = std::uint64_t{Columns} * RowsY * 6;
            auto [Range, Inserted] = Grids.try_emplace(std::tuple{X, Y, Step}, static_cast<std::uint32_t>(Out.Indices.size()));
            if (Inserted)
            {
                if (Size > UINT32_MAX - Out.Indices.size()) return Fail("Landscape index address overflow");
                Out.Indices.resize(Out.Indices.size() + static_cast<std::size_t>(Size));
                auto Dst = Out.Indices.begin() + Range->second;
                for (std::uint32_t V = 0; V < Y; V += Step)
                {
                    const auto Top = V * (X + 1);
                    const auto Bottom = std::min(V + Step, Y) * (X + 1);
                    for (std::uint32_t U = 0; U < X; U += Step)
                    {
                        const auto Right = std::min(U + Step, X);
                        const std::array Quad{Top + U, Top + Right, Bottom + U,
                                              Bottom + U, Top + Right, Bottom + Right};
                        Dst = std::copy(Quad.begin(), Quad.end(), Dst);
                    }
                }
            }
            if (!Section(Window, 0, Range->second, static_cast<std::uint32_t>(Size), Material)) return false;
        }
        return true;
    }

    FScene& Out;
    std::string& Error;
    std::unordered_map<FAssetGuid, std::uint32_t, FAssetGuidHasher> Rows;
    std::size_t ProxyIndex = 0;
    std::map<FRevisionKey, FMeshEntry> Meshes;
    std::map<FRevisionKey, const FMeshInstanceStreamView*> Streams;
    std::map<FRevisionKey, const FPoseSource*> Poses;
    std::map<std::tuple<FAssetGuid, FAssetGuid, std::uint64_t>, std::bitset<KMaxMeshLods>> CheckedBlends;
    std::map<std::uint32_t, FBlendSet> BlendsByOffset;
    std::unordered_map<FAssetGuid, const FHeightSource*, FAssetGuidHasher> Heights;
    std::map<std::pair<FAssetGuid, FAssetGuid>, FAssetGuid> Painted;
    std::unordered_set<std::uint32_t> PaintedRows;
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>, std::uint32_t> Grids;
    std::vector<FResolvedMeshSection> Sections;
    FCandidate Candidate{};
};

// Bounds are the only mesh metadata needed after a full import. Restrict the
// fast path to packets with invariant identity, section and batch layouts.
bool SameBatch(FRenderProxy Old, const FRenderProxy& Next)
{
    if (Old.Key() != Next.Key() || !IsValidRenderProxy(Next)) return false;
    Old.RelativeWorldAabb = Next.RelativeWorldAabb;
    const auto Range = [](auto& P) -> decltype(auto)
    {
        if (auto* Item = std::get_if<FFoliageProxy>(&P.Payload)) return (Item->Instances);
        return (std::get<FInstancedStaticMeshProxy>(P.Payload).Instances);
    };
    if (Range(Old).Revision == Range(Next).Revision) return false;
    Range(Old).Revision = Range(Next).Revision;
    return Old == Next;
}
} // namespace

struct FScene::FInstanceLayout
{
    std::map<std::size_t, FAabb3> Boxes;
    std::map<std::size_t, FSkinBinding> Skins;
};

class FSceneCompiler final : public IBackend
{
    template<class F>
    static bool CheckChanges(const FScene& Base, const FRenderSceneSnapshot& Snapshot, std::string& Error, F&& Accept)
    {
        const auto Fail = [&](const char* Message) { Error = Message; return false; };
        const auto Proxies = Snapshot->ChangesSince(Base.Snapshot);
        if (!Proxies || Snapshot->Revision <= Base.Snapshot->Revision
            || Snapshot->Pages.size() != Base.Snapshot->Pages.size())
            return Fail("Missing direct predecessor or changed scene layout");
        std::unordered_set<std::size_t> Declared;
        for (const auto& Proxy : *Proxies)
        {
            const auto I = Proxy.Before;
            if (I != Proxy.After || I >= Base.Snapshot->Size() || !Declared.insert(I).second
                || (*Base.Snapshot)[I].Key() != Proxy.Key)
                return Fail("Expected stable proxy identities and indices");
        }
        // Even an alternative publisher cannot establish continuity by
        // omitting a change or reporting an index outside a page.
        std::size_t Verified = 0;
        for (std::size_t I = 0; I < Snapshot->Pages.size(); ++I)
        {
            const auto& Current = Snapshot->Pages[I];
            const auto& Before = Base.Snapshot->Pages[I];
            if (Current == Before) continue;
            if (!Current || Current->Proxies.size() != Before->Proxies.size())
                return Fail("Invalid instance scene pagination");
            for (std::size_t J = 0; J < Current->Proxies.size(); ++J)
            {
                const auto& A = Before->Proxies[J];
                const auto& B = Current->Proxies[J];
                if (A == B) continue;
                const auto Index = I*FRenderProxyPage::Capacity+J;
                if (!Declared.contains(Index) || A.Key() != B.Key() || !IsValidRenderProxy(B))
                    return Fail("Incomplete update or changed proxy layout");
                // These proxy kinds are deliberately absent from Run's
                // geometry. A following camera must not force a full import.
                switch (A.Key().Kind)
                {
                case ERenderProxyKind::Sprite:
                case ERenderProxyKind::Billboard:
                case ERenderProxyKind::Camera:
                case ERenderProxyKind::Light:
                case ERenderProxyKind::Decal: break;
                default:
                    if (!Accept(Index, A, B))
                        return Fail("Changed geometry or batch layout");
                }
                ++Verified;
            }
        }
        if (Verified != Declared.size()) return Fail("Unchanged proxy in change set");
        return true;
    }
    static void Seal(const std::shared_ptr<FScene>& Scene) noexcept
    {
        Scene->Publication = Scene;
        Scene->Objects.Sealed = Scene->Candidates.Sealed = Scene->Identities.Sealed = true;
        Scene->Vertices.Sealed = Scene->Indices.Sealed = Scene->VertexDomains.Sealed = true;
        Scene->SkinVertices.Sealed = true;
    }

public:
    std::shared_ptr<const FScene> Build(const FSceneInput& Input, std::string& Error) const override
    {
        Error.clear();
        auto Scene = std::make_shared<FScene>();
        FBuild Compiler(*Scene, Error);
        if (!Compiler.Run(Input)) return {};
        if (!Compiler.Skins.empty() || (Compiler.KnownInstances && !Compiler.InstanceBoxes.empty()
            && Scene->Batches.size() == 1 && Scene->Batches.front().Geometry == EGeometry::Rigid))
        {
            auto Layout = std::make_shared<FScene::FInstanceLayout>();
            Layout->Boxes = std::move(Compiler.InstanceBoxes);
            Layout->Skins = std::move(Compiler.Skins);
            Scene->Layout = std::move(Layout);
            Scene->KnownInstances = Compiler.KnownInstances;
        }
        // Build owns all writable views. Share immutable pool storage even
        // when a mixed packet cannot use rigid transform-only publication.
        Seal(Scene);
        return Scene;
    }

    static std::shared_ptr<const FScene> Poses(const FScene& Base, FRenderSceneSnapshot Snapshot,
        std::span<const FPoseSource> Sources, std::string& Error)
    {
        Error.clear();
        const auto Fail = [&](const char* Message) -> std::shared_ptr<const FScene>
        {
            Error = Message;
            return {};
        };
        if (!Snapshot || !Base.Layout || Base.Layout->Skins.empty() || Base.Publication.lock().get() != &Base
            || Snapshot->Dimension != Base.Snapshot->Dimension || Snapshot->Origin != Base.Snapshot->Origin
            || !Snapshot->Revision || !FRenderScenePacket::SameScene(Base.Snapshot, Snapshot))
            return Fail("Expected the same published skinned scene and origin");
        if (Snapshot == Base.Snapshot && Sources.empty()) return Base.Publication.lock();

        std::map<FRevisionKey, const FPoseSource*> Inputs;
        for (const auto& P : Sources)
            if (!P.Pose.IsValid() || !P.Skeleton.IsValid() || P.Bones.empty() || P.Bones.size() > MaxRecords<FShaderMatrix4>
                || !std::ranges::all_of(P.Bones, ValidMatrix)
                || !Inputs.emplace(FRevisionKey{P.Pose,P.Revision}, &P).second)
                return Fail("Invalid or duplicate pose source");

        std::vector<std::size_t> Changed;
        if (!CheckChanges(Base, Snapshot, Error, [&](std::size_t I, FRenderProxy Before, const FRenderProxy& After)
        {
            if (!Base.Layout->Skins.contains(I) || !std::holds_alternative<FSkeletalMeshProxy>(After.Payload)) return false;
            Before.RelativePosition = After.RelativePosition;
            Before.Rotation = After.Rotation;
            Before.Scale = After.Scale;
            Before.RelativeWorldAabb = After.RelativeWorldAabb;
            auto& A = std::get<FSkeletalMeshProxy>(Before.Payload);
            const auto& B = std::get<FSkeletalMeshProxy>(After.Payload);
            A.Pose = B.Pose;
            A.PoseRevision = B.PoseRevision;
            A.Palette = B.Palette;
            Changed.push_back(I);
            return Before == After;
        })) return {};

        auto Next = std::make_shared<FScene>(Base);
        Next->Snapshot = std::move(Snapshot);
        FBuild Compiler(*Next,Error);
        std::vector<FCandidate> Sections;
        for (const auto I : Changed)
        {
            const auto& Binding = Base.Layout->Skins.at(I);
            auto& Batch = Next->Batches[Binding.Batch];
            const auto& P = (*Next->Snapshot)[I];
            const auto& Skin = std::get<FSkeletalMeshProxy>(P.Payload);
            const auto& Prior = std::get<FSkeletalMeshProxy>((*Base.Snapshot)[I].Payload);
            if (!Skin.Pose.IsValid())
                Batch.Bones.assign(Binding.RequiredBones, FVertexObjectData::Identity);
            else if (Prior.Pose != Skin.Pose || Prior.PoseRevision != Skin.PoseRevision || Prior.Palette != Skin.Palette)
            {
                const auto It = Inputs.find({Skin.Pose,Skin.PoseRevision});
                if (It == Inputs.end() || It->second->Skeleton != Binding.Skeleton
                    || It->second->Bones.size() < Binding.RequiredBones) return Fail("Missing or incompatible pose");
                const auto& Pose = *It->second;
                for (const auto& Set : Binding.Blends)
                    for (const auto& InputsForVertex : *Set)
                        if (!RegularBlend(InputsForVertex,Pose)) return Fail("Singular or non-finite skinning blend");
                Batch.Bones.assign(Pose.Bones.begin(),Pose.Bones.end());
            }
            auto Object = Base.Objects[Batch.ObjectIndex];
            const auto World = FMat4::MakeTRS(P.RelativePosition,P.Rotation,P.Scale);
            std::ranges::copy(World.M,Object.World.begin());
            Object.PreviousWorld = Object.World;
            const auto Center = P.RelativeWorldAabb.Center(), Half = P.RelativeWorldAabb.HalfExtent();
            if (!ValidMatrix(Object.World) || !P.RelativeWorldAabb.IsValid() || !Center.IsFinite() || !Half.IsFinite())
                return Fail("Invalid pose transform or bounds");
            auto& Objects = Next->Objects;
            Objects.EditPage(Batch.ObjectIndex/Objects.PageSize)[Batch.ObjectIndex%Objects.PageSize] = Object;
            Sections.clear();
            for (std::size_t J = 0; J < Batch.Count; ++J)
            {
                auto& C = Sections.emplace_back(Base.Candidates[Batch.First+J]);
                C.Center = {Center.X,Center.Y,Center.Z,C.Center[3]};
                C.HalfSize = {Half.X,Half.Y,Half.Z,C.HalfSize[3]};
            }
            if (!Next->MaterialDisplacements.empty() && !Compiler.ExpandDisplacements(Sections)) return {};
            auto& Table = Next->Candidates;
            for (std::size_t J = 0; J < Batch.Count; ++J)
            {
                const auto At = Batch.First+J;
                Table.EditPage(At/Table.PageSize)[At%Table.PageSize] = Sections[J];
            }
        }
        // Shared palette keys must produce identical bones on every consumer,
        // including instances whose proxy stayed unchanged.
        std::set<FRevisionKey> Matched;
        for (const auto& [Index,Binding] : Base.Layout->Skins)
        {
            const auto& S = std::get<FSkeletalMeshProxy>((*Next->Snapshot)[Index].Payload);
            const auto It = Inputs.find({S.Pose,S.PoseRevision});
            if (It == Inputs.end()) continue;
            const auto& Pose = *It->second;
            if (Binding.Skeleton != Pose.Skeleton ||
                !std::ranges::equal(Pose.Bones,Next->Batches[Binding.Batch].Bones))
                return Fail("Inconsistent palette for a shared pose revision");
            Matched.insert(It->first);
        }
        if (Matched.size() != Inputs.size()) return Fail("Unreferenced pose source");
        Seal(Next);
        return Next;
    }

    std::shared_ptr<const FScene> UpdateTransforms(const FScene& Base, FRenderSceneSnapshot Snapshot,
        std::span<const FMeshInstanceTransformChange> Changes, std::string& Error) const override
    {
        Error.clear();
        const auto Fail = [&](const char* Message) -> std::shared_ptr<const FScene>
        {
            Error = Message;
            return {};
        };
        if (!Snapshot || !Base.SharesRigidLayout(Base) || Snapshot->Dimension != Base.Snapshot->Dimension
            || Snapshot->Origin != Base.Snapshot->Origin || !Snapshot->Revision
            || !FRenderScenePacket::SameScene(Base.Snapshot, Snapshot))
            return Fail("Expected the same rigid scene and origin");
        if (Snapshot == Base.Snapshot && Changes.empty()) return Base.Publication.lock();
        std::unordered_set<std::size_t> Revised;
        if (!CheckChanges(Base, Snapshot, Error, [&](std::size_t Index, const auto& A, const auto& B)
        {
            if (!Base.Layout->Boxes.contains(Index) || !SameBatch(A,B)) return false;
            Revised.insert(Index);
            return true;
        })) return {};
        auto Next = std::make_shared<FScene>(Base);
        Next->Snapshot = std::move(Snapshot);
        std::unordered_set<std::uint32_t> Written;
        std::vector<FCandidate> Sections;
        FBuild Compiler(*Next, Error);
        for (const auto& Change : Changes)
        {
            const auto Key = std::tuple{Change.Proxy.Object, Change.Proxy.Kind,
                                        Change.Identity.Index, Change.Identity.Generation};
            const auto KeyOf = [&](const FObjectIdentity& Row) { return Row.Key(*Base.Snapshot); };
            const auto Row = std::ranges::lower_bound(Base.Identities, Key, {}, KeyOf);
            if (!Change.Identity.IsKnown() || Row == Base.Identities.end() || KeyOf(*Row) != Key
                || !Revised.contains(Row->Proxy) || !Written.insert(Row->Object).second)
                return Fail("Unknown, duplicate or unrevised instance identity");
            FMeshInstance Instance;
            Instance.LocalTransform = Change.LocalTransform;
            if (!Instance.IsValid()) return Fail("Invalid local transform");
            const auto& P = (*Next->Snapshot)[Row->Proxy];
            const auto World = FMat4::MakeTRS(P.RelativePosition, P.Rotation, P.Scale)
                * Instance.LocalTransform.ToRelativeMatrix();
            auto Object = Base.Objects[Row->Object];
            std::ranges::copy(World.M, Object.World.begin());
            Object.PreviousWorld = Object.World;
            const auto Bounds = InstanceBounds(Base.Layout->Boxes.at(Row->Proxy), World);
            const auto Center = Bounds.Center(), Half = Bounds.HalfExtent();
            if (!ValidMatrix(Object.World) || !Bounds.IsValid() || !Center.IsFinite() || !Half.IsFinite())
                return Fail("Invalid instance transform or bounds");
            Sections.clear();
            for (std::size_t I = Row->FirstSection; I < Row->FirstSection + Row->SectionCount; ++I)
            {
                auto& C = Sections.emplace_back(Base.Candidates[I]);
                C.Center = {Center.X, Center.Y, Center.Z, C.Center[3]};
                C.HalfSize = {Half.X, Half.Y, Half.Z, C.HalfSize[3]};
                const auto Domain = Base.VertexDomains[C.Draw.VertexOffset];
                if (!CoverDecodedPositions(C, Object.World, Base.QuantizationBounds[Domain]))
                    return Fail("Unrepresentable decoded instance bounds");
            }
            if (!Next->MaterialDisplacements.empty() && !Compiler.ExpandDisplacements(Sections)) return {};
            auto& Objects = Next->Objects;
            Objects.EditPage(Row->Object / Objects.PageSize)[Row->Object % Objects.PageSize] = Object;
            auto& Table = Next->Candidates;
            for (std::size_t I = 0; I < Sections.size(); ++I)
            {
                const auto At = Row->FirstSection + I;
                Table.EditPage(At/Table.PageSize)[At%Table.PageSize] = Sections[I];
            }
        }
        Seal(Next);
        return Next;
    }
};

std::shared_ptr<const FScene> UpdatePoses(const FScene& Base, FRenderSceneSnapshot Snapshot,
    std::span<const FPoseSource> Poses, std::string& Error)
{
    return FSceneCompiler::Poses(Base, std::move(Snapshot), Poses, Error);
}

std::unique_ptr<IBackend> CreateBackend()
{
    return std::make_unique<FSceneCompiler>();
}
} // namespace Maho::GPUDriven
