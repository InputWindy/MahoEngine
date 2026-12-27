// Adapted from Maho2 SurfaceCache (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once
#include <Math/IMath.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho::SurfaceCache::Detail
{
enum class ESurfaceCardDirection : std::uint32_t
{
	PositiveX = 0,
	NegativeX = 1,
	PositiveY = 2,
	NegativeY = 3,
	PositiveZ = 4,
	NegativeZ = 5,
};

inline constexpr std::uint32_t KSurfaceCardDirectionCount = 6;

inline constexpr std::uint32_t KSurfaceCardMinResolution = 16;

inline constexpr std::uint32_t KSurfaceCardMaxResolution = 128;

inline constexpr float KSurfaceCardTexelsPerUnit = 64.0f;

inline constexpr std::uint32_t KSurfaceCacheInvalidIndex = 0xFFFFFFFFu;

inline constexpr std::uint32_t KSurfaceCacheMaxCards = 64;

inline constexpr std::uint32_t KSurfaceCachePhysicalPageSize = 128;

inline constexpr std::uint32_t KSurfaceCacheVirtualPageSize = KSurfaceCachePhysicalPageSize - 1u;

static_assert(KSurfaceCacheVirtualPageSize == 127u,
	"a page is 128 physical texels with 127 usable ones: the 0.5-texel border IS the anti-bleed margin");

inline constexpr float KSurfaceCachePageBorderTexels = 0.5f;

inline constexpr std::uint32_t KSurfaceCacheMinResLevel = 3u;

inline constexpr std::uint32_t KSurfaceCacheMaxResLevel = 11u;

inline constexpr std::uint32_t KSurfaceCacheSubAllocationResLevel = 7u;

inline constexpr std::uint32_t KSurfaceCardMinResLevel = 4u;

inline constexpr std::uint32_t KSurfaceCardMaxResLevel = 7u;

static_assert((1u << KSurfaceCardMinResLevel) == KSurfaceCardMinResolution,
	"the card ladder's coarse end is res level 4");
static_assert((1u << KSurfaceCardMaxResLevel) == KSurfaceCardMaxResolution,
	"a card's finest res level is exactly one physical page");
static_assert((1u << KSurfaceCacheSubAllocationResLevel) == KSurfaceCachePhysicalPageSize,
	"SubAllocationResLevel is log2(PhysicalPageSize): one physical page is res level 7");
static_assert(KSurfaceCacheMinResLevel <= KSurfaceCardMinResLevel
		&& KSurfaceCardMaxResLevel <= KSurfaceCacheMaxResLevel,
	"the card ladder (4..7) lives inside Lumen's own ResLevel range (3..11)");

[[nodiscard]] constexpr std::uint32_t SurfaceCardFloorLog2(std::uint32_t Value) noexcept
{
	std::uint32_t Result = 0u;
	while (Value > 1u)
	{
		Value >>= 1u;
		++Result;
	}
	return Result;
}

struct FSurfaceCardResolution
{
	std::uint32_t ResLevelX = KSurfaceCardMinResLevel;
	std::uint32_t ResLevelY = KSurfaceCardMinResLevel;

	[[nodiscard]] constexpr std::uint32_t GetResolutionX() const noexcept
	{
		return 1u << ResLevelX;
	}

	[[nodiscard]] constexpr std::uint32_t GetResolutionY() const noexcept
	{
		return 1u << ResLevelY;
	}

	[[nodiscard]] constexpr bool IsSquare() const noexcept
	{
		return ResLevelX == ResLevelY;
	}

	[[nodiscard]] constexpr bool operator==(const FSurfaceCardResolution&) const noexcept = default;
};

[[nodiscard]] inline FSurfaceCardResolution ComputeCardAspectBiasedResolution(std::uint32_t ResLevel,
	float ExtentX, float ExtentY) noexcept
{
	FSurfaceCardResolution Resolution;
	const float SafeX = (ExtentX > 0.0f) ? (std::min)(ExtentX, 1.0e6f) : 1.0f;
	const float SafeY = (ExtentY > 0.0f) ? (std::min)(ExtentY, 1.0e6f) : 1.0f;

	const float RawAspect = SafeX / SafeY;
	const float CardAspect = (std::max)(1.0f / 1024.0f, (std::min)(RawAspect, 1024.0f));

	std::int32_t BiasX = 0;
	std::int32_t BiasY = 0;
	if (CardAspect >= 1.0f)
	{

		const std::uint32_t Rounded = static_cast<std::uint32_t>(CardAspect + 0.5f);
		BiasY = static_cast<std::int32_t>(SurfaceCardFloorLog2(Rounded));
	}
	else
	{
		const float Inverse = 1.0f / CardAspect;
		const std::uint32_t Rounded = static_cast<std::uint32_t>(Inverse + 0.5f);
		BiasX = static_cast<std::int32_t>(SurfaceCardFloorLog2(Rounded));
	}

	constexpr std::int32_t KMaxBias = static_cast<std::int32_t>(
		KSurfaceCacheMaxResLevel - KSurfaceCacheMinResLevel);
	BiasX = (std::max)(0, (std::min)(BiasX, KMaxBias));
	BiasY = (std::max)(0, (std::min)(BiasY, KMaxBias));

	const std::int32_t Base = static_cast<std::int32_t>(
		(std::max)(KSurfaceCardMinResLevel, (std::min)(ResLevel, KSurfaceCardMaxResLevel)));
	const std::int32_t MinLevel = static_cast<std::int32_t>(KSurfaceCardMinResLevel);
	const std::int32_t MaxLevel = static_cast<std::int32_t>(KSurfaceCardMaxResLevel);
	Resolution.ResLevelX = static_cast<std::uint32_t>((std::max)(MinLevel,
		(std::min)(Base - BiasX, MaxLevel)));
	Resolution.ResLevelY = static_cast<std::uint32_t>((std::max)(MinLevel,
		(std::min)(Base - BiasY, MaxLevel)));
	return Resolution;
}

[[nodiscard]] constexpr FVec3 GetCardDirectionNormal(ESurfaceCardDirection Direction) noexcept
{
	switch (Direction)
	{
	case ESurfaceCardDirection::PositiveX: return FVec3{ 1.0f, 0.0f, 0.0f };
	case ESurfaceCardDirection::NegativeX: return FVec3{ -1.0f, 0.0f, 0.0f };
	case ESurfaceCardDirection::PositiveY: return FVec3{ 0.0f, 1.0f, 0.0f };
	case ESurfaceCardDirection::NegativeY: return FVec3{ 0.0f, -1.0f, 0.0f };
	case ESurfaceCardDirection::PositiveZ: return FVec3{ 0.0f, 0.0f, 1.0f };
	case ESurfaceCardDirection::NegativeZ: return FVec3{ 0.0f, 0.0f, -1.0f };
	}
	return FVec3{ 0.0f, 0.0f, 1.0f };
}

constexpr void GetCardDirectionBasis(ESurfaceCardDirection Direction, FVec3& OutAxisX,
	FVec3& OutAxisY, FVec3& OutAxisZ) noexcept
{
	switch (Direction)
	{
	case ESurfaceCardDirection::PositiveX:
		OutAxisX = FVec3{ 0.0f, 0.0f, -1.0f };
		OutAxisY = FVec3{ 0.0f, 1.0f, 0.0f };
		OutAxisZ = FVec3{ 1.0f, 0.0f, 0.0f };
		return;
	case ESurfaceCardDirection::NegativeX:
		OutAxisX = FVec3{ 0.0f, 0.0f, 1.0f };
		OutAxisY = FVec3{ 0.0f, 1.0f, 0.0f };
		OutAxisZ = FVec3{ -1.0f, 0.0f, 0.0f };
		return;
	case ESurfaceCardDirection::PositiveY:
		OutAxisX = FVec3{ 1.0f, 0.0f, 0.0f };
		OutAxisY = FVec3{ 0.0f, 0.0f, -1.0f };
		OutAxisZ = FVec3{ 0.0f, 1.0f, 0.0f };
		return;
	case ESurfaceCardDirection::NegativeY:
		OutAxisX = FVec3{ 1.0f, 0.0f, 0.0f };
		OutAxisY = FVec3{ 0.0f, 0.0f, 1.0f };
		OutAxisZ = FVec3{ 0.0f, -1.0f, 0.0f };
		return;
	case ESurfaceCardDirection::PositiveZ:
		OutAxisX = FVec3{ 1.0f, 0.0f, 0.0f };
		OutAxisY = FVec3{ 0.0f, 1.0f, 0.0f };
		OutAxisZ = FVec3{ 0.0f, 0.0f, 1.0f };
		return;
	case ESurfaceCardDirection::NegativeZ:
		OutAxisX = FVec3{ -1.0f, 0.0f, 0.0f };
		OutAxisY = FVec3{ 0.0f, 1.0f, 0.0f };
		OutAxisZ = FVec3{ 0.0f, 0.0f, -1.0f };
		return;
	}
}

struct FMeshCardDesc
{
	FVec3         LocalCenter{ 0.0f, 0.0f, 0.0f };
	FVec3         LocalExtent{ 1.0f, 1.0f, 1.0f };
	FVec3         AxisX{ 1.0f, 0.0f, 0.0f };
	FVec3         AxisY{ 0.0f, 1.0f, 0.0f };
	FVec3         AxisZ{ 0.0f, 0.0f, 1.0f };
	ESurfaceCardDirection Direction = ESurfaceCardDirection::PositiveZ;
	std::uint32_t ResolutionX = KSurfaceCardMinResolution;
	std::uint32_t ResolutionY = KSurfaceCardMinResolution;
	float         ProjectedArea  = 0.0f;
	float         FacingWeight   = 0.0f;
	std::uint32_t TriangleCount  = 0;

	[[nodiscard]] FVec3 GetNormal() const noexcept
	{
		const FVec3 Normal = AxisZ.Normalized();
		return (Normal.LengthSq() > 0.0f) ? Normal : FVec3{ 0.0f, 0.0f, 1.0f };
	}

	[[nodiscard]] bool IsValid() const noexcept
	{
		if (!(LocalExtent.X > 0.0f) || !(LocalExtent.Y > 0.0f) || !(LocalExtent.Z > 0.0f))
		{
			return false;
		}
		if (ResolutionX < KSurfaceCardMinResolution || ResolutionY < KSurfaceCardMinResolution
			|| ResolutionX > KSurfaceCardMaxResolution || ResolutionY > KSurfaceCardMaxResolution)
		{
			return false;
		}
		return ((ResolutionX & (ResolutionX - 1u)) == 0u) && ((ResolutionY & (ResolutionY - 1u)) == 0u);
	}

	[[nodiscard]] bool ProjectLocalPosition(const FVec3& LocalPos, float& OutU, float& OutV,
		float& OutDepth01) const noexcept
	{
		if (!IsValid())
		{
			OutU = 0.0f;
			OutV = 0.0f;
			OutDepth01 = 0.0f;
			return false;
		}
		const FVec3 Offset = LocalPos - LocalCenter;
		const FVec3 NX     = AxisX.Normalized();
		const FVec3 NY     = AxisY.Normalized();
		const FVec3 NZ     = AxisZ.Normalized();
		OutU = Offset.Dot(NX) / LocalExtent.X;
		OutV = Offset.Dot(NY) / LocalExtent.Y;
		const float Along = Offset.Dot(NZ) / LocalExtent.Z;
		OutDepth01 = (std::max)(0.0f, (std::min)(Along * 0.5f + 0.5f, 1.0f));
		return true;
	}
};

static_assert(std::is_trivially_copyable_v<FMeshCardDesc>,
	"a mesh card crosses the DLL boundary as a plain value");

struct FMeshCardBuildDesc
{
	std::span<const FVec3>         Positions;
	std::span<const FVec3>         Normals;
	std::span<const std::uint32_t> Indices;
	FVec3                          LocalBoundsMin{ -1.0f, -1.0f, -1.0f };
	FVec3                          LocalBoundsMax{ 1.0f, 1.0f, 1.0f };
	std::uint32_t                  MaxResolution = KSurfaceCardMaxResolution;

	float                          MinFacingArea = 1.0e-4f;

	bool                           bMultiCardPerDirection = false;

	bool                           bTwoSided     = false;

	std::uint32_t                  MaxCards      = KSurfaceCacheMaxCards;
	const char*                    DebugName     = nullptr;
};

struct FMeshCardGBuffer
{
    std::vector<std::uint8_t> Albedo, Normal, Emissive;
    std::vector<std::uint16_t> Depth16;
};

struct FMeshCardGBufferDesc
{
	std::span<const FVec3>         Positions;
	std::span<const FVec3>         Normals;
	std::span<const std::uint32_t> Indices;
	FMeshCardDesc                  Card;
	FVec3                          BaseColor{ 0.8f, 0.8f, 0.8f };

	FVec3                          Emissive{ 0.0f, 0.0f, 0.0f };

	float                          Opacity = 1.0f;

	bool                           bTwoSided = false;

};

[[nodiscard]] inline float EncodeSurfaceCardSqrtAlbedo(float LinearValue) noexcept
{
	return std::sqrt((std::max)(0.0f, std::isfinite(LinearValue) ? LinearValue : 0.0f));
}

[[nodiscard]] inline std::uint16_t EncodeSurfaceCardHalf(float Value) noexcept
{
	std::uint32_t Bits = 0u;
	std::memcpy(&Bits, &Value, sizeof(Bits));
	const std::uint32_t Sign = (Bits >> 16u) & 0x8000u;
	const std::uint32_t ExponentField = (Bits >> 23u) & 0xFFu;
	std::uint32_t       Mantissa = Bits & 0x7FFFFFu;
	if (ExponentField == 0xFFu)
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u | ((Mantissa != 0u) ? 0x0200u : 0u));
	}
	std::int32_t Exponent = static_cast<std::int32_t>(ExponentField) - 127 + 15;
	if (Exponent >= 31)
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u);
	}
	if (Exponent <= 0)
	{
		if (Exponent < -10)
		{
			return static_cast<std::uint16_t>(Sign);
		}
		Mantissa |= 0x800000u;
		const std::uint32_t Shift  = static_cast<std::uint32_t>(14 - Exponent);
		std::uint32_t       Result = Mantissa >> Shift;
		const std::uint32_t Round  = (Mantissa >> (Shift - 1u)) & 1u;
		Result += Round;
		return static_cast<std::uint16_t>(Sign | Result);
	}
	std::uint32_t Result = Sign | (static_cast<std::uint32_t>(Exponent) << 10u) | (Mantissa >> 13u);
	const std::uint32_t Round = (Mantissa >> 12u) & 1u;
	Result += Round;
	return static_cast<std::uint16_t>(Result);
}

