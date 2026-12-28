// Adapted from Maho2 SurfaceCache (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include "CaptureInternal.h"
#include "MeshCardBuilder.h"
#include <StreamingCore/PageAllocator.h>
#include <array>
#include <numbers>
#include <unordered_set>

namespace Maho::SurfaceCache::Detail
{
namespace
{
// The capture is immutable. Pages can be recycled only after releasing the
// entire snapshot, so never evict a live tile while packing another mesh.
struct FCardPageAllocator
{
    static constexpr std::uint32_t KTilesPerAxis = 8;
    Streaming::FBinaryHeapPageAllocator Pages;
    std::vector<std::uint64_t> Occupancy;
    std::vector<std::uint32_t> ActivePages;
[[nodiscard]] static std::uint64_t RectMask(std::uint32_t CellX, std::uint32_t CellY,
		std::uint32_t CellsX, std::uint32_t CellsY) noexcept
	{
		std::uint64_t Mask = 0u;
		for (std::uint32_t Y = CellY; Y < CellY + CellsY && Y < KTilesPerAxis; ++Y)
		{
			for (std::uint32_t X = CellX; X < CellX + CellsX && X < KTilesPerAxis; ++X)
			{
				Mask |= std::uint64_t{ 1 } << (Y * KTilesPerAxis + X);
			}
		}
		return Mask;
	}

	[[nodiscard]] bool TryPlaceTile(std::uint32_t CellsX, std::uint32_t CellsY, std::uint32_t& OutPage,
		std::uint32_t& OutCellX, std::uint32_t& OutCellY) const noexcept
	{
		OutPage  = KSurfaceCacheInvalidIndex;
		OutCellX = 0u;
		OutCellY = 0u;
		if (CellsX == 0u || CellsY == 0u || CellsX > KTilesPerAxis || CellsY > KTilesPerAxis)
		{
			return false;
		}
		for (const std::uint32_t Page : ActivePages)
		{
			if (Occupancy[Page] == UINT64_MAX) continue;
			for (std::uint32_t CellY = 0u; CellY + CellsY <= KTilesPerAxis; CellY += CellsY)
			{
				for (std::uint32_t CellX = 0u; CellX + CellsX <= KTilesPerAxis; CellX += CellsX)
				{
					const std::uint64_t Mask = RectMask(CellX, CellY, CellsX, CellsY);
					if ((Occupancy[Page] & Mask) == 0u)
					{
						OutPage  = Page;
						OutCellX = CellX;
						OutCellY = CellY;
						return true;
					}
				}
			}
		}
		return false;
	}

