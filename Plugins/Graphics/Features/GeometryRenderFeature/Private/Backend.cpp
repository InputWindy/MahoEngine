// Copyright (c) 2026 Maho Engine contributors.
#include <GPUDriven/Backend.h>
#include <GPUDriven/Detail/QuantizedStreams.h>

#include <RenderScene/IRenderScene.h>
#include <RenderScene/RenderSceneGraphics.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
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
bool ReserveGroup(std::vector<T>& Records, std::uint64_t Count)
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

// Mirror FSkinVertexFactory's normalized UNorm16 weights. The affine
// translation has no effect on the normal transform's determinant.
bool RegularBlend(const FSkinnedMeshVertex& V, const FPoseSource& Pose)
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
    const auto Regular = [&](std::span<const FShaderMatrix4> Bones)
    {
        FVec3 X{}, Y{}, Z{};
        for (unsigned I = 0; I < 4; ++I)
        {
            const auto W = Weights[I];
            if (W == 0) continue;
            const auto& M = Bones[V.BoneIndices[I]];
            X += FVec3{M[0], M[1], M[2]} * W;
            Y += FVec3{M[4], M[5], M[6]} * W;
            Z += FVec3{M[8], M[9], M[10]} * W;
        }
        const float Det = X.Dot(Y.Cross(Z));
        return std::isfinite(Det) && Det != 0;
    };
    return Regular(Pose.Bones) && (Pose.PreviousBones.empty() || Pose.PreviousBones.data() == Pose.Bones.data()
        || Regular(Pose.PreviousBones));
}