inline constexpr float KSurfaceCardEmptyDepth = 1.0f;

inline constexpr float KSurfaceCardMaxRealDepth = 0.99951171875f;



inline constexpr float KCardMinHalfExtent = 1.0e-3f;

inline constexpr float KCardThicknessFraction = 1.0e-3f;

inline constexpr float KCardTargetVoxelSize = 0.1f;

inline constexpr std::uint32_t KCardMaxVoxels = 64u;

inline constexpr float KCardMinClusterCoverage = 15.0f;

inline constexpr float KCardMinDensityPerCluster = 0.2f / 3.0f;

inline constexpr float KCardNormalThreshold = 0.25f;

inline constexpr std::uint32_t KCardSamplesPerVoxelCell = 2u;

[[nodiscard]] inline std::uint32_t ClampResolutionCeiling(std::uint32_t Requested) noexcept
{
	std::uint32_t Ceiling = KSurfaceCardMaxResolution;
	while (Ceiling > KSurfaceCardMinResolution && Ceiling > Requested)
	{
		Ceiling >>= 1u;
	}
	return (Ceiling < KSurfaceCardMinResolution) ? KSurfaceCardMinResolution : Ceiling;
}

[[nodiscard]] inline std::uint32_t SelectCardResolution(float ProjectedArea,
	std::uint32_t MaxResolution) noexcept
{
	const std::uint32_t Ceiling = ClampResolutionCeiling(MaxResolution);
	const float         Area    = (ProjectedArea > 0.0f) ? ProjectedArea : 0.0f;
	const float         Edge    = std::sqrt(Area) * KSurfaceCardTexelsPerUnit;
	std::uint32_t       Wanted  = KSurfaceCardMinResolution;
	while (Wanted < Ceiling && static_cast<float>(Wanted) < Edge)
	{
		Wanted <<= 1u;
	}
	if (Wanted > Ceiling)
	{
		Wanted = Ceiling;
	}
	return (Wanted < KSurfaceCardMinResolution) ? KSurfaceCardMinResolution : Wanted;
}