	[[nodiscard]] bool AcquireTile(std::uint32_t CellsX, std::uint32_t CellsY, std::uint32_t ResLevel,
		std::uint64_t Frame, std::uint32_t OwnerId, std::uint32_t& OutPage, std::uint32_t& OutCellX,
		std::uint32_t& OutCellY)
	{
		if (TryPlaceTile(CellsX, CellsY, OutPage, OutCellX, OutCellY))
		{
			Occupancy[OutPage] |= RectMask(OutCellX, OutCellY, CellsX, CellsY);
			return true;
		}
		if (ActivePages.size() == Occupancy.size()) return false;
		const std::uint32_t Page = Pages.Allocate(ResLevel, Frame, OwnerId);
		if (Page == Streaming::KPageAllocatorInvalidPage)
		{
			return false;
		}
		ActivePages.push_back(Page);
		Occupancy[Page] = RectMask(0u, 0u, CellsX, CellsY);
		OutPage  = Page;
		OutCellX = 0u;
		OutCellY = 0u;
		return true;
	}
};

[[nodiscard]] inline FVec3 SkyDomeGradient(const FSkyDome& Params, const FVec3& Direction) noexcept
{
	const FVec3 Unit = Direction.Normalized();
	const float Y    = (std::max)(-1.0f, (std::min)(Unit.Y, 1.0f));
	const float Y2   = Y * Y;

	FVec3 Color;
	const float Horizon[3] = { Params.HorizonColor.X, Params.HorizonColor.Y, Params.HorizonColor.Z };
	const float Zenith[3]  = { Params.ZenithColor.X, Params.ZenithColor.Y, Params.ZenithColor.Z };
	const float Ground[3]  = { Params.GroundColor.X, Params.GroundColor.Y, Params.GroundColor.Z };
	float       Out[3]     = { 0.0f, 0.0f, 0.0f };
	for (int Channel = 0; Channel < 3; ++Channel)
	{
		const float B = (Zenith[Channel] - Ground[Channel]) * 0.5f;
		const float C = (Zenith[Channel] + Ground[Channel]) * 0.5f - Horizon[Channel];
		Out[Channel]  = (std::max)(0.0f, Horizon[Channel] + B * Y + C * Y2);
	}
	Color.X = Out[0];
	Color.Y = Out[1];
	Color.Z = Out[2];
	return Color;
}

[[nodiscard]] inline FVec3 SkyDomeRadiance(const FSkyDome& Params, const FVec3& Direction) noexcept
{
	const FVec3 Unit   = Direction.Normalized();
	const FVec3 Base   = SkyDomeGradient(Params, Unit);
	const FVec3 SunDir = Params.SunDirection.Normalized();
	if (!(SunDir.LengthSq() > 0.0f) || !(Params.SunDiskIntensity > 0.0f))
	{
		return Base;
	}
	const float CosAngle = (std::max)(0.0f, Unit.Dot(SunDir));
	const float Lobe     = std::pow(CosAngle, (std::max)(1.0f, Params.SunDiskSharpness));
	const float Scale    = Lobe * Params.SunDiskIntensity;
	return FVec3{ Base.X + Params.SunDiskColor.X * Scale, Base.Y + Params.SunDiskColor.Y * Scale,
		Base.Z + Params.SunDiskColor.Z * Scale };
}

inline void Sh9EvaluateBasis(const FVec3& Direction, float (&OutBasis)[9]) noexcept
{
	const FVec3 Unit = Direction.Normalized();
	const float X = Unit.X;
	const float Y = Unit.Y;
	const float Z = Unit.Z;
	OutBasis[0] = 0.282095f;
	OutBasis[1] = 0.488603f * Y;
	OutBasis[2] = 0.488603f * Z;
	OutBasis[3] = 0.488603f * X;
	OutBasis[4] = 1.092548f * X * Y;
	OutBasis[5] = 1.092548f * Y * Z;
	OutBasis[6] = 0.315392f * (3.0f * Z * Z - 1.0f);
	OutBasis[7] = 1.092548f * X * Z;
	OutBasis[8] = 0.546274f * (X * X - Y * Y);
}

[[nodiscard]] inline FVec3 SkyCubeFaceDirection(std::uint32_t Face, float U, float V) noexcept
{
	const float S = U * 2.0f - 1.0f;
	const float T = V * 2.0f - 1.0f;
	switch (Face % 6u)
	{
	case 0u: return FVec3{ 1.0f, -T, -S }.Normalized();
	case 1u: return FVec3{ -1.0f, -T, S }.Normalized();
	case 2u: return FVec3{ S, 1.0f, T }.Normalized();
	case 3u: return FVec3{ S, -1.0f, -T }.Normalized();
	case 4u: return FVec3{ S, -T, 1.0f }.Normalized();
	default: return FVec3{ -S, -T, -1.0f }.Normalized();
	}
}

bool Finite(FVec3 V)
{
    return std::abs(V.X) <= 1e7f && std::abs(V.Y) <= 1e7f && std::abs(V.Z) <= 1e7f;
}
bool Color(FVec3 V, float Limit)
{
    return V.X>=0 && V.X<=Limit && V.Y>=0 && V.Y<=Limit && V.Z>=0 && V.Z<=Limit;
}
FShaderFloat4 Row(FVec3 V, float W = 0) { return {V.X, V.Y, V.Z, W}; }

bool CaptureMesh(const FMesh& Mesh, FCapture& Result, FCardPageAllocator& Alloc)
{
    if (Mesh.Positions.empty() || Mesh.Indices.empty() || Mesh.Indices.size()%3
        || Mesh.Positions.size()>UINT32_MAX || Mesh.Indices.size()>UINT32_MAX
        || (!Mesh.Normals.empty() && Mesh.Normals.size()!=Mesh.Positions.size())
        || !std::ranges::all_of(Mesh.Normals, Finite) || !Color(Mesh.BaseColor,1) || !Color(Mesh.Emissive,1)
        || !(Mesh.Opacity>=0 && Mesh.Opacity<=1) || !std::has_single_bit(Mesh.Resolution)
        || Mesh.Resolution<16 || Mesh.Resolution>128) return false;
    FVec3 Lo = Mesh.Positions.front(), Hi = Lo;
    for (const auto P : Mesh.Positions)
    {
        if (!Finite(P)) return false;
        Lo = {(std::min)(Lo.X,P.X), (std::min)(Lo.Y,P.Y), (std::min)(Lo.Z,P.Z)};
        Hi = {(std::max)(Hi.X,P.X), (std::max)(Hi.Y,P.Y), (std::max)(Hi.Z,P.Z)};
    }
    FMeshCardBuildDesc D{Mesh.Positions, Mesh.Normals, Mesh.Indices, Lo, Hi, Mesh.Resolution};
    D.bMultiCardPerDirection = Mesh.Clustered;
    D.bTwoSided = Mesh.TwoSided;
    std::vector<FMeshCardDesc> Descs;
    if (!FMeshCardBuilder::Build(D, Descs) || Descs.empty() || Descs.size()>KSurfaceCacheMaxCards) return false;
    std::stable_sort(Descs.begin(), Descs.end(),
        [](const auto& A, const auto& B) { return A.Direction<B.Direction; });

    FSurfaceCardSet Object;
    const FVec3 Extent = (Hi-Lo)*.5f;
    const FVec3 Center = (Hi+Lo)*.5f;
    Object.WorldBoundsCenter = Row(Center, Extent.Length());
    Object.WorldBoundsExtent = Row(Extent);
    Object.Meta = {Mesh.Id, static_cast<std::uint32_t>(Descs.size()),
                   static_cast<std::uint32_t>(Result.Cards.size()), Mesh.TwoSided ? 3u : 1u};
    FMeshCardGBuffer G;
    const auto Append = [&](const auto& Span)
    {
        const auto Bytes = std::as_bytes(std::span(Span));
        Result.Texels.insert(Result.Texels.end(), Bytes.begin(), Bytes.end());
    };
    for (std::uint32_t I=0; I<Descs.size(); ++I)
    {
        const auto& Card = Descs[I];
        // Normalized depth in [0,1] plus a tolerance of at most one
        // extends the sampling region to three depth half-extents.
        const auto& E = Card.LocalExtent;
        const auto Reach = (Card.LocalCenter-Center).Length() + FVec3{E.X,E.Y,3.f*E.Z}.Length();
        auto& Radius = Object.WorldBoundsExtent[3];
        Radius = (std::max)(Radius,Reach*1.00001f);
        const auto W = Card.ResolutionX, H = Card.ResolutionY;
        std::uint32_t Page{}, X{}, Y{};
        if (!Card.IsValid() || !Alloc.AcquireTile(W/16,H/16,SurfaceCardFloorLog2((std::max)(W,H)),0,
                Mesh.Id,Page,X,Y)) return false;
        const std::uint32_t Direction = static_cast<std::uint32_t>(Card.Direction);
        auto& Packed = Object.Lookup[Direction];
        if (!Packed) Packed = I;
        Packed += 1u<<16;
        Object.Meta[3] |= 1u<<(Direction+8u);
        const auto Dim = Result.Edge/128;
        FSurfaceCard GPU;
        GPU.CenterExtentZ = Row(Card.LocalCenter,Card.LocalExtent.Z);
        GPU.WorldAxisXExtentX = Row(Card.AxisX,Card.LocalExtent.X);
        GPU.WorldAxisYExtentY = Row(Card.AxisY,Card.LocalExtent.Y);
        GPU.WorldAxisZ = Row(Card.AxisZ);
        GPU.WorldOrigin = Row(Card.LocalCenter);
        GPU.AtlasRect = {float(Page%Dim*128+X*16),float(Page/Dim*128+Y*16),float(W),float(H)};
        GPU.Meta = {(std::max)(W,H),Direction,Mesh.Id,3u};
        const FMeshCardGBufferDesc Capture{Mesh.Positions, Mesh.Normals, Mesh.Indices, Card,
            Mesh.BaseColor, Mesh.Emissive, Mesh.Opacity, Mesh.TwoSided};
        if (!FMeshCardBuilder::Rasterize(Capture, G)) return false;
        Append(G.Albedo);
        Append(G.Normal);
        Append(G.Emissive);
        Append(G.Depth16);
        Result.Cards.push_back(GPU);
    }
    Result.Objects.push_back(Object);
    return true;
}
} // namespace

bool Build(std::span<const FMesh> Meshes, std::uint32_t Edge, FCapture& Out, std::string& Error)
{
    Error.clear();
    if (Meshes.empty() || !Edge || Edge%128 || Edge>8192 || Meshes.size()>std::uint64_t(Edge/16)*(Edge/16))
    {
        Error = "SurfaceCache: expected nonempty meshes and an atlas divisible by 128, up to 8192.";
        return false;
    }
    FCardPageAllocator Alloc;
    const auto Pages = (Edge/128)*(Edge/128);
    Alloc.Pages.Initialize(Pages);
    Alloc.Occupancy.resize(Pages);
    FCapture Result;
    Result.Edge = Edge;
    std::unordered_set<std::uint32_t> Ids;
    for (const auto& Mesh : Meshes)
    {
        if (!Ids.insert(Mesh.Id).second || !CaptureMesh(Mesh,Result,Alloc))
        {
            Error = "SurfaceCache: invalid or duplicate mesh or insufficient atlas space for " + std::to_string(Mesh.Id);
            return false;
        }
    }
    Result.PhysicalPages = static_cast<std::uint32_t>(Alloc.ActivePages.size());
    if (!Result.Lookup.Build(Result.Objects))
    {
        Error = "SurfaceCache: invalid object lookup.";
        return false;
    }
    Out = std::move(Result);
    return true;
}

bool Bake(const FSkyDome& Dome, std::uint32_t Edge, FSky& Out)
{
    if (!std::has_single_bit(Edge) || Edge>1024 || !Color(Dome.ZenithColor,65504)
        || !Color(Dome.GroundColor,65504) || !Color(Dome.HorizonColor,65504)
        || !Color(Dome.SunDiskColor,65504) || !Finite(Dome.SunDirection)
        || !(Dome.SunDiskIntensity>=0 && Dome.SunDiskIntensity<=65504)
        || !(Dome.SunDiskSharpness>=1 && std::isfinite(Dome.SunDiskSharpness))
        || (Dome.SunDiskIntensity>0 && !(Dome.SunDirection.LengthSq()>0))) return false;
    FSky Result;
    Result.Edge = Edge;
    std::vector<FVec3> Faces(6u*Edge*Edge);
    Result.Cube.reserve(32u*Edge*Edge);
    double Weights = 0;
    double Coeff[9][3]{};
    // Solid angle Jacobian for uniform texel centres on each of the six planes.
    for (std::uint32_t F=0; F<6; ++F)
    for (std::uint32_t Y=0; Y<Edge; ++Y)
    for (std::uint32_t X=0; X<Edge; ++X)
    {
        const auto U = (float(X)+.5f)/float(Edge);
        const auto V = (float(Y)+.5f)/float(Edge);
        const auto N = SkyCubeFaceDirection(F,U,V);
        const auto L = SkyDomeRadiance(Dome,N);
        if (!Color(L,65504)) return false;
        Faces[(F*Edge+Y)*Edge+X] = L;
        const double A = 2*U-1, B = 2*V-1;
        const double Den = 1+A*A+B*B;
        const double W = 1/(Den*std::sqrt(Den));
        Weights += W;
        float Basis[9];
        Sh9EvaluateBasis(N,Basis);
        for (unsigned K=0; K<9; ++K)
        {
            Coeff[K][0] += W*Basis[K]*L.X;
            Coeff[K][1] += W*Basis[K]*L.Y;
            Coeff[K][2] += W*Basis[K]*L.Z;
        }
    }
    for (unsigned I=0; I<9; ++I)
    for (unsigned C=0; C<3; ++C)
        Result.SH[I][C] = static_cast<float>(Coeff[I][C]*(4*std::numbers::pi/Weights));

    // Bake all mips here. The transfer pass only copies declared subresources
    // and never performs transitions or uses a blocking upload on the driver.
    for (auto N=Edge; N; N/=2)
    {
        for (unsigned I=0; I<6*N*N; ++I)
            for (float V : {Faces[I].X,Faces[I].Y,Faces[I].Z,1.f}) Result.Cube.push_back(EncodeSurfaceCardHalf(V));
        for (unsigned Y=0; Y<6*(N/2); ++Y)
        for (unsigned X=0; X<N/2; ++X)
        {
            const unsigned I = 2*(Y*N+X);
            Faces[Y*(N/2)+X] = (Faces[I]+Faces[I+1]+Faces[I+N]+Faces[I+N+1])*.25f;
        }
    }
    Out = std::move(Result);
    return true;
}
} // namespace Maho::SurfaceCache::Detail