// Use the full affine product, including shear from an instance rotating
// inside a non-uniformly scaled parent. Do not transform the batch AABB.
FAabb3 InstanceBounds(const FMeshAssetMeta& Meta, const FMat4& World)
{
    const FAabb3 Local{{Meta.BoundsMin[0], Meta.BoundsMin[1], Meta.BoundsMin[2]},
                       {Meta.BoundsMax[0], Meta.BoundsMax[1], Meta.BoundsMax[2]}};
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
            if (!Store(Source.Skinned[Level], Output.SkinVertices, Output.Indices, Levels[Level])) return false;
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
        if (!Store(Source.Rigid[Level], Output.Vertices, Output.Indices, Levels[Level])) return false;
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

class FBuild
{
public:
    FBuild(FScene& Scene, std::string& Diagnostic) : Out(Scene), Error(Diagnostic) {}

    bool Run(const FSceneInput& Input)
    {
        Out.Snapshot = Input.Snapshot;
        if (!Out.Snapshot || !Out.Snapshot->Revision || Out.Snapshot->Dimension != ESpaceDimType::Space3D
            || !Out.Snapshot->Origin.IsFinite()) return Fail("Expected a published 3D render scene");
        if (!IndexSources(Input)) return false;
        for (const auto& Previous : Input.PreviousTransforms)
            if (!ValidMatrix(Previous.World) || (Previous.Intent && !Previous.Intent->IsValid())
                || !Transforms.emplace(std::tuple{Previous.Proxy.Object, Previous.Proxy.Kind, Previous.Instance}, &Previous).second)
                return Fail("Invalid or duplicate previous instance state");

        std::unordered_set<FRenderProxyKey, FProxyHash> Seen;
        std::vector<const FRenderProxy*> Fixed;
        const auto& Pages = Out.Snapshot->Pages;
        if (!Pages.empty() && !Pages.back()) return Fail("Null scene page");
        Seen.reserve(Out.Snapshot->Size());
        for (std::size_t I = 0; I < Pages.size(); ++I)
        {
            const auto& Page = Pages[I];
            if (!Page || Page->Proxies.empty() || Page->Proxies.size() > FRenderProxyPage::Capacity
                || (I + 1 < Pages.size() && Page->Proxies.size() != FRenderProxyPage::Capacity))
                return Fail("Invalid render scene pagination");
            for (const auto& Proxy : Page->Proxies)
            {
                if (!IsValidRenderProxy(Proxy) || !Seen.insert(Proxy.Key()).second)
                    return Fail("Invalid or duplicate render proxy");
                switch (Proxy.Key().Kind)
                {
                case ERenderProxyKind::Sprite:
                case ERenderProxyKind::Camera:
                case ERenderProxyKind::Light:
                case ERenderProxyKind::Decal: break;
                case ERenderProxyKind::SkeletalMesh:
                case ERenderProxyKind::SplineMesh:
                case ERenderProxyKind::Landscape: Fixed.push_back(&Proxy); break;
                default:
                    if (Out.Batches.empty()) Out.Batches.emplace_back();
                    if (!Emit(Proxy)) return false;
                }
            }
        }
        // The GPU appends to one contiguous rigid range. Fixed streams then
        // use one draw range per object, in original scene order.
        for (const auto* Proxy : Fixed)
        {
            auto& Batch = Out.Batches.emplace_back();
            Batch.First = static_cast<std::uint32_t>(Out.Candidates.size());
            Batch.ObjectIndex = static_cast<std::uint32_t>(Out.Objects.size());
            if (!Emit(*Proxy)) return false;
        }
        // Selected LODs were validated during packing. Validate every
        // remaining source without allocating any additional vertex payload.
        for (const auto& [Key, Mesh] : Meshes)
            for (std::size_t I = 0; I < Mesh.Source.Channels.size(); ++I)
                if (!Mesh.Levels[I].Stored && !FVertexChannelStore::Validate(
                        Mesh.Source.Meta->Lods[I].VertexCount, Mesh.Source.Channels[I].Streams))
                    return Fail("Invalid vertex channels on unselected LOD");
        if (!Transforms.empty()) return Fail("Previous transform has no matching proxy instance");
        if (!Out.MaterialDisplacements.empty() && !ExpandDisplacements()) return false;
        return true;
    }

private:
    bool Fail(const char* Message)
    {
        Error = Message;
        return false;
    }

    bool ExpandDisplacements()
    {
        // Sections of the same instance are contiguous. Use one envelope
        // across all its LODs, including per-instance material overrides.
        auto Remaining = std::span(Out.Candidates);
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
                || (!Pose.PreviousBones.empty() && Pose.Bones.size() != Pose.PreviousBones.size())
                || !std::ranges::all_of(Pose.Bones, ValidMatrix) || !std::ranges::all_of(Pose.PreviousBones, ValidMatrix)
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

    bool Object(const FMat4& World, FAabb3 Bounds, FRenderProxyKey Key, std::uint32_t Instance = 0)
    {
        if (Out.Objects.size() >= MaxRecords<FVertexObjectData>) return Fail("Object address overflow");
        auto& Data = Out.Objects.emplace_back();
        std::ranges::copy(World.M, Data.World.begin());
        Data.PreviousWorld = Data.World;
        if (!Transforms.empty())
        {
            const auto It = Transforms.find({Key.Object,Key.Kind,Instance});
            if (It != Transforms.end())
            {
                const auto& Previous = *It->second;
                Data.PreviousWorld = Previous.World;
                // Store rejection, so unchanged instances cost no extra
                // storage and retain the zero-initialized object record.
                if (Previous.VisibilityMask && (Candidate.VisibilityMask & ~*Previous.VisibilityMask))
                    Data.Padding[1] = ~*Previous.VisibilityMask;
                if (Previous.Intent)
                {
                    using E = ERenderParticipation;
                    constexpr auto WPO = E::VertexDisplacement;
                    constexpr auto Views = static_cast<std::uint32_t>(E::MainView)
                        | static_cast<std::uint32_t>(E::Capture) | static_cast<std::uint32_t>(E::ContributeGI);
                    Data.Padding[2] = Previous.Intent->Allows(WPO) != Candidate.Intent.Allows(WPO)
                        ? Views : Candidate.Intent.Flags & ~Previous.Intent->Flags & Views;
                }
                Transforms.erase(It);
            }
        }
        if (!ValidMatrix(Data.World)) return Fail("Singular or non-finite object transform");
        const auto Center = Bounds.Center();
        const auto Half = Bounds.HalfExtent();
        if (!Bounds.IsValid() || !Center.IsFinite() || !Half.IsFinite()) return Fail("Invalid object bounds");
        Candidate.Center = {Center.X, Center.Y, Center.Z, 0};
        Candidate.HalfSize = {Half.X, Half.Y, Half.Z, 0};
        Candidate.Draw.ObjectIndex = static_cast<std::uint32_t>(Out.Objects.size() - 1);
        Candidate.Batch = static_cast<std::uint32_t>(Out.Batches.size() - 1);
        return true;
    }

    bool Section(const FWindow& Window, std::uint32_t Vertex, std::uint32_t Index,
                 std::uint32_t Count, FAssetGuid Material)
    {
        const auto Row = Rows.find(Material);
        if (Row == Rows.end()) return Fail("Missing section material row");
        if (Out.Candidates.size() >= MaxRecords<FCandidate>) return Fail("Candidate address overflow");
        Candidate.Center[3] = Window.Low;
        Candidate.HalfSize[3] = Window.High;
        Candidate.Draw.VertexOffset = Vertex;
        Candidate.Draw.IndexOffset = Index;
        Candidate.Draw.MaterialIndex = Row->second;
        Candidate.IndexCount = Count;
        Out.Candidates.push_back(Candidate);
        ++Out.Batches.back().Count;
        return true;
    }

    bool Skin(const FSkeletalMeshProxy& Proxy, const FMeshEntry& Mesh, const FLodWindows& Windows, FBatch& Batch)
    {
        Batch.Geometry = EGeometry::Skin;
        if (!Proxy.Pose.IsValid())
        {
            Batch.Bones.assign(Mesh.RequiredBones, FVertexObjectData::Identity);
            Batch.PreviousBones = Batch.Bones;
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
        const auto Previous = Pose.PreviousBones.empty() ? Pose.Bones : Pose.PreviousBones;
        Batch.Bones.assign(Pose.Bones.begin(), Pose.Bones.end());
        Batch.PreviousBones.assign(Previous.begin(), Previous.end());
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
        for (const auto& Window : Windows)
            if (!Mesh.Upload(Out, Window.Level)) return Fail("Mesh buffer or 16-bit domain address overflow");
        for (std::uint32_t I = 0; I < Count; ++I)
        {
            if constexpr (Instanced)
            {
                const auto* Item = Stream->Find(Proxy.Instances, I);
                if (!Item || !Item->IsValid()) return Fail("Invalid instance transform or intent");
                Candidate.Intent = Item->Intent.Resolve(P.Intent);
                Candidate.VisibilityMask = P.VisibilityMask & Item->VisibilityMask;
                const auto World = Parent * Item->LocalTransform.ToRelativeMatrix();
                if (!Object(World, InstanceBounds(Meta, World), P.Key(), I)) return false;
            }
            else if (!Object(Parent, P.RelativeWorldAabb, P.Key())) return false;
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
        if (Proxy.Weightmap.IsValid()) return Fail("Landscape weightmaps require a layered material");
        const auto It = Heights.find(Proxy.Heightmap);
        if (It == Heights.end()) return Fail("Missing landscape heightmap");
        const auto& Source = *It->second;
        const auto Hints = Source.LodHints;
        FLodWindows Windows;
        if (!Windows.Build(Proxy.Lod, Hints.empty() ? 1 : Hints.size(),
            [&](auto I) { return Hints.empty() ? 1.f : Hints[I]; })) return Fail("Invalid landscape LOD range");
        if (!Object(World, P.RelativeWorldAabb, P.Key())) return false;
        auto& Batch = Out.Batches.back();
        Batch.Geometry = EGeometry::Landscape;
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
            if (!Section(Window, 0, Range->second, static_cast<std::uint32_t>(Size), Proxy.Material)) return false;
        }
        return true;
    }

    FScene& Out;
    std::string& Error;
    std::unordered_map<FAssetGuid, std::uint32_t, FAssetGuidHasher> Rows;
    std::map<std::tuple<std::uint64_t, ERenderProxyKind, std::uint32_t>, const FPreviousTransform*> Transforms;
    std::map<FRevisionKey, FMeshEntry> Meshes;
    std::map<FRevisionKey, const FMeshInstanceStreamView*> Streams;
    std::map<FRevisionKey, const FPoseSource*> Poses;
    std::map<std::tuple<FAssetGuid, FAssetGuid, std::uint64_t>, std::bitset<KMaxMeshLods>> CheckedBlends;
    std::unordered_map<FAssetGuid, const FHeightSource*, FAssetGuidHasher> Heights;
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>, std::uint32_t> Grids;
    std::vector<FResolvedMeshSection> Sections;
    FCandidate Candidate{};
};

class FBackend final : public IBackend
{
public:
    std::shared_ptr<const FScene> Build(const FSceneInput& Input, std::string& Error) const override
    {
        Error.clear();
        auto Scene = std::make_shared<FScene>();
        if (!FBuild(*Scene, Error).Run(Input)) return {};
        return Scene;
    }
};
} // namespace

std::unique_ptr<IBackend> CreateBackend()
{
    return std::make_unique<FBackend>();
}
} // namespace Maho::GPUDriven