[[nodiscard]] inline FSurfaceCardResolution SelectCardResolutions(float ProjectedArea, float HalfU,
	float HalfV, std::uint32_t MaxResolution) noexcept
{
	const std::uint32_t Isotropic = SelectCardResolution(ProjectedArea, MaxResolution);
	const std::uint32_t Level = SurfaceCardFloorLog2(Isotropic);
	FSurfaceCardResolution Resolution = ComputeCardAspectBiasedResolution(Level, HalfU, HalfV);

	const std::uint32_t CeilingLevel = SurfaceCardFloorLog2(ClampResolutionCeiling(MaxResolution));
	Resolution.ResLevelX = (std::min)(Resolution.ResLevelX, CeilingLevel);
	Resolution.ResLevelY = (std::min)(Resolution.ResLevelY, CeilingLevel);
	return Resolution;
}

[[nodiscard]] inline std::uint8_t QuantizeUnorm8(float Value) noexcept
{
	float Scaled = Value * 255.0f + 0.5f;
	if (!(Scaled > 0.0f))
	{
		Scaled = 0.0f;
	}
	else if (Scaled > 255.0f)
	{
		Scaled = 255.0f;
	}
	return static_cast<std::uint8_t>(Scaled);
}

[[nodiscard]] inline FVec3 SafeNormalize(const FVec3& Value, const FVec3& Fallback) noexcept
{
	const FVec3 Unit = Value.Normalized();
	return (Unit.LengthSq() > 0.0f) ? Unit : Fallback;
}

struct FCardProjection
{
	FVec3         Normal{ 0.0f, 0.0f, 1.0f };
	FVec3         AxisX{ 1.0f, 0.0f, 0.0f };
	FVec3         AxisY{ 0.0f, 1.0f, 0.0f };
	float         MinU = 0.0f;
	float         MaxU = 0.0f;
	float         MinV = 0.0f;
	float         MaxV = 0.0f;
	float         MinW = 0.0f;
	float         MaxW = 0.0f;
	float         FacingArea = 0.0f;
	std::uint32_t TriangleCount = 0;
	bool          bAny = false;

	void AddPoint(float U, float V, float W) noexcept
	{
		if (!bAny)
		{
			MinU = MaxU = U;
			MinV = MaxV = V;
			MinW = MaxW = W;
			bAny = true;
			return;
		}
		MinU = (std::min)(MinU, U);
		MaxU = (std::max)(MaxU, U);
		MinV = (std::min)(MinV, V);
		MaxV = (std::max)(MaxV, V);
		MinW = (std::min)(MinW, W);
		MaxW = (std::max)(MaxW, W);
	}
};

struct FCardProjectedTriangle
{
	FVec3         P0{}, P1{}, P2{};
	float         U[3] = { 0.0f, 0.0f, 0.0f };
	float         V[3] = { 0.0f, 0.0f, 0.0f };
	float         W[3] = { 0.0f, 0.0f, 0.0f };
	FVec3         N[3]{};
	float         FacingWeight = 0.0f;
	std::uint32_t SourceTriangle = 0;
};

[[nodiscard]] inline FMeshCardDesc MakeCardDesc(const FCardProjection& Projection, float HalfU, float HalfV,
	float HalfW, float CentreU, float CentreV, float CentreW, ESurfaceCardDirection Direction,
	std::uint32_t MaxResolution) noexcept
{
	FMeshCardDesc Card;
	Card.LocalCenter = Projection.AxisX * CentreU + Projection.AxisY * CentreV
		+ Projection.Normal * CentreW;
	Card.LocalExtent = FVec3{ HalfU, HalfV, HalfW };
	Card.AxisX       = Projection.AxisX;
	Card.AxisY       = Projection.AxisY;
	Card.AxisZ       = Projection.Normal;
	Card.Direction   = Direction;
	Card.ProjectedArea = 4.0f * HalfU * HalfV;
	Card.FacingWeight  = Projection.FacingArea;
	Card.TriangleCount = Projection.TriangleCount;
	const FSurfaceCardResolution Resolution = SelectCardResolutions(Card.ProjectedArea, HalfU, HalfV,
		MaxResolution);
	Card.ResolutionX = Resolution.GetResolutionX();
	Card.ResolutionY = Resolution.GetResolutionY();
	return Card;
}

struct FCardClusteringParams
{
	float         VoxelSize = KCardTargetVoxelSize;
	std::uint32_t SizeU = 1u;
	std::uint32_t SizeV = 1u;
	std::uint32_t SizeW = 1u;
	float         MinU = 0.0f;
	float         MinV = 0.0f;
	float         MinW = 0.0f;
	float         MaxU = 0.0f;
	float         MaxV = 0.0f;
	float         MaxW = 0.0f;
	float         MinClusterCoverage = KCardMinClusterCoverage;
	float         MinOuterClusterCoverage = KCardMinClusterCoverage;
	float         MinDensityPerCluster = KCardMinDensityPerCluster;
};

struct FCardSurfel
{
	std::uint32_t CellU  = 0;
	std::uint32_t CellV  = 0;
	std::uint32_t CellW  = 0;
	std::uint32_t MinRayZ = 0;
	float         Coverage = 0.0f;
	float         WeightedCoverage = 0.0f;
	float         Visibility = 0.0f;
	float         DepthMin = 0.0f;
	float         DepthMax = 0.0f;
};

struct FCardCluster
{
	std::uint32_t MinU = 0;
	std::uint32_t MaxU = 0;
	std::uint32_t MinV = 0;
	std::uint32_t MaxV = 0;
	std::uint32_t NearPlane = 0;
	float         Coverage = 0.0f;
	float         WeightedCoverage = 0.0f;
	float         DepthMin = 0.0f;
	float         DepthMax = 0.0f;

	std::uint32_t ElementCount = 0;
	std::uint32_t Direction = 0;

	FCardClusteringParams Params{};

	std::vector<std::uint32_t> SurfelIndices;
	bool          bValid = false;
};

class FMeshCardBuilder
{
public:

	[[nodiscard]] static bool Build(const FMeshCardBuildDesc& Desc,
		std::vector<FMeshCardDesc>& OutCards)
	{
		OutCards.clear();

		const bool bHasTriangles = !Desc.Positions.empty() && Desc.Indices.size() >= 3u
			&& (Desc.Indices.size() % 3u) == 0u;
		if (bHasTriangles)
		{

			for (const std::uint32_t Index : Desc.Indices)
			{
				if (Index >= Desc.Positions.size())
				{
					return false;
				}
			}
		}

		FVec3 BoundsMin = Desc.LocalBoundsMin;
		FVec3 BoundsMax = Desc.LocalBoundsMax;
		if (!bHasTriangles)
		{

			if (!(BoundsMax.X > BoundsMin.X) || !(BoundsMax.Y > BoundsMin.Y)
				|| !(BoundsMax.Z > BoundsMin.Z))
			{
				if (Desc.Positions.empty())
				{
					return false;
				}
				BoundsMin = Desc.Positions[0];
				BoundsMax = Desc.Positions[0];
				for (const FVec3& Position : Desc.Positions)
				{
					BoundsMin.X = (std::min)(BoundsMin.X, Position.X);
					BoundsMin.Y = (std::min)(BoundsMin.Y, Position.Y);
					BoundsMin.Z = (std::min)(BoundsMin.Z, Position.Z);
					BoundsMax.X = (std::max)(BoundsMax.X, Position.X);
					BoundsMax.Y = (std::max)(BoundsMax.Y, Position.Y);
					BoundsMax.Z = (std::max)(BoundsMax.Z, Position.Z);
				}
				if (!(BoundsMax.X > BoundsMin.X) || !(BoundsMax.Y > BoundsMin.Y)
					|| !(BoundsMax.Z > BoundsMin.Z))
				{
					return false;
				}
			}
		}

		const std::uint32_t MaxResolution = ClampResolutionCeiling(Desc.MaxResolution);
		if (!Desc.bMultiCardPerDirection)
		{
			return BuildOnePerDirection(Desc, bHasTriangles, BoundsMin, BoundsMax, MaxResolution,
				OutCards);
		}
		return BuildClustered(Desc, BoundsMin, BoundsMax, MaxResolution, OutCards);
	}

	[[nodiscard]] static bool Rasterize(const FMeshCardGBufferDesc& Desc, FMeshCardGBuffer& OutGBuffer)
	{
		OutGBuffer = FMeshCardGBuffer{};
		if (!Desc.Card.IsValid() || Desc.Positions.empty() || Desc.Indices.size() < 3u
			|| (Desc.Indices.size() % 3u) != 0u)
		{
			return false;
		}

		const std::uint32_t Width  = Desc.Card.ResolutionX;
		const std::uint32_t Height = Desc.Card.ResolutionY;
		const std::size_t   Pixels = static_cast<std::size_t>(Width) * Height;
		OutGBuffer.Albedo.assign(Pixels * 4u, std::uint8_t{ 0 });
		OutGBuffer.Normal.assign(Pixels * 4u, std::uint8_t{ 0 });
		OutGBuffer.Depth16.assign(Pixels, EncodeSurfaceCardHalf(KSurfaceCardEmptyDepth));
		OutGBuffer.Emissive.assign(Pixels * 4u, std::uint8_t{ 0 });

		const FVec3 Normal = Desc.Card.GetNormal();
		const FVec3 AxisX  = SafeNormalize(Desc.Card.AxisX, FVec3{ 1.0f, 0.0f, 0.0f });
		const FVec3 AxisY  = SafeNormalize(Desc.Card.AxisY, FVec3{ 0.0f, 1.0f, 0.0f });
		const float HalfU  = (std::max)(Desc.Card.LocalExtent.X, KCardMinHalfExtent);
		const float HalfV  = (std::max)(Desc.Card.LocalExtent.Y, KCardMinHalfExtent);
		const float HalfW  = (std::max)(Desc.Card.LocalExtent.Z, KCardMinHalfExtent);

		const std::uint8_t AlbedoBytes[4] = {
			QuantizeUnorm8(EncodeSurfaceCardSqrtAlbedo(Desc.BaseColor.X)),
			QuantizeUnorm8(EncodeSurfaceCardSqrtAlbedo(Desc.BaseColor.Y)),
			QuantizeUnorm8(EncodeSurfaceCardSqrtAlbedo(Desc.BaseColor.Z)),
			QuantizeUnorm8(Desc.Opacity) };
		const std::uint8_t EmissiveBytes[4] = { QuantizeUnorm8(Desc.Emissive.X),
			QuantizeUnorm8(Desc.Emissive.Y), QuantizeUnorm8(Desc.Emissive.Z), 255u };

		const bool bSmoothNormals = !Desc.Normals.empty() && Desc.Normals.size() == Desc.Positions.size();

		const std::size_t TriangleCount = Desc.Indices.size() / 3u;
		for (std::size_t Triangle = 0; Triangle < TriangleCount; ++Triangle)
		{
			const std::uint32_t I0 = Desc.Indices[Triangle * 3u + 0u];
			const std::uint32_t I1 = Desc.Indices[Triangle * 3u + 1u];
			const std::uint32_t I2 = Desc.Indices[Triangle * 3u + 2u];
			if (I0 >= Desc.Positions.size() || I1 >= Desc.Positions.size()
				|| I2 >= Desc.Positions.size())
			{
				continue;
			}
			const FVec3& P0 = Desc.Positions[I0];
			const FVec3& P1 = Desc.Positions[I1];
			const FVec3& P2 = Desc.Positions[I2];
			const FVec3  Cross = (P1 - P0).Cross(P2 - P0);
			const float  TwiceArea = Cross.Length();
			if (!(TwiceArea > 1.0e-12f))
			{
				continue;
			}
			FVec3 TriangleNormal = Cross / TwiceArea;
			if (bSmoothNormals)
			{
				TriangleNormal = SafeNormalize(Desc.Normals[I0] + Desc.Normals[I1] + Desc.Normals[I2],
					TriangleNormal);
			}
			const float Facing = TriangleNormal.Dot(Normal);
			if (!Desc.bTwoSided && !(Facing > 1.0e-4f))
			{
				continue;
			}
			if (Desc.bTwoSided && !(std::fabs(Facing) > 1.0e-4f))
			{
				continue;
			}

			float PixelX[3] = { 0.0f, 0.0f, 0.0f };
			float PixelY[3] = { 0.0f, 0.0f, 0.0f };
			float Depth01[3] = { 0.0f, 0.0f, 0.0f };
			FVec3 VertexNormal[3] = { TriangleNormal, TriangleNormal, TriangleNormal };
			const FVec3* Vertices[3] = { &P0, &P1, &P2 };
			const std::uint32_t VertexIndex[3] = { I0, I1, I2 };
			for (std::uint32_t Corner = 0; Corner < 3u; ++Corner)
			{
				const FVec3 Offset = *Vertices[Corner] - Desc.Card.LocalCenter;
				const float U      = Offset.Dot(AxisX) / HalfU;
				const float V      = Offset.Dot(AxisY) / HalfV;
				const float W      = Offset.Dot(Normal) / HalfW;
				PixelX[Corner]  = (U * 0.5f + 0.5f) * static_cast<float>(Width);
				PixelY[Corner]  = (V * 0.5f + 0.5f) * static_cast<float>(Height);
				Depth01[Corner] = (std::max)(0.0f, (std::min)(W * 0.5f + 0.5f, 1.0f));
				if (bSmoothNormals)
				{
					VertexNormal[Corner] = SafeNormalize(Desc.Normals[VertexIndex[Corner]],
						TriangleNormal);
				}
			}
			const float Area = (PixelX[1] - PixelX[0]) * (PixelY[2] - PixelY[0])
				- (PixelX[2] - PixelX[0]) * (PixelY[1] - PixelY[0]);
			if (std::fabs(Area) < 1.0e-8f)
			{
				continue;
			}
			const float InvArea = 1.0f / Area;

			const float MinPixelX = (std::min)({ PixelX[0], PixelX[1], PixelX[2] });
			const float MaxPixelX = (std::max)({ PixelX[0], PixelX[1], PixelX[2] });
			const float MinPixelY = (std::min)({ PixelY[0], PixelY[1], PixelY[2] });
			const float MaxPixelY = (std::max)({ PixelY[0], PixelY[1], PixelY[2] });

			const std::int32_t StartX = (std::max)(0, static_cast<std::int32_t>(
				std::clamp(std::floor(MinPixelX - 0.5f), -1.0f, float(Width))));
			const std::int32_t EndX = (std::min)(static_cast<std::int32_t>(Width) - 1,
				static_cast<std::int32_t>(std::clamp(std::floor(MaxPixelX + 0.5f), -1.0f, float(Width))));
			const std::int32_t StartY = (std::max)(0, static_cast<std::int32_t>(
				std::clamp(std::floor(MinPixelY - 0.5f), -1.0f, float(Height))));
			const std::int32_t EndY = (std::min)(static_cast<std::int32_t>(Height) - 1,
				static_cast<std::int32_t>(std::clamp(std::floor(MaxPixelY + 0.5f), -1.0f, float(Height))));

			for (std::int32_t PixelYIndex = StartY; PixelYIndex <= EndY; ++PixelYIndex)
			{
				for (std::int32_t PixelXIndex = StartX; PixelXIndex <= EndX; ++PixelXIndex)
				{
					const float SampleX = static_cast<float>(PixelXIndex) + 0.5f;
					const float SampleY = static_cast<float>(PixelYIndex) + 0.5f;
					const float Weight0 = ((PixelX[1] - SampleX) * (PixelY[2] - SampleY)
											  - (PixelX[2] - SampleX) * (PixelY[1] - SampleY))
						* InvArea;
					const float Weight1 = ((PixelX[2] - SampleX) * (PixelY[0] - SampleY)
											  - (PixelX[0] - SampleX) * (PixelY[2] - SampleY))
						* InvArea;
					const float Weight2 = 1.0f - Weight0 - Weight1;

					if (Weight0 < -1.0e-3f || Weight1 < -1.0e-3f || Weight2 < -1.0e-3f)
					{
						continue;
					}
					const float Depth = Weight0 * Depth01[0] + Weight1 * Depth01[1] + Weight2 * Depth01[2];
					// Positive half depth orders exactly like its integer bit pattern.
					const auto PackedDepth = EncodeSurfaceCardHalf(std::clamp(Depth,0.f,KSurfaceCardMaxRealDepth));
					const std::size_t  Texel =
						static_cast<std::size_t>(PixelYIndex) * Width + static_cast<std::size_t>(PixelXIndex);

					const bool bCovered = OutGBuffer.Normal[Texel * 4u + 3u] != 0u;
					if (bCovered && PackedDepth <= OutGBuffer.Depth16[Texel])
					{
						continue;
					}

					FVec3 Worldless = SafeNormalize(
						VertexNormal[0] * Weight0 + VertexNormal[1] * Weight1 + VertexNormal[2] * Weight2,
						TriangleNormal);
					if (Desc.bTwoSided && Worldless.Dot(Normal)<0) Worldless = -Worldless;
					OutGBuffer.Depth16[Texel] = PackedDepth;
					std::memcpy(OutGBuffer.Albedo.data()+Texel*4u,AlbedoBytes,4);
					std::memcpy(OutGBuffer.Emissive.data()+Texel*4u,EmissiveBytes,4);
					auto* N = OutGBuffer.Normal.data()+Texel*4u;
					N[0] = QuantizeUnorm8(Worldless.X * .5f + .5f);
					N[1] = QuantizeUnorm8(Worldless.Y * .5f + .5f);
					N[2] = QuantizeUnorm8(Worldless.Z * .5f + .5f);
					N[3] = 255u;
				}
			}
		}
		return true;
	}

private:

	[[nodiscard]] static bool BuildOnePerDirection(const FMeshCardBuildDesc& Desc, bool bHasTriangles,
		const FVec3& BoundsMin, const FVec3& BoundsMax, std::uint32_t MaxResolution,
		std::vector<FMeshCardDesc>& OutCards)
	{
		const float MinFacingArea = (Desc.MinFacingArea > 0.0f) ? Desc.MinFacingArea : 0.0f;

		for (std::uint32_t Facing = 0; Facing < KSurfaceCardDirectionCount; ++Facing)
		{
			const ESurfaceCardDirection Direction = static_cast<ESurfaceCardDirection>(Facing);
			FCardProjection             Projection;
			GetCardDirectionBasis(Direction, Projection.AxisX, Projection.AxisY, Projection.Normal);
			const FVec3& Normal = Projection.Normal;

			if (bHasTriangles)
			{
				const std::size_t TriangleCount = Desc.Indices.size() / 3u;
				for (std::size_t Triangle = 0; Triangle < TriangleCount; ++Triangle)
				{
					const FVec3& P0 = Desc.Positions[Desc.Indices[Triangle * 3u + 0u]];
					const FVec3& P1 = Desc.Positions[Desc.Indices[Triangle * 3u + 1u]];
					const FVec3& P2 = Desc.Positions[Desc.Indices[Triangle * 3u + 2u]];
					const FVec3  Edge1 = P1 - P0;
					const FVec3  Edge2 = P2 - P0;
					const FVec3  Cross = Edge1.Cross(Edge2);
					const float  TwiceArea = Cross.Length();
					if (!(TwiceArea > 1.0e-12f))
					{
						continue;
					}
					FVec3 TriangleNormal = Cross / TwiceArea;
					if (!Desc.Normals.empty() && Desc.Normals.size() == Desc.Positions.size())
					{

						const FVec3 Averaged = SafeNormalize(
							Desc.Normals[Desc.Indices[Triangle * 3u + 0u]]
								+ Desc.Normals[Desc.Indices[Triangle * 3u + 1u]]
								+ Desc.Normals[Desc.Indices[Triangle * 3u + 2u]],
							TriangleNormal);
						TriangleNormal = Averaged;
					}
					float FacingWeight = TriangleNormal.Dot(Normal);
					if (!Desc.bTwoSided && !(FacingWeight > 1.0e-4f))
					{
						continue;
					}
					if (Desc.bTwoSided)
					{
						FacingWeight = std::fabs(FacingWeight);
						if (!(FacingWeight > 1.0e-4f))
						{
							continue;
						}
					}
					Projection.FacingArea += FacingWeight * TwiceArea * 0.5f;
					++Projection.TriangleCount;
					const FVec3* Vertices[3] = { &P0, &P1, &P2 };
					for (const FVec3* Vertex : Vertices)
					{
						Projection.AddPoint(Vertex->Dot(Projection.AxisX), Vertex->Dot(Projection.AxisY),
							Vertex->Dot(Normal));
					}
				}
				if (!Projection.bAny || !(Projection.FacingArea > MinFacingArea))
				{
					continue;
				}
			}
			else
			{

				Projection.FacingArea = (BoundsMax.X - BoundsMin.X) * 2.0f
					+ (BoundsMax.Y - BoundsMin.Y) * 2.0f + (BoundsMax.Z - BoundsMin.Z) * 2.0f;
				for (std::uint32_t Corner = 0; Corner < 8u; ++Corner)
				{
					const FVec3 Position{
						((Corner & 1u) != 0u) ? BoundsMax.X : BoundsMin.X,
						((Corner & 2u) != 0u) ? BoundsMax.Y : BoundsMin.Y,
						((Corner & 4u) != 0u) ? BoundsMax.Z : BoundsMin.Z };
					Projection.AddPoint(Position.Dot(Projection.AxisX),
						Position.Dot(Projection.AxisY), Position.Dot(Normal));
				}
				if (!Projection.bAny)
				{
					continue;
				}
			}

			const float HalfU = (std::max)((Projection.MaxU - Projection.MinU) * 0.5f, KCardMinHalfExtent);
			const float HalfV = (std::max)((Projection.MaxV - Projection.MinV) * 0.5f, KCardMinHalfExtent);
			const float ThicknessFloor =
				(std::max)(1.0e-5f, KCardThicknessFraction * (std::max)(HalfU, HalfV));
			const float HalfW = (std::max)((Projection.MaxW - Projection.MinW) * 0.5f, ThicknessFloor);
			const float CentreU = (Projection.MinU + Projection.MaxU) * 0.5f;
			const float CentreV = (Projection.MinV + Projection.MaxV) * 0.5f;
			const float CentreW = (Projection.MinW + Projection.MaxW) * 0.5f;

			OutCards.push_back(MakeCardDesc(Projection, HalfU, HalfV, HalfW, CentreU, CentreV, CentreW,
				Direction, MaxResolution));
		}
		return !OutCards.empty();
	}

	[[nodiscard]] static bool BuildClustered(const FMeshCardBuildDesc& Desc, const FVec3& BoundsMin,
		const FVec3& BoundsMax, std::uint32_t MaxResolution, std::vector<FMeshCardDesc>& OutCards)
	{
		const std::uint32_t MaxCards = (Desc.MaxCards == 0u) ? KSurfaceCacheMaxCards
			: (std::min)(Desc.MaxCards, KSurfaceCacheMaxCards);
		const float MinFacingArea = (Desc.MinFacingArea > 0.0f) ? Desc.MinFacingArea : 0.0f;
		const std::size_t TriangleCount = Desc.Indices.size() / 3u;
		const bool bHasNormals = !Desc.Normals.empty() && Desc.Normals.size() == Desc.Positions.size();

		std::vector<FCardCluster> Clusters;
		Clusters.reserve(KSurfaceCardDirectionCount * 4u);

		for (std::uint32_t Facing = 0; Facing < KSurfaceCardDirectionCount; ++Facing)
		{
			const ESurfaceCardDirection Direction = static_cast<ESurfaceCardDirection>(Facing);
			FVec3 AxisX{ 1.0f, 0.0f, 0.0f };
			FVec3 AxisY{ 0.0f, 1.0f, 0.0f };
			FVec3 Normal{ 0.0f, 0.0f, 1.0f };
			GetCardDirectionBasis(Direction, AxisX, AxisY, Normal);

			std::vector<FCardProjectedTriangle> Triangles;
			Triangles.reserve(TriangleCount);
			float MinW = 0.0f;
			float MaxW = 0.0f;
			float FacingArea = 0.0f;
			bool  bAnyW = false;
			for (std::size_t Triangle = 0; Triangle < TriangleCount; ++Triangle)
			{
				const std::uint32_t I0 = Desc.Indices[Triangle * 3u + 0u];
				const std::uint32_t I1 = Desc.Indices[Triangle * 3u + 1u];
				const std::uint32_t I2 = Desc.Indices[Triangle * 3u + 2u];
				if (I0 >= Desc.Positions.size() || I1 >= Desc.Positions.size()
					|| I2 >= Desc.Positions.size())
				{
					continue;
				}
				const FVec3& P0 = Desc.Positions[I0];
				const FVec3& P1 = Desc.Positions[I1];
				const FVec3& P2 = Desc.Positions[I2];
				const FVec3  Cross = (P1 - P0).Cross(P2 - P0);
				const float  TwiceArea = Cross.Length();
				if (!(TwiceArea > 1.0e-12f))
				{
					continue;
				}
				FVec3 TriangleNormal = Cross / TwiceArea;
				if (bHasNormals)
				{
					TriangleNormal = SafeNormalize(Desc.Normals[I0] + Desc.Normals[I1] + Desc.Normals[I2],
						TriangleNormal);
				}
				float FacingDot = TriangleNormal.Dot(Normal);
				if (!Desc.bTwoSided && !(FacingDot > 1.0e-4f))
				{
					continue;
				}
				if (Desc.bTwoSided)
				{
					FacingDot = std::fabs(FacingDot);
					if (!(FacingDot > 1.0e-4f))
					{
						continue;
					}
				}
				FacingArea += FacingDot * TwiceArea * 0.5f;

				FCardProjectedTriangle Projected;
				Projected.P0 = P0;
				Projected.P1 = P1;
				Projected.P2 = P2;
				Projected.FacingWeight = FacingDot;
				Projected.SourceTriangle = static_cast<std::uint32_t>(Triangle);
				const FVec3* Vertices[3] = { &P0, &P1, &P2 };
				const std::uint32_t Indices[3] = { I0, I1, I2 };
				for (std::uint32_t Corner = 0; Corner < 3u; ++Corner)
				{
					Projected.U[Corner] = Vertices[Corner]->Dot(AxisX);
					Projected.V[Corner] = Vertices[Corner]->Dot(AxisY);
					Projected.W[Corner] = Vertices[Corner]->Dot(Normal);
					Projected.N[Corner] = bHasNormals
						? SafeNormalize(Desc.Normals[Indices[Corner]], TriangleNormal)
						: TriangleNormal;
					if (!bAnyW)
					{
						MinW = MaxW = Projected.W[Corner];
						bAnyW = true;
					}
					else
					{
						MinW = (std::min)(MinW, Projected.W[Corner]);
						MaxW = (std::max)(MaxW, Projected.W[Corner]);
					}
				}
				Triangles.push_back(Projected);
			}
			if (Triangles.empty() || !(FacingArea > MinFacingArea) || !bAnyW)
			{
				continue;
			}

			FCardClusteringParams Clustering;
			BuildClusteringParams(BoundsMin, BoundsMax, AxisX, AxisY, Normal, MinW, MaxW, Clustering);

			std::vector<FCardSurfel> Surfels;
			VoxelizeDirection(Triangles, Clustering, Surfels);
			if (Surfels.empty())
			{
				continue;
			}

			std::vector<std::uint8_t> Assigned(Surfels.size(), std::uint8_t{ 0 });
			FCardCluster Outer;
			BuildCluster(Facing, 0u, Surfels, Assigned, Clustering, Outer);
			if (Outer.bValid)
			{
				CommitCluster(std::move(Outer), Assigned, Clusters);
			}
			while (Clusters.size() < MaxCards)
			{
				FCardCluster Best;
				for (std::uint32_t NearPlane = 1u; NearPlane < Clustering.SizeW; ++NearPlane)
				{
					FCardCluster Candidate;
					BuildCluster(Facing, NearPlane, Surfels, Assigned, Clustering, Candidate);
					if (Candidate.bValid
						&& (!Best.bValid || Candidate.WeightedCoverage > Best.WeightedCoverage))
					{
						Best = std::move(Candidate);
					}
				}
				if (!Best.bValid)
				{
					break;
				}
				CommitCluster(std::move(Best), Assigned, Clusters);
			}
		}

		if (Clusters.empty())
		{
			return false;
		}

		if (Clusters.size() > MaxCards)
		{
			std::stable_sort(Clusters.begin(), Clusters.end(),
				[](const FCardCluster& Lhs, const FCardCluster& Rhs)
				{
					if (Lhs.WeightedCoverage != Rhs.WeightedCoverage)
					{
						return Lhs.WeightedCoverage > Rhs.WeightedCoverage;
					}
					if (Lhs.Direction != Rhs.Direction)
					{
						return Lhs.Direction < Rhs.Direction;
					}
					return Lhs.NearPlane < Rhs.NearPlane;
				});
			Clusters.resize(MaxCards);
		}

		std::stable_sort(Clusters.begin(), Clusters.end(),
			[](const FCardCluster& Lhs, const FCardCluster& Rhs)
			{
				if (Lhs.Direction != Rhs.Direction)
				{
					return Lhs.Direction < Rhs.Direction;
				}
				if (Lhs.NearPlane != Rhs.NearPlane)
				{
					return Lhs.NearPlane < Rhs.NearPlane;
				}
				return Lhs.WeightedCoverage > Rhs.WeightedCoverage;
			});

		for (const FCardCluster& Cluster : Clusters)
		{
			const ESurfaceCardDirection Direction = static_cast<ESurfaceCardDirection>(Cluster.Direction);
			FCardProjection Projection;
			GetCardDirectionBasis(Direction, Projection.AxisX, Projection.AxisY, Projection.Normal);

			const FCardClusteringParams& Params = Cluster.Params;
			const float U0 = Params.MinU + static_cast<float>(Cluster.MinU) * Params.VoxelSize;
			const float U1 = Params.MinU + static_cast<float>(Cluster.MaxU + 1u) * Params.VoxelSize;
			const float V0 = Params.MinV + static_cast<float>(Cluster.MinV) * Params.VoxelSize;
			const float V1 = Params.MinV + static_cast<float>(Cluster.MaxV + 1u) * Params.VoxelSize;

			const float HalfU = (std::max)((U1 - U0) * 0.5f, KCardMinHalfExtent);
			const float HalfV = (std::max)((V1 - V0) * 0.5f, KCardMinHalfExtent);
			const float ThicknessFloor =
				(std::max)(1.0e-5f, KCardThicknessFraction * (std::max)(HalfU, HalfV));
			const float HalfW = (std::max)((Cluster.DepthMax - Cluster.DepthMin) * 0.5f, ThicknessFloor);
			const float CentreU = (U0 + U1) * 0.5f;
			const float CentreV = (V0 + V1) * 0.5f;
			const float CentreW = (Cluster.DepthMin + Cluster.DepthMax) * 0.5f;

			Projection.FacingArea  = Cluster.WeightedCoverage;
			Projection.TriangleCount = Cluster.ElementCount;
			OutCards.push_back(MakeCardDesc(Projection, HalfU, HalfV, HalfW, CentreU, CentreV, CentreW,
				Direction, MaxResolution));
		}
		return !OutCards.empty();
	}

	struct FCardCellHit
	{
		std::uint32_t CellW = 0;
		std::uint32_t Samples = 0;
		float         FacingSum = 0.0f;
		float         DepthMin = 0.0f;
		float         DepthMax = 0.0f;
		std::uint32_t SourceTriangle = 0;
	};

	static void BuildClusteringParams(const FVec3& BoundsMin, const FVec3& BoundsMax, const FVec3& AxisX,
		const FVec3& AxisY, const FVec3& AxisZ, float MinW, float MaxW, FCardClusteringParams& Out)
	{
		const FVec3 Extent = BoundsMax - BoundsMin;
		const float MaxExtent = (std::max)({ Extent.X, Extent.Y, Extent.Z });
		const float MaxSizeInVoxels = (std::max)(1.0f, (std::min)(
			MaxExtent / KCardTargetVoxelSize + 0.5f, static_cast<float>(KCardMaxVoxels)));
		const float VoxelSize = (std::max)(KCardTargetVoxelSize, MaxExtent / MaxSizeInVoxels);

		Out = FCardClusteringParams{};
		Out.VoxelSize = VoxelSize;

		const float MinUProj = (std::min)(BoundsMin.Dot(AxisX), BoundsMax.Dot(AxisX));
		const float MaxUProj = (std::max)(BoundsMin.Dot(AxisX), BoundsMax.Dot(AxisX));
		const float MinVProj = (std::min)(BoundsMin.Dot(AxisY), BoundsMax.Dot(AxisY));
		const float MaxVProj = (std::max)(BoundsMin.Dot(AxisY), BoundsMax.Dot(AxisY));

		const float ProjectedU = MaxUProj - MinUProj;
		const float ProjectedV = MaxVProj - MinVProj;
		const float ProjectedW = (std::max)(MaxW - MinW, KCardTargetVoxelSize);

		Out.SizeU = (std::uint32_t)(std::max)(1.0f, (std::min)(
			std::floor(ProjectedU / VoxelSize + 0.5f), static_cast<float>(KCardMaxVoxels)));
		Out.SizeV = (std::uint32_t)(std::max)(1.0f, (std::min)(
			std::floor(ProjectedV / VoxelSize + 0.5f), static_cast<float>(KCardMaxVoxels)));
		Out.SizeW = (std::uint32_t)(std::max)(1.0f, (std::min)(
			std::floor(ProjectedW / VoxelSize + 0.5f), static_cast<float>(KCardMaxVoxels)));

		const float CentreU = (MinUProj + MaxUProj) * 0.5f;
		const float CentreV = (MinVProj + MaxVProj) * 0.5f;
		const float CentreW = (MinW + MaxW) * 0.5f;
		Out.MinU = CentreU - static_cast<float>(Out.SizeU) * VoxelSize * 0.5f;
		Out.MinV = CentreV - static_cast<float>(Out.SizeV) * VoxelSize * 0.5f;
		Out.MinW = CentreW - static_cast<float>(Out.SizeW) * VoxelSize * 0.5f;
		Out.MaxU = Out.MinU + static_cast<float>(Out.SizeU) * VoxelSize;
		Out.MaxV = Out.MinV + static_cast<float>(Out.SizeV) * VoxelSize;
		Out.MaxW = Out.MinW + static_cast<float>(Out.SizeW) * VoxelSize;

		const float SizeUf = static_cast<float>(Out.SizeU);
		const float SizeVf = static_cast<float>(Out.SizeV);
		const float SizeWf = static_cast<float>(Out.SizeW);
		const float AverageFaceArea = 2.0f
			* (SizeUf * SizeVf + SizeUf * SizeWf + SizeVf * SizeWf) / 6.0f;
		Out.MinClusterCoverage = KCardMinClusterCoverage;
		Out.MinOuterClusterCoverage = (std::min)(KCardMinClusterCoverage, 0.5f * AverageFaceArea);
		Out.MinDensityPerCluster = KCardMinDensityPerCluster;

		(void)AxisZ;
	}

	static void VoxelizeDirection(const std::vector<FCardProjectedTriangle>& Triangles,
		const FCardClusteringParams& Clustering, std::vector<FCardSurfel>& OutSurfels)
	{
		OutSurfels.clear();
		const std::uint32_t SizeU = Clustering.SizeU;
		const std::uint32_t SizeV = Clustering.SizeV;
		const std::uint32_t SizeW = Clustering.SizeW;
		if (SizeU == 0u || SizeV == 0u || SizeW == 0u)
		{
			return;
		}
		const float VoxelSize = Clustering.VoxelSize;
		const float InvVoxel  = (VoxelSize > 0.0f) ? (1.0f / VoxelSize) : 0.0f;
		const std::uint32_t SamplesPerSide = (KCardSamplesPerVoxelCell == 0u)
			? 1u
			: KCardSamplesPerVoxelCell;
		const float TotalSamples = static_cast<float>(SamplesPerSide * SamplesPerSide);

		std::vector<std::vector<FCardCellHit>> Cells(static_cast<std::size_t>(SizeU) * SizeV);
		for (const FCardProjectedTriangle& Triangle : Triangles)
		{
			const float MinU = (std::min)({ Triangle.U[0], Triangle.U[1], Triangle.U[2] });
			const float MaxU = (std::max)({ Triangle.U[0], Triangle.U[1], Triangle.U[2] });
			const float MinV = (std::min)({ Triangle.V[0], Triangle.V[1], Triangle.V[2] });
			const float MaxV = (std::max)({ Triangle.V[0], Triangle.V[1], Triangle.V[2] });

			const std::int32_t StartU = (std::max)(0, static_cast<std::int32_t>(
				std::floor((MinU - Clustering.MinU) * InvVoxel)));
			const std::int32_t EndU = (std::min)(static_cast<std::int32_t>(SizeU) - 1,
				static_cast<std::int32_t>(std::floor((MaxU - Clustering.MinU) * InvVoxel)));
			const std::int32_t StartV = (std::max)(0, static_cast<std::int32_t>(
				std::floor((MinV - Clustering.MinV) * InvVoxel)));
			const std::int32_t EndV = (std::min)(static_cast<std::int32_t>(SizeV) - 1,
				static_cast<std::int32_t>(std::floor((MaxV - Clustering.MinV) * InvVoxel)));
			if (StartU > EndU || StartV > EndV)
			{
				continue;
			}

			const float EdgeArea = (Triangle.U[1] - Triangle.U[0]) * (Triangle.V[2] - Triangle.V[0])
				- (Triangle.U[2] - Triangle.U[0]) * (Triangle.V[1] - Triangle.V[0]);
			if (std::fabs(EdgeArea) < 1.0e-12f)
			{
				continue;
			}
			const float InvEdgeArea = 1.0f / EdgeArea;

			for (std::int32_t CellV = StartV; CellV <= EndV; ++CellV)
			{
				for (std::int32_t CellU = StartU; CellU <= EndU; ++CellU)
				{
					const std::size_t CellIndex = static_cast<std::size_t>(CellV) * SizeU
						+ static_cast<std::size_t>(CellU);
					for (std::uint32_t SampleV = 0; SampleV < SamplesPerSide; ++SampleV)
					{
						for (std::uint32_t SampleU = 0; SampleU < SamplesPerSide; ++SampleU)
						{

							const float LocalU = (static_cast<float>(SampleU) + 0.5f)
								/ static_cast<float>(SamplesPerSide);
							const float LocalV = (static_cast<float>(SampleV) + 0.5f)
								/ static_cast<float>(SamplesPerSide);
							const float SampleUWorld = Clustering.MinU
								+ (static_cast<float>(CellU) + LocalU) * VoxelSize;
							const float SampleVWorld = Clustering.MinV
								+ (static_cast<float>(CellV) + LocalV) * VoxelSize;

							const float Weight1 = ((SampleUWorld - Triangle.U[0])
													  * (Triangle.V[2] - Triangle.V[0])
												  - (Triangle.U[2] - Triangle.U[0])
													  * (SampleVWorld - Triangle.V[0]))
								* InvEdgeArea;
							const float Weight2 = ((Triangle.U[1] - Triangle.U[0])
													  * (SampleVWorld - Triangle.V[0])
												  - (SampleUWorld - Triangle.U[0])
													  * (Triangle.V[1] - Triangle.V[0]))
								* InvEdgeArea;
							const float Weight0 = 1.0f - Weight1 - Weight2;
							if (Weight0 < -1.0e-4f || Weight1 < -1.0e-4f || Weight2 < -1.0e-4f)
							{
								continue;
							}
							const float SampleW = Weight0 * Triangle.W[0] + Weight1 * Triangle.W[1]
								+ Weight2 * Triangle.W[2];

							const float FloatBucket = (Clustering.MaxW - SampleW) * InvVoxel;
							const std::int32_t Bucket = (std::int32_t)(std::max)(0.0f, (std::min)(
								std::floor(FloatBucket), static_cast<float>(SizeW) - 1.0f));

							std::vector<FCardCellHit>& Hits = Cells[CellIndex];
							FCardCellHit* Target = nullptr;
							for (FCardCellHit& Hit : Hits)
							{
								if (Hit.CellW == static_cast<std::uint32_t>(Bucket))
								{
									Target = &Hit;
									break;
								}
							}
							if (Target == nullptr)
							{
								Hits.push_back(FCardCellHit{});
								Target = &Hits.back();
								Target->CellW = static_cast<std::uint32_t>(Bucket);
								Target->DepthMin = SampleW;
								Target->DepthMax = SampleW;
								Target->SourceTriangle = Triangle.SourceTriangle;
							}
							++Target->Samples;
							Target->FacingSum += (std::max)(0.0f, (std::min)(Triangle.FacingWeight, 1.0f));
							Target->DepthMin = (std::min)(Target->DepthMin, SampleW);
							Target->DepthMax = (std::max)(Target->DepthMax, SampleW);
						}
					}
				}
			}
		}

		for (std::uint32_t CellV = 0; CellV < SizeV; ++CellV)
		{
			for (std::uint32_t CellU = 0; CellU < SizeU; ++CellU)
			{
				std::vector<FCardCellHit>& Hits =
					Cells[static_cast<std::size_t>(CellV) * SizeU + CellU];
				if (Hits.empty())
				{
					continue;
				}
				std::stable_sort(Hits.begin(), Hits.end(),
					[](const FCardCellHit& Lhs, const FCardCellHit& Rhs)
					{
						return Lhs.CellW < Rhs.CellW;
					});
				const std::uint32_t FrontZ = Hits.front().CellW;
				for (const FCardCellHit& Hit : Hits)
				{
					FCardSurfel Surfel;
					Surfel.CellU = CellU;
					Surfel.CellV = CellV;
					Surfel.CellW = Hit.CellW;
					Surfel.MinRayZ = FrontZ;
					Surfel.Coverage = static_cast<float>(Hit.Samples) / TotalSamples;
					const float MeanFacing = (Hit.Samples != 0u)
						? (Hit.FacingSum / static_cast<float>(Hit.Samples))
						: 0.0f;
					Surfel.Visibility = (std::max)(0.0f, (std::min)(MeanFacing, 1.0f));

					Surfel.WeightedCoverage = Surfel.Coverage * (Surfel.Visibility + 1.0f);
					Surfel.DepthMin = Hit.DepthMin;
					Surfel.DepthMax = Hit.DepthMax;
					OutSurfels.push_back(Surfel);
				}
			}
		}
	}

	static void BuildCluster(std::uint32_t Direction, std::uint32_t NearPlane,
		const std::vector<FCardSurfel>& Surfels, const std::vector<std::uint8_t>& Assigned,
		const FCardClusteringParams& Clustering, FCardCluster& Out)
	{
		Out = FCardCluster{};
		Out.Direction = Direction;
		Out.NearPlane = NearPlane;
		Out.Params    = Clustering;
		bool bAny = false;
		for (std::uint32_t Index = 0; Index < static_cast<std::uint32_t>(Surfels.size()); ++Index)
		{
			if (Assigned[Index] != 0u)
			{
				continue;
			}
			const FCardSurfel& Surfel = Surfels[Index];
			if (!(Surfel.CellW >= NearPlane && Surfel.MinRayZ <= NearPlane))
			{
				continue;
			}
			if (!bAny)
			{
				Out.MinU = Out.MaxU = Surfel.CellU;
				Out.MinV = Out.MaxV = Surfel.CellV;
				Out.DepthMin = Surfel.DepthMin;
				Out.DepthMax = Surfel.DepthMax;
				bAny = true;
			}
			Out.MinU = (std::min)(Out.MinU, Surfel.CellU);
			Out.MaxU = (std::max)(Out.MaxU, Surfel.CellU);
			Out.MinV = (std::min)(Out.MinV, Surfel.CellV);
			Out.MaxV = (std::max)(Out.MaxV, Surfel.CellV);
			Out.DepthMin = (std::min)(Out.DepthMin, Surfel.DepthMin);
			Out.DepthMax = (std::max)(Out.DepthMax, Surfel.DepthMax);
			Out.Coverage += Surfel.Coverage;
			Out.WeightedCoverage += Surfel.WeightedCoverage;
			++Out.ElementCount;
			Out.SurfelIndices.push_back(Index);
		}
		if (!bAny)
		{
			return;
		}

		const float FaceArea = static_cast<float>((Out.MaxU - Out.MinU + 1u) * (Out.MaxV - Out.MinV + 1u));
		const float Density = (FaceArea > 0.0f) ? (Out.Coverage / FaceArea) : 0.0f;
		const float MinCoverage = (NearPlane == 0u) ? Clustering.MinOuterClusterCoverage
			: Clustering.MinClusterCoverage;
		Out.bValid = (Out.WeightedCoverage >= MinCoverage) && (Density > Clustering.MinDensityPerCluster);
	}

	static void CommitCluster(FCardCluster&& Cluster, std::vector<std::uint8_t>& Assigned,
		std::vector<FCardCluster>& Clusters)
	{
		for (const std::uint32_t Index : Cluster.SurfelIndices)
		{
			if (Index < Assigned.size())
			{
				Assigned[Index] = 1u;
			}
		}
		Clusters.push_back(std::move(Cluster));
	}
};

}
