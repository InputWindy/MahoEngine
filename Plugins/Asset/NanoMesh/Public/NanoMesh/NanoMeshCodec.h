// Adapted from Maho2 NanoMesh (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <Asset/AssetFormat.h>
#include <NanoMesh/INanoMesh.h>
// W0.3: the PURE-MEMORY half of the v3 payload (the single-page decoder + its bit / dequantization
// helpers). It depends on `<NanoMesh/INanoMesh.h>` and the C++ standard library ONLY, so a streaming
// consumer (`GPUDriven`) includes it with zero `<Asset/...>` dependency, and this codec re-uses the SAME
// code through the `NanoMeshCodecDetail` using-directive below instead of keeping a second copy.
#include <NanoMesh/NanoMeshPageDecode.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho
{

namespace NanoMeshCodecDetail
{

/// @brief The v3 page-block / bit-width / stream-descriptor half of the detail namespace.
///
/// W0.3: everything the SINGLE-PAGE decoder needs (the page magic, the record sizes, the bit widths, the
/// bit reader / writer, the octahedral-normal and `EncodeUVFloat` codecs and the attribute-type
/// predicates) now lives in `<NanoMesh/NanoMeshPageDecode.h>` and is pulled in HERE by a using-directive,
/// so `NanoMeshCodecDetail::X` keeps naming it and there is exactly ONE definition in the tree.
using namespace NanoMeshPageDecodeDetail;

/// @brief The 4-byte payload magic `"NMSH"`, read as a little-endian `u32` (`'N' | 'M' << 8 | ...`).
inline constexpr std::uint32_t KNanoMeshPayloadMagic = 0x48534D4Eu;

/// @brief The v3 format tag `"NSM3"`: the field that makes a v2 body relabelled as v3 a clean rejection.
inline constexpr std::uint32_t KNanoMeshPayloadFormatTagV3 = 0x33434D4Eu;

/// @brief Hard bound on the serialized page count (a hostile `PageCount` cannot allocate unboundedly).
inline constexpr std::uint32_t KNanoMeshMaxPageCount = 1u << 20;

/// @brief Bytes of the v3 payload header (4 + 4 + 4 + 4 + 16 + 32 + 16).
inline constexpr std::uint64_t KPayloadHeaderBytesV3 = 80u;

/// @brief Bytes of one v3 page-directory record (10 x u32 + 3 x u64).
inline constexpr std::uint64_t KPageRecordBytesV3 = 64u;

/// @brief Bytes of one v3 cluster record (10 x u32 + 16 f32 + 4 x u32).
inline constexpr std::uint64_t KClusterRecordBytesV3 = 96u;

/// @brief Bytes of one v3 group record (3 u32 + 4 f32 + 1 f32 + 4 u32).
inline constexpr std::uint64_t KGroupRecordBytesV3 = 48u;

/// @brief Bytes of one v3 group-part record (`FNanoMeshGroupPart`).
inline constexpr std::uint64_t KGroupPartBytesV3 = 16u;

/// @brief The default position precision: `ceil(log2(1 / 0.5 mm))` == 11, i.e. a 0.488 mm grid step.
///
/// This is the Maho expression of UE's `Cluster.cpp:1016-1046` density heuristic. UE derives
/// `7 - round(avg(log2(extent)))` from its CENTIMETRE grid, which lands near a 1 mm step for centimetre-scale
/// clusters; Maho works in metres and its acceptance criterion is "a 2 km asset must reconstruct within
/// 1 mm", so the same intent is stated directly as a target reconstruction error and then clamped. A grid
/// step of 0.488 mm bounds the worst-case rounding error at 0.244 mm -- a quarter of the criterion, which
/// leaves headroom for the normal / UV terms.
///
/// A per-page grid is what makes this affordable: positions are relative to the PAGE's own integer minimum,
/// so a sub-millimetre step never has to span 2 km -- the 21-bit ceiling only has to cover the page's extent.
inline constexpr float KTargetPositionErrorMeters = 5.0e-4f;

/// @brief `NANITE_MIN_POSITION_PRECISION`.
inline constexpr std::int32_t KMinPositionPrecision = -20;

/// @brief `NANITE_MAX_POSITION_PRECISION`.
inline constexpr std::int32_t KMaxPositionPrecision = 43;

/// @brief The floor the auto-downgrade loop stops at before it gives up.
inline constexpr std::int32_t KAbsoluteMinPrecisionV3 = -20;

/// @brief The largest coordinate magnitude a quantized position may have (`NANITE_MAX_COORDINATE_VALUE`).
inline constexpr float KMaxCoordinateValue = 1.0e12f;

/// @brief Hard bound on the downgrade loop (`NaniteEncode.cpp:1078` uses `Iterations < 100`).
inline constexpr int KMaxQuantizationDowngrades = 100;

/// @brief One auxiliary stream as the v3 payload describes it (the private mirror of the payload's
///        `StreamDesc` record; no consumer ever names it).
/// @note W0.3: this is `NanoMeshPageDecodeDetail::FNanoMeshAuxStreamV3`, pulled in by the using-directive
///       above -- the alias below keeps the historical spelling for this header's own readers.
using NanoMeshPageDecodeDetail::FNanoMeshAuxStreamV3;

/// @brief Appends `Bytes` raw bytes (`Bytes == 0` is a no-op, even for a null pointer).
inline void AppendRaw(std::vector<std::byte>& Out, const void* Data, std::size_t Bytes)
{
	if (Bytes == 0u)
	{
		return;
	}
	const std::byte* First = static_cast<const std::byte*>(Data);
	Out.insert(Out.end(), First, First + Bytes);
}

/// @brief Appends one contiguous POD array as its raw memory image (the zero-parse bulk write).
template <typename TElement>
inline void AppendBulk(std::vector<std::byte>& Out, const std::vector<TElement>& Values)
{
	static_assert(std::is_trivially_copyable_v<TElement>,
		"A `.masset` bulk array is memcpy'd verbatim, so its element type must be trivially copyable");
	AppendRaw(Out, Values.data(), Values.size() * sizeof(TElement));
}

/// @brief Appends one little-endian `u16` (`AssetContainer.h` has no `AppendU16`).
inline void AppendU16(std::vector<std::byte>& Out, std::uint16_t Value)
{
	FAssetBinaryWriter(Out).WriteU8(static_cast<std::uint8_t>(Value & 0xFFu));
	FAssetBinaryWriter(Out).WriteU8(static_cast<std::uint8_t>((Value >> 8) & 0xFFu));
}

/// @brief Appends one bounding sphere as `center.xyz + radius`.
inline void AppendSphere(std::vector<std::byte>& Out, const FNanoBoundingSphere& Sphere)
{
	FAssetBinaryWriter(Out).WriteF32(Sphere.Center.X);
	FAssetBinaryWriter(Out).WriteF32(Sphere.Center.Y);
	FAssetBinaryWriter(Out).WriteF32(Sphere.Center.Z);
	FAssetBinaryWriter(Out).WriteF32(Sphere.Radius);
}

/// @brief Appends one normal cone as `axis.xyz + cutoff`.
inline void AppendCone(std::vector<std::byte>& Out, const FNanoNormalCone& Cone)
{
	FAssetBinaryWriter(Out).WriteF32(Cone.Axis.X);
	FAssetBinaryWriter(Out).WriteF32(Cone.Axis.Y);
	FAssetBinaryWriter(Out).WriteF32(Cone.Axis.Z);
	FAssetBinaryWriter(Out).WriteF32(Cone.Cutoff);
}

/// @brief Reads one bounding sphere written by `AppendSphere`.
[[nodiscard]] inline bool ReadSphere(FAssetBinaryReader& Reader,
	FNanoBoundingSphere& Out) noexcept
{
	return Reader.ReadF32(Out.Center.X) && Reader.ReadF32(Out.Center.Y)
		&& Reader.ReadF32(Out.Center.Z) && Reader.ReadF32(Out.Radius);
}

/// @brief Reads one normal cone written by `AppendCone`.
[[nodiscard]] inline bool ReadCone(FAssetBinaryReader& Reader,
	FNanoNormalCone& Out) noexcept
{
	return Reader.ReadF32(Out.Axis.X) && Reader.ReadF32(Out.Axis.Y) && Reader.ReadF32(Out.Axis.Z)
		&& Reader.ReadF32(Out.Cutoff);
}

/// @brief The deterministic single-Root-Page table of an asset that carries none (a hand-built asset).
///
/// A codec must be able to persist ANY legal asset, including one a tool assembled without running the
/// builder. Such an asset has no streaming pages by definition, so the synthesized table is exactly one
/// resident Root Page covering every cluster -- which is what "no streaming" means in this ABI.
[[nodiscard]] inline FNanoMeshPageDesc MakeWholeAssetRootPage(const FNanoMeshAsset& Asset) noexcept
{
	FNanoMeshPageDesc Page;
	Page.PageIndex    = 0;
	Page.FirstCluster = 0;
	Page.ClusterCount = static_cast<std::uint32_t>(Asset.Clusters.size());
	Page.bIsRootPage  = 1;
	std::uint32_t FirstIndex = 0xFFFFFFFFu;
	std::uint32_t LastIndex  = 0;
	std::uint32_t MinVertex  = 0xFFFFFFFFu;
	std::uint32_t MaxVertex  = 0;
	for (const FNanoCluster& Cluster : Asset.Clusters)
	{
		FirstIndex = (std::min)(FirstIndex, Cluster.FirstIndex);
		LastIndex  = (std::max)(LastIndex, Cluster.FirstIndex + Cluster.IndexCount);
		for (std::uint32_t Corner = 0; Corner < Cluster.IndexCount; ++Corner)
		{
			const std::uint32_t Vertex = Asset.Indices[Cluster.FirstIndex + Corner];
			MinVertex = (std::min)(MinVertex, Vertex);
			MaxVertex = (std::max)(MaxVertex, Vertex);
		}
	}
	if (FirstIndex == 0xFFFFFFFFu || MinVertex == 0xFFFFFFFFu)
	{
		return Page;
	}
	Page.FirstIndex  = FirstIndex;
	Page.IndexCount  = LastIndex - FirstIndex;
	Page.FirstVertex = MinVertex;
	Page.VertexCount = (MaxVertex - MinVertex) + 1u;
	return Page;
}

} // namespace NanoMeshCodecDetail

// Portable v3 payload only. The host decides how the payload is stored.
struct FNanoMeshCodec
{
    static constexpr std::uint32_t KNanoMeshPayloadVersion = 3;

	/// @brief `true` when `Asset` can be serialized without losing or inventing a single field.
	///
	/// Stricter than `FNanoMeshAsset::IsValid()` on purpose: a persisted asset must have legal cluster
	/// ranges, in-bounds indices, component widths inside `[1, 4]`, unique attribute semantics, a legacy mirror
	/// that really is a mirror, and -- when it carries the group-part table -- parts that really do tile every
	/// group in ascending page order.
	[[nodiscard]] static bool Validate(const FNanoMeshAsset& Asset) noexcept
	{
		const std::size_t VertexCount = Asset.Positions.size();
		const std::size_t IndexCount  = Asset.Indices.size();
		if (VertexCount == 0u || IndexCount == 0u || (IndexCount % 3u) != 0u || Asset.Clusters.empty())
		{
			return false;
		}
		if (VertexCount > 0xFFFFFFFFu || IndexCount > 0xFFFFFFFFu
			|| Asset.Clusters.size() > 0xFFFFFFFFu || Asset.Groups.size() > 0xFFFFFFFFu
			|| Asset.Attributes.size() > NanoMeshCodecDetail::KNanoMeshMaxSerializedStreams)
		{
			return false;
		}
		if (Asset.LodCount < 1u || Asset.LodCount > KNanoMeshMaxLodLevels
            || Asset.Pages.size() > NanoMeshCodecDetail::KNanoMeshMaxPageCount
            || Asset.GroupParts.size() > UINT32_MAX || !Asset.TotalBounds.Center.IsFinite()
            || !std::isfinite(Asset.TotalBounds.Radius) || Asset.TotalBounds.Radius < 0)
		{
			return false;
		}

		for (const auto& V : Asset.Positions) if (!V.IsFinite()) return false;
        for (const auto& V : Asset.Normals) if (!V.IsFinite()) return false;
        for (const auto& V : Asset.UV0) if (!V.IsFinite()) return false;
        std::uint64_t ExpectedFirst = 0;
        for (const FNanoCluster& Cluster : Asset.Clusters)
        {
            if (Cluster.FirstIndex != ExpectedFirst || Cluster.IndexCount == 0u || (Cluster.IndexCount % 3u) != 0u
                || Cluster.VertexOffset != 0 || Cluster.LodLevel >= Asset.LodCount
                || !Cluster.Bounds.Center.IsFinite() || !std::isfinite(Cluster.Bounds.Radius)
                || Cluster.Bounds.Radius < 0 || !std::isfinite(Cluster.SelfError)
                || Cluster.SelfError < 0 || !std::isfinite(Cluster.ParentError)
                || Cluster.ParentError < Cluster.SelfError
                || (Cluster.GroupId != KNanoMeshInvalidGroup && Cluster.GroupId >= Asset.Groups.size())
                || (Cluster.GeneratingGroupId != KNanoMeshInvalidGroup && Cluster.GeneratingGroupId >= Asset.Groups.size()))
			{
				return false;
			}
			ExpectedFirst += Cluster.IndexCount;
            if (ExpectedFirst > IndexCount)
			{
				return false;
			}
		}
		if (ExpectedFirst != IndexCount) return false;
        for (const std::uint32_t Index : Asset.Indices)
		{
			if (static_cast<std::size_t>(Index) >= VertexCount)
			{
				return false;
			}
		}
		for (const FNanoClusterGroup& Group : Asset.Groups)
		{
			if (static_cast<std::uint64_t>(Group.FirstCluster) + Group.ClusterCount
				> static_cast<std::uint64_t>(Asset.Clusters.size()))
			{
				return false;
			}
		}

		// The OPTIONAL group-part table, when present, must be a real tiling of every group's child run.
		if (!Asset.GroupParts.empty())
		{
			for (const FNanoMeshGroupPart& Part : Asset.GroupParts)
			{
				if (Part.Reserved != 0u || Part.ClusterCount == 0u)
				{
					return false;
				}
			}
			for (const FNanoClusterGroup& Group : Asset.Groups)
			{
				if (Group.PartCount == 0u)
				{
					continue; // an unpopulated group: a consumer falls back to FirstCluster / ClusterCount
				}
				if (Group.FirstPart == KNanoMeshInvalidPart
					|| static_cast<std::uint64_t>(Group.FirstPart) + Group.PartCount
						> static_cast<std::uint64_t>(Asset.GroupParts.size())
					|| Group.PartCount > KNanoMeshMaxGroupParts)
				{
					return false;
				}
				std::uint64_t Covered = 0;
				for (std::uint32_t Part = 0; Part < Group.PartCount; ++Part)
				{
					Covered += Asset.GroupParts[Group.FirstPart + Part].ClusterCount;
				}
				if (Covered != Group.ClusterCount)
				{
					return false;
				}
			}
		}

		// The OPTIONAL page table, when present, must partition BOTH the cluster and the index arrays:
		// contiguous, ascending, gap-free and covering everything exactly once. A table that left a hole would
		// make a streaming renderer draw an object with a piece missing -- silently.
		if (!Asset.Pages.empty())
		{
			if (Asset.RootPageCount == 0u || Asset.RootPageCount > Asset.Pages.size()
				|| Asset.Pages[0].bIsRootPage == 0u)
			{
				return false;
			}
			std::uint64_t ClusterCursor = 0;
			std::uint64_t IndexCursor   = 0;
			for (std::uint32_t Slot = 0; Slot < Asset.Pages.size(); ++Slot)
			{
				const FNanoMeshPageDesc& Page = Asset.Pages[Slot];
				if (Page.PageIndex != Slot || Page.ClusterCount == 0u || Page.IndexCount == 0u
					|| (Page.IndexCount % 3u) != 0u)
				{
					return false;
				}
				if (Page.FirstCluster != ClusterCursor || Page.FirstIndex != IndexCursor)
				{
					return false;
				}
				if (ClusterCursor + Page.ClusterCount > Asset.Clusters.size()
                    || Page.MinLodLevel > Page.MaxLodLevel || Page.MaxLodLevel >= Asset.LodCount
                    || (Slot < Asset.RootPageCount) != (Page.bIsRootPage != 0)) return false;
                for (const auto& C : std::span(Asset.Clusters).subspan(Page.FirstCluster, Page.ClusterCount))
                {
                    if (C.PageIndex != Slot) return false;
                    IndexCursor += C.IndexCount;
                }
                if (IndexCursor != std::uint64_t(Page.FirstIndex) + Page.IndexCount) return false;
                ClusterCursor += Page.ClusterCount;
			}
			if (ClusterCursor != Asset.Clusters.size() || IndexCursor != IndexCount)
			{
				return false;
			}
		}

		std::uint32_t SeenTypes        = 0;
		std::uint32_t NormalComponents = 0;
		std::uint32_t Uv0Components    = 0;
		for (const FNanoAttributeStream& Stream : Asset.Attributes)
		{
			if (!NanoMeshCodecDetail::IsKnownAttributeType(Stream.AttributeType)
				|| !NanoMeshCodecDetail::IsInterpolationCompatible(Stream.InterpolationType,
					Stream.ComponentCount))
			{
				return false;
			}
			const std::uint32_t TypeBit = 1u << static_cast<unsigned>(Stream.AttributeType);
			if ((SeenTypes & TypeBit) != 0u)
			{
				return false; // the same semantic twice: a consumer would silently pick one
			}
			SeenTypes |= TypeBit;
			if (Stream.Data.size() != VertexCount * static_cast<std::size_t>(Stream.ComponentCount))
			{
				return false;
			}
			if (Stream.AttributeType == ENanoAttributeType::Normal)
			{
				NormalComponents = Stream.ComponentCount;
			}
			else if (Stream.AttributeType == ENanoAttributeType::UV0)
			{
				Uv0Components = Stream.ComponentCount;
			}
		}

		if (!Asset.Normals.empty() && (NormalComponents != 3u || Asset.Normals.size() != VertexCount))
		{
			return false;
		}
		if (!Asset.UV0.empty() && (Uv0Components != 2u || Asset.UV0.size() != VertexCount))
		{
			return false;
		}
		return true;
	}

	/// @return `false` (with `Out` cleared) for an invalid asset or a page block that cannot be encoded (a page
	///         wider than the 21-bit grid even after the downgrade loop, or more than 65535 vertices).
	static bool Encode(const FNanoMeshAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		if (!Validate(Asset))
		{
			return false;
		}

		const std::uint32_t ClusterCount = static_cast<std::uint32_t>(Asset.Clusters.size());
		const std::uint32_t GroupCount   = static_cast<std::uint32_t>(Asset.Groups.size());

		std::vector<FNanoMeshPageDesc> Pages = Asset.Pages.empty()
			? std::vector<FNanoMeshPageDesc>{ NanoMeshCodecDetail::MakeWholeAssetRootPage(Asset) }
			: Asset.Pages;
		const std::uint32_t PageCount     = static_cast<std::uint32_t>(Pages.size());
		const std::uint32_t RootPageCount = (Asset.RootPageCount == 0u) ? 1u : Asset.RootPageCount;
		if (PageCount == 0u || RootPageCount == 0u || RootPageCount > PageCount)
		{
			return false;
		}

		std::vector<FNanoMeshGroupPart> Parts;
		std::vector<std::uint32_t>      SynthesizedPartCounts; ///< per group, when `Parts` was synthesized
		if (!Asset.GroupParts.empty())
		{
			Parts = Asset.GroupParts;
		}
		else if (!BuildDefaultGroupParts(Asset, Pages, Parts, SynthesizedPartCounts))
		{
			return false;
		}

		std::vector<std::uint32_t> AuxStreamSlots;
		for (std::uint32_t Slot = 0; Slot < static_cast<std::uint32_t>(Asset.Attributes.size()); ++Slot)
		{
			const FNanoAttributeStream& Stream = Asset.Attributes[Slot];
			if (!NanoMeshCodecDetail::IsBakedStreamV3(Stream.AttributeType, Stream.ComponentCount))
			{
				AuxStreamSlots.push_back(Slot);
			}
		}

		// A boundary vertex can be referenced by pages of very different
		// spans. Use one exponent for the file so it always snaps to the
		// same integer grid. The origin and bit counts still belong to each
		// independent page, even for far-apart regions of a large mesh.
		auto Precision = InitialPrecision();
		for (const auto& Page : Pages)
		{
			const auto Indices = std::span(Asset.Indices).subspan(Page.FirstIndex, Page.IndexCount);
			FVec3 Lo = Asset.Positions[Indices.front()], Hi = Lo;
			for (const auto Index : Indices)
			{
				const auto& P = Asset.Positions[Index];
				Lo.X = (std::min)(Lo.X, P.X);
				Lo.Y = (std::min)(Lo.Y, P.Y);
				Lo.Z = (std::min)(Lo.Z, P.Z);
				Hi.X = (std::max)(Hi.X, P.X);
				Hi.Y = (std::max)(Hi.Y, P.Y);
				Hi.Z = (std::max)(Hi.Z, P.Z);
			}
			FPageQuantization Plan;
			const FVec3 Ends[]{Lo, Hi};
			if (!PlanPageQuantization(Ends, Precision, Plan)) return false;
			Precision = Plan.Precision;
		}

		// The per-page geometry blocks are built FIRST: their sizes decide every offset in the payload.
		std::vector<std::vector<std::byte>> Blocks(PageCount);
		for (std::uint32_t Slot = 0; Slot < PageCount; ++Slot)
		{
			if (!BuildPageBlockV3(Asset, Pages[Slot], Precision, AuxStreamSlots, Blocks[Slot]))
			{
				Out.clear();
				return false;
			}
		}

		const std::uint64_t DirectoryBytes =
			static_cast<std::uint64_t>(PageCount) * NanoMeshCodecDetail::KPageRecordBytesV3
			+ static_cast<std::uint64_t>(ClusterCount) * NanoMeshCodecDetail::KClusterRecordBytesV3
			+ static_cast<std::uint64_t>(GroupCount) * NanoMeshCodecDetail::KGroupRecordBytesV3
			+ static_cast<std::uint64_t>(Parts.size()) * NanoMeshCodecDetail::KGroupPartBytesV3
			+ static_cast<std::uint64_t>(AuxStreamSlots.size())
				* NanoMeshCodecDetail::KStreamDescBytesV3;
		const std::uint64_t ContainerBytes = NanoMeshCodecDetail::KPayloadHeaderBytesV3 + DirectoryBytes;

		std::size_t EstimatedBytes = static_cast<std::size_t>(ContainerBytes);
		for (const std::vector<std::byte>& Block : Blocks)
		{
			EstimatedBytes += Block.size();
		}
		Out.reserve(EstimatedBytes);

		// The payload-level precision is the FIRST page's precision (informational: every page carries its own).
		std::uint32_t GlobalPrecision = 0u;
		if (!NanoMeshCodecDetail::ReadU32At(Blocks[0], 24u, GlobalPrecision))
		{
			return false;
		}
		// The v3 payload's vertex count is the sum of the PAGE-LOCAL vertex counts (a shared vertex is stored
		// once per page, which is the whole point of page-local addressing), NOT the flat asset's slot count.
		std::uint64_t TotalPageVertices = 0u;
		for (const std::vector<std::byte>& Block : Blocks)
		{
			std::uint32_t PageVertices = 0u;
			if (!NanoMeshCodecDetail::ReadU32At(Block, 16u, PageVertices))
			{
				return false;
			}
			TotalPageVertices += PageVertices;
		}
		if (TotalPageVertices == 0u || TotalPageVertices > 0xFFFFFFFFu)
		{
			return false;
		}

		FAssetBinaryWriter(Out).WriteU32(NanoMeshCodecDetail::KNanoMeshPayloadMagic);
		FAssetBinaryWriter(Out).WriteU32(KNanoMeshPayloadVersion);
		FAssetBinaryWriter(Out).WriteU32(NanoMeshCodecDetail::KNanoMeshPayloadFormatTagV3);
		FAssetBinaryWriter(Out).WriteU32(Asset.LodCount);
		NanoMeshCodecDetail::AppendSphere(Out, Asset.TotalBounds);
		FAssetBinaryWriter(Out).WriteU32(ClusterCount);
		FAssetBinaryWriter(Out).WriteU32(GroupCount);
		FAssetBinaryWriter(Out).WriteU32(static_cast<std::uint32_t>(Parts.size()));
		FAssetBinaryWriter(Out).WriteU32(PageCount);
		FAssetBinaryWriter(Out).WriteU32(RootPageCount);
		FAssetBinaryWriter(Out).WriteU32(static_cast<std::uint32_t>(AuxStreamSlots.size()));
		FAssetBinaryWriter(Out).WriteU32(GlobalPrecision);
		FAssetBinaryWriter(Out).WriteU32(KNanoMeshMaxGroupParts);
		FAssetBinaryWriter(Out).WriteU32(static_cast<std::uint32_t>(TotalPageVertices));
		FAssetBinaryWriter(Out).WriteU32(static_cast<std::uint32_t>(Asset.Indices.size()));
		FAssetBinaryWriter(Out).WriteU32(0u);
		FAssetBinaryWriter(Out).WriteU32(0u);

		// The page directory, with ABSOLUTE payload byte offsets into the block region.
		std::uint64_t BlockCursor = ContainerBytes;
		for (std::uint32_t Slot = 0; Slot < PageCount; ++Slot)
		{
			const FNanoMeshPageDesc& Page  = Pages[Slot];
			const std::uint64_t      Bytes = static_cast<std::uint64_t>(Blocks[Slot].size());
			// The v3 record describes the v3 PAGE, so `VertexCount` is the page's own de-duplicated vertex
			// count (the block header is the authority), not the legacy global min..max span.
			std::uint32_t PageVertices = 0u;
			if (!NanoMeshCodecDetail::ReadU32At(Blocks[Slot], 16u, PageVertices))
			{
				return false;
			}
			FAssetBinaryWriter(Out).WriteU32(Slot);
			FAssetBinaryWriter(Out).WriteU32(Page.FirstCluster);
			FAssetBinaryWriter(Out).WriteU32(Page.ClusterCount);
			FAssetBinaryWriter(Out).WriteU32(Page.IndexCount);
			FAssetBinaryWriter(Out).WriteU32(PageVertices);
			FAssetBinaryWriter(Out).WriteU32(Page.MinLodLevel);
			FAssetBinaryWriter(Out).WriteU32(Page.MaxLodLevel);
			FAssetBinaryWriter(Out).WriteU32(Page.bIsRootPage);
			FAssetBinaryWriter(Out).WriteU32(static_cast<std::uint32_t>(Bytes));
            FAssetBinaryWriter(Out).WriteU32(static_cast<std::uint32_t>(
                ComputeAssetHash64(Blocks[Slot].data(), Blocks[Slot].size())));
			FAssetBinaryWriter(Out).WriteU64(BlockCursor);
			FAssetBinaryWriter(Out).WriteU64(Bytes);
			FAssetBinaryWriter(Out).WriteU64(EstimateGpuBytesV3(Blocks[Slot]));
			BlockCursor += Bytes;
		}

		// The cluster records (the two page-local fields are informational: a decoded asset is globally
		// addressed, so they are written as 0 and the page block is the authority).
		for (const FNanoCluster& Cluster : Asset.Clusters)
		{
			FAssetBinaryWriter(Out).WriteU32(Cluster.FirstIndex);
			FAssetBinaryWriter(Out).WriteU32(Cluster.IndexCount);
			FAssetBinaryWriter(Out).WriteU32(Cluster.VertexOffset);
			FAssetBinaryWriter(Out).WriteU32(Cluster.LodLevel);
			FAssetBinaryWriter(Out).WriteU32(Cluster.GroupId);
			FAssetBinaryWriter(Out).WriteU32(Cluster.GeneratingGroupId);
			NanoMeshCodecDetail::AppendSphere(Out, Cluster.Bounds);
			NanoMeshCodecDetail::AppendSphere(Out, Cluster.ParentBounds);
			FAssetBinaryWriter(Out).WriteF32(Cluster.SelfError);
			FAssetBinaryWriter(Out).WriteF32(Cluster.ParentError);
			NanoMeshCodecDetail::AppendCone(Out, Cluster.NormalCone);
			FAssetBinaryWriter(Out).WriteU32(Asset.Pages.empty() ? 0u : Cluster.PageIndex);
			FAssetBinaryWriter(Out).WriteU32(0u);
			FAssetBinaryWriter(Out).WriteU32(0u);
			FAssetBinaryWriter(Out).WriteU32(Cluster.PackedNormalCone);
		}

		// ── the group records and their parts ─────────────────────────────────────────────────
		std::uint32_t SynthesizedRunning = 0u;
		for (std::size_t GroupIndex = 0; GroupIndex < Asset.Groups.size(); ++GroupIndex)
		{
			const FNanoClusterGroup& Group = Asset.Groups[GroupIndex];
			// An asset that carried no part table gets the synthesized one published into its records, so the
			// payload is internally consistent either way.
			std::uint32_t FirstPart = Group.FirstPart;
			std::uint32_t PartCount = Group.PartCount;
			if (!SynthesizedPartCounts.empty())
			{
				FirstPart = SynthesizedRunning;
				PartCount = (GroupIndex < SynthesizedPartCounts.size()) ? SynthesizedPartCounts[GroupIndex] : 0u;
				SynthesizedRunning += PartCount;
			}
			FAssetBinaryWriter(Out).WriteU32(Group.FirstCluster);
			FAssetBinaryWriter(Out).WriteU32(Group.ClusterCount);
			FAssetBinaryWriter(Out).WriteU32(Group.LodLevel);
			NanoMeshCodecDetail::AppendSphere(Out, Group.Bounds);
			FAssetBinaryWriter(Out).WriteF32(Group.MaxParentError);
			FAssetBinaryWriter(Out).WriteU32(FirstPart);
			FAssetBinaryWriter(Out).WriteU32(PartCount);
			FAssetBinaryWriter(Out).WriteU32(0u);
			FAssetBinaryWriter(Out).WriteU32(0u);
		}
		for (const FNanoMeshGroupPart& Part : Parts)
		{
			FAssetBinaryWriter(Out).WriteU32(Part.PageIndex);
			FAssetBinaryWriter(Out).WriteU32(Part.FirstClusterInPage);
			FAssetBinaryWriter(Out).WriteU32(Part.ClusterCount);
			FAssetBinaryWriter(Out).WriteU32(0u);
		}

		for (const std::uint32_t Slot : AuxStreamSlots)
		{
			const FNanoAttributeStream& Stream = Asset.Attributes[Slot];
			FAssetBinaryWriter(Out).WriteU32(static_cast<std::uint32_t>(static_cast<std::uint8_t>(Stream.AttributeType))
					| (static_cast<std::uint32_t>(static_cast<std::uint8_t>(Stream.InterpolationType)) << 8)
					| (Stream.ComponentCount << 16));
			FAssetBinaryWriter(Out).WriteU32(0u);
		}

		if (Out.size() != ContainerBytes) return false;
        const auto Checksum = MetadataChecksum(Out);
        for (unsigned I = 0; I < 8; ++I)
            Out[PrefixBytes - 8 + I] = static_cast<std::byte>((Checksum >> (8 * I)) & 255u);

        for (const std::vector<std::byte>& Block : Blocks)
        {
            NanoMeshCodecDetail::AppendRaw(Out, Block.data(), Block.size());
		}
		return true;
	}

	/// @brief Decodes a v3 payload into a FULLY MATERIALIZED flat asset.
	///
	/// The reconstruction is exact w.r.t. what the payload says: positions are the dequantized grid values,
	/// indices are the expanded page-local ones rebased into ONE global vertex array laid out in page order, and
	/// the two legacy mirrors are rebuilt from the streams. That makes a decoded v3 asset a perfectly ordinary
	/// `FNanoMeshAsset` -- globally addressed, `VertexOffset == 0` -- so every existing consumer keeps working,
	/// while a STREAMING consumer can ignore `Positions` entirely and use `DecodeSinglePageV3`.
	static bool Decode(std::span<const std::byte> Bytes, FNanoMeshAsset& Out)
    {
        return DecodePayload(Bytes, Bytes.size(), false, Out);
    }

    static constexpr auto PrefixBytes = NanoMeshCodecDetail::KPayloadHeaderBytesV3;

    // Size of the complete metadata region, including the fixed header.
    // No storage is allocated before the caller has applied its read budget.
    [[nodiscard]] static std::uint64_t MetadataBytes(std::span<const std::byte> Header) noexcept
    {
        using namespace NanoMeshCodecDetail;
        if (Header.size() < PrefixBytes) return 0;
        std::uint32_t H[20]{};
        FAssetBinaryReader Reader(Header);
        for (auto& Word : H) if (!Reader.ReadU32(Word)) return 0;
        if (H[0] != KNanoMeshPayloadMagic || H[1] != KNanoMeshPayloadVersion
            || H[2] != KNanoMeshPayloadFormatTagV3 || !H[11] || H[11] > KNanoMeshMaxPageCount) return 0;
        return PrefixBytes + H[11]*KPageRecordBytesV3 + H[8]*KClusterRecordBytesV3
            + H[9]*KGroupRecordBytesV3 + H[10]*KGroupPartBytesV3 + H[13]*KStreamDescBytesV3;
    }

    // Read only the descriptor tables. No vertex or index array is allocated.
    [[nodiscard]] static bool DecodeMetadata(std::span<const std::byte> Header,
                                             std::uint64_t PayloadBytes, FNanoMeshAsset& Out)
    {
        return DecodePayload(Header, PayloadBytes, true, Out);
    }

private:
    static std::uint64_t MetadataChecksum(std::span<const std::byte> Metadata) noexcept
    {
        return ComputeAssetHash64(Metadata.data(), PrefixBytes - 8)
            ^ ComputeAssetHash64(Metadata.data() + PrefixBytes, Metadata.size() - PrefixBytes);
    }

    static bool DecodePayload(std::span<const std::byte> Bytes, std::uint64_t PayloadBytes,
                              bool MetadataOnly, FNanoMeshAsset& Out)
    {
        Out = FNanoMeshAsset{};

        const auto Payload = Bytes;
		FAssetBinaryReader Reader(Payload);

		const auto Reject = [&Out]() -> bool
		{
			Out = FNanoMeshAsset{};
			return false;
		};

		std::uint32_t Magic     = 0;
		std::uint32_t Version   = 0;
		std::uint32_t FormatTag = 0;
		std::uint32_t LodCount  = 0;
		if (!Reader.ReadU32(Magic) || Magic != NanoMeshCodecDetail::KNanoMeshPayloadMagic
			|| !Reader.ReadU32(Version) || Version != KNanoMeshPayloadVersion
			|| !Reader.ReadU32(FormatTag) || FormatTag != NanoMeshCodecDetail::KNanoMeshPayloadFormatTagV3
			|| !Reader.ReadU32(LodCount))
		{
			return Reject();
		}
		if (LodCount < 1u || LodCount > KNanoMeshMaxLodLevels)
		{
			return Reject();
		}

		FNanoBoundingSphere TotalBounds;
		if (!NanoMeshCodecDetail::ReadSphere(Reader, TotalBounds))
		{
			return Reject();
		}

		std::uint32_t ClusterCount   = 0;
		std::uint32_t GroupCount     = 0;
		std::uint32_t GroupPartCount = 0;
		std::uint32_t PageCount      = 0;
		std::uint32_t RootPageCount  = 0;
		std::uint32_t StreamCount    = 0;
		std::uint32_t Precision      = 0;
		std::uint32_t MaxGroupParts  = 0;
		std::uint32_t VertexCount    = 0;
		std::uint32_t IndexCount     = 0;
		std::uint32_t Reserved0      = 0;
		std::uint32_t Reserved1      = 0;
		if (!Reader.ReadU32(ClusterCount) || !Reader.ReadU32(GroupCount)
			|| !Reader.ReadU32(GroupPartCount) || !Reader.ReadU32(PageCount)
			|| !Reader.ReadU32(RootPageCount) || !Reader.ReadU32(StreamCount)
			|| !Reader.ReadU32(Precision) || !Reader.ReadU32(MaxGroupParts)
			|| !Reader.ReadU32(VertexCount) || !Reader.ReadU32(IndexCount)
			|| !Reader.ReadU32(Reserved0) || !Reader.ReadU32(Reserved1))
		{
			return Reject();
		}
		(void)Precision;
		if (ClusterCount == 0u || IndexCount == 0u || (IndexCount % 3u) != 0u || VertexCount == 0u
			|| PageCount == 0u || PageCount > NanoMeshCodecDetail::KNanoMeshMaxPageCount
			|| RootPageCount == 0u || RootPageCount > PageCount
			|| StreamCount > NanoMeshCodecDetail::KNanoMeshMaxSerializedStreams || MaxGroupParts == 0u
			|| MaxGroupParts > KNanoMeshMaxGroupParts)
		{
			return Reject();
		}

		const std::uint64_t TableBytes =
			static_cast<std::uint64_t>(PageCount) * NanoMeshCodecDetail::KPageRecordBytesV3
			+ static_cast<std::uint64_t>(ClusterCount) * NanoMeshCodecDetail::KClusterRecordBytesV3
			+ static_cast<std::uint64_t>(GroupCount) * NanoMeshCodecDetail::KGroupRecordBytesV3
			+ static_cast<std::uint64_t>(GroupPartCount) * NanoMeshCodecDetail::KGroupPartBytesV3
			+ static_cast<std::uint64_t>(StreamCount) * NanoMeshCodecDetail::KStreamDescBytesV3;
		if (TableBytes > Reader.Remaining() || (MetadataOnly && TableBytes != Reader.Remaining())
            || Bytes.size() > PayloadBytes)
		{
			return Reject();
		}

		const auto ExpectedChecksum = (std::uint64_t{Reserved1} << 32) | Reserved0;
        if (MetadataChecksum(Bytes.first(static_cast<std::size_t>(PrefixBytes + TableBytes))) != ExpectedChecksum)
            return Reject();

        std::vector<FNanoMeshPageDesc> Pages(PageCount);
		for (std::uint32_t Slot = 0; Slot < PageCount; ++Slot)
		{
			std::uint32_t PageIndex    = 0;
			std::uint32_t FirstCluster = 0;
			std::uint32_t PageClusters = 0;
			std::uint32_t PageIndices  = 0;
			std::uint32_t PageVertices = 0;
			std::uint32_t MinLod       = 0;
			std::uint32_t MaxLod       = 0;
			std::uint32_t bRoot        = 0;
			std::uint32_t DataBytes    = 0;
			std::uint32_t Reserved     = 0;
			std::uint64_t DataOffset   = 0;
			std::uint64_t DiskBytes    = 0;
			std::uint64_t GpuBytes     = 0;
			if (!Reader.ReadU32(PageIndex) || !Reader.ReadU32(FirstCluster) || !Reader.ReadU32(PageClusters)
				|| !Reader.ReadU32(PageIndices) || !Reader.ReadU32(PageVertices) || !Reader.ReadU32(MinLod)
				|| !Reader.ReadU32(MaxLod) || !Reader.ReadU32(bRoot) || !Reader.ReadU32(DataBytes)
				|| !Reader.ReadU32(Reserved) || !Reader.ReadU64(DataOffset) || !Reader.ReadU64(DiskBytes)
				|| !Reader.ReadU64(GpuBytes))
			{
				return Reject();
			}
			if (PageIndex != Slot || PageClusters == 0u || PageIndices == 0u
				|| (PageIndices % 3u) != 0u || DiskBytes != DataBytes || DiskBytes == 0u || bRoot > 1u
				|| DataOffset > PayloadBytes || DiskBytes > PayloadBytes - DataOffset
				|| (Slot < RootPageCount) != (bRoot != 0u))
			{
				return Reject();
			}
			FNanoMeshPageDesc& Page = Pages[Slot];
			Page.Checksum = Reserved;
            Page.PageIndex    = Slot;
			Page.FirstCluster = FirstCluster;
			Page.ClusterCount = PageClusters;
			Page.IndexCount   = PageIndices;
			Page.VertexCount  = PageVertices;
			Page.MinLodLevel  = MinLod;
			Page.MaxLodLevel  = MaxLod;
			Page.bIsRootPage  = bRoot;
			Page.FileOffset   = DataOffset;
			Page.DiskBytes    = DiskBytes;
			Page.GpuBytes     = GpuBytes;
			Page.ByteSize     = static_cast<std::uint64_t>(PageIndices) * sizeof(std::uint32_t);
			// W0.3: this descriptor's bytes are a v3 SELF-CONTAINED block, so a streaming consumer reads
			// `DiskBytes` at `FileOffset` and hands them to `DecodeNanoMeshPageV3` -- never the historical
			// `ByteSize` u32 index run.
			Page.PayloadVersion = KNanoMeshPayloadVersion;
		}

		// Every descriptor must tile the payload in storage order. Validate
        // counts before reserve(), including counts for still-cold pages.
        std::uint64_t NextByte = PrefixBytes + TableBytes, NextCluster = 0, NextIndex = 0, NextVertex = 0;
        for (auto& P : Pages)
        {
            if (P.FileOffset != NextByte || P.FirstCluster != NextCluster || !P.VertexCount
                || P.VertexCount > KNanoMeshMaxPageVertices || P.MinLodLevel > P.MaxLodLevel
                || P.MaxLodLevel >= LodCount || P.VertexCount > P.DiskBytes || P.IndexCount > P.DiskBytes * 8u)
                return Reject();
            P.FirstVertex = static_cast<std::uint32_t>(NextVertex);
            P.FirstIndex = static_cast<std::uint32_t>(NextIndex);
            NextVertex += P.VertexCount;
            NextCluster += P.ClusterCount;
            NextIndex += P.IndexCount;
            NextByte += P.DiskBytes;
        }
        if (NextByte != PayloadBytes || NextVertex != VertexCount || NextCluster != ClusterCount
            || NextIndex != IndexCount || !TotalBounds.Center.IsFinite()
            || !std::isfinite(TotalBounds.Radius) || TotalBounds.Radius < 0) return Reject();

        std::vector<FNanoCluster> Clusters(ClusterCount);
		for (FNanoCluster& Cluster : Clusters)
		{
			std::uint32_t PageLocalFirstVertex = 0;
			std::uint32_t PageLocalVertexCount = 0;
			if (!Reader.ReadU32(Cluster.FirstIndex) || !Reader.ReadU32(Cluster.IndexCount)
				|| !Reader.ReadU32(Cluster.VertexOffset) || !Reader.ReadU32(Cluster.LodLevel)
				|| !Reader.ReadU32(Cluster.GroupId) || !Reader.ReadU32(Cluster.GeneratingGroupId)
				|| !NanoMeshCodecDetail::ReadSphere(Reader, Cluster.Bounds)
				|| !NanoMeshCodecDetail::ReadSphere(Reader, Cluster.ParentBounds)
				|| !Reader.ReadF32(Cluster.SelfError) || !Reader.ReadF32(Cluster.ParentError)
				|| !NanoMeshCodecDetail::ReadCone(Reader, Cluster.NormalCone)
				|| !Reader.ReadU32(Cluster.PageIndex) || !Reader.ReadU32(PageLocalFirstVertex)
				|| !Reader.ReadU32(PageLocalVertexCount) || !Reader.ReadU32(Cluster.PackedNormalCone))
			{
				return Reject();
			}
			if (Cluster.IndexCount == 0u || (Cluster.IndexCount % 3u) != 0u
				|| static_cast<std::uint64_t>(Cluster.FirstIndex) + Cluster.IndexCount
					> static_cast<std::uint64_t>(IndexCount)
				|| Cluster.PageIndex >= PageCount)
			{
				return Reject();
			}
		}

		for (const auto& P : Pages)
        {
            std::uint64_t Cursor = P.FirstIndex;
            for (const auto& C : std::span(Clusters).subspan(P.FirstCluster, P.ClusterCount))
            {
                if (C.FirstIndex != Cursor || C.VertexOffset || C.PageIndex != P.PageIndex
                    || C.LodLevel >= LodCount || !C.Bounds.Center.IsFinite()
                    || !std::isfinite(C.Bounds.Radius) || C.Bounds.Radius < 0
                    || !std::isfinite(C.SelfError) || !std::isfinite(C.ParentError)
                    || C.SelfError < 0 || C.ParentError < C.SelfError
                    || (C.GroupId != KNanoMeshInvalidGroup && C.GroupId >= GroupCount)
                    || (C.GeneratingGroupId != KNanoMeshInvalidGroup && C.GeneratingGroupId >= GroupCount))
                    return Reject();
                Cursor += C.IndexCount;
            }
            if (Cursor != std::uint64_t(P.FirstIndex) + P.IndexCount) return Reject();
        }

        std::vector<FNanoClusterGroup> Groups(GroupCount);
		for (FNanoClusterGroup& Group : Groups)
		{
			std::uint32_t ReservedA = 0;
			std::uint32_t ReservedB = 0;
			if (!Reader.ReadU32(Group.FirstCluster) || !Reader.ReadU32(Group.ClusterCount)
				|| !Reader.ReadU32(Group.LodLevel)
				|| !NanoMeshCodecDetail::ReadSphere(Reader, Group.Bounds)
				|| !Reader.ReadF32(Group.MaxParentError) || !Reader.ReadU32(Group.FirstPart)
				|| !Reader.ReadU32(Group.PartCount) || !Reader.ReadU32(ReservedA)
				|| !Reader.ReadU32(ReservedB))
			{
				return Reject();
			}
			if (ReservedA != 0u || ReservedB != 0u || Group.PartCount > MaxGroupParts
                || !Group.ClusterCount || Group.ClusterCount > KNanoMeshMaxClustersPerGroupCeiling
                || Group.LodLevel >= LodCount
				|| static_cast<std::uint64_t>(Group.FirstCluster) + Group.ClusterCount
					> static_cast<std::uint64_t>(ClusterCount)
				|| (Group.PartCount > 0u
					&& (Group.FirstPart == KNanoMeshInvalidPart
						|| static_cast<std::uint64_t>(Group.FirstPart) + Group.PartCount
							> static_cast<std::uint64_t>(GroupPartCount))))
			{
				return Reject();
			}
		}

		std::vector<FNanoMeshGroupPart> Parts(GroupPartCount);
		for (FNanoMeshGroupPart& Part : Parts)
		{
			std::uint32_t Reserved = 0;
			if (!Reader.ReadU32(Part.PageIndex) || !Reader.ReadU32(Part.FirstClusterInPage)
				|| !Reader.ReadU32(Part.ClusterCount) || !Reader.ReadU32(Reserved))
			{
				return Reject();
			}
			if (Reserved != 0u || Part.ClusterCount == 0u || Part.PageIndex >= PageCount)
			{
				return Reject();
			}
		}

		std::vector<NanoMeshCodecDetail::FNanoMeshAuxStreamV3> AuxDescriptors(StreamCount);
		std::uint32_t                                          SeenTypes = 0;
		for (NanoMeshCodecDetail::FNanoMeshAuxStreamV3& Descriptor : AuxDescriptors)
		{
			std::uint32_t Header   = 0;
			std::uint32_t Reserved = 0;
			if (!Reader.ReadU32(Header) || !Reader.ReadU32(Reserved) || Reserved != 0u)
			{
				return Reject();
			}
			Descriptor.AttributeType = static_cast<ENanoAttributeType>(static_cast<std::uint8_t>(Header & 0xFFu));
			Descriptor.InterpolationType =
				static_cast<ENanoInterpolationType>(static_cast<std::uint8_t>((Header >> 8) & 0xFFu));
			Descriptor.ComponentCount = (Header >> 16) & 0xFFu;
			if (!NanoMeshCodecDetail::IsKnownAttributeType(Descriptor.AttributeType)
				|| !NanoMeshCodecDetail::IsKnownInterpolationType(Descriptor.InterpolationType)
				|| !NanoMeshCodecDetail::IsInterpolationCompatible(Descriptor.InterpolationType,
					Descriptor.ComponentCount)
				|| NanoMeshCodecDetail::IsBakedStreamV3(Descriptor.AttributeType, Descriptor.ComponentCount))
			{
				return Reject();
			}
			const std::uint32_t TypeBit = 1u << static_cast<unsigned>(Descriptor.AttributeType);
			if ((SeenTypes & TypeBit) != 0u)
			{
				return Reject();
			}
			SeenTypes |= TypeBit;
		}

		if (MetadataOnly)
        {
            Out.Pages = std::move(Pages);
            Out.Clusters = std::move(Clusters);
            Out.Groups = std::move(Groups);
            Out.GroupParts = std::move(Parts);
            Out.LodCount = LodCount;
            Out.TotalBounds = TotalBounds;
            Out.RootPageCount = RootPageCount;
            for (const auto& D : AuxDescriptors)
            {
                auto& S = Out.Attributes.emplace_back();
                S.AttributeType = D.AttributeType;
                S.InterpolationType = D.InterpolationType;
                S.ComponentCount = D.ComponentCount;
            }
            return true;
        }

        FNanoAttributeStream NormalStream;
		NormalStream.AttributeType     = ENanoAttributeType::Normal;
		NormalStream.InterpolationType = ENanoInterpolationType::NormalizedVec3;
		NormalStream.ComponentCount    = 3u;
		NormalStream.Data.reserve(static_cast<std::size_t>(VertexCount) * 3u);

		FNanoAttributeStream UvStream;
		UvStream.AttributeType     = ENanoAttributeType::UV0;
		UvStream.InterpolationType = ENanoInterpolationType::Linear;
		UvStream.ComponentCount    = 2u;
		UvStream.Data.reserve(static_cast<std::size_t>(VertexCount) * 2u);

		std::vector<FNanoAttributeStream> AuxStreams(AuxDescriptors.size());
		for (std::size_t Index = 0; Index < AuxDescriptors.size(); ++Index)
		{
			AuxStreams[Index].AttributeType     = AuxDescriptors[Index].AttributeType;
			AuxStreams[Index].InterpolationType = AuxDescriptors[Index].InterpolationType;
			AuxStreams[Index].ComponentCount    = AuxDescriptors[Index].ComponentCount;
			AuxStreams[Index].Data.reserve(static_cast<std::size_t>(VertexCount)
				* AuxDescriptors[Index].ComponentCount);
		}

		Out.Positions.reserve(VertexCount);
		Out.Indices.reserve(IndexCount);

		std::uint64_t ClusterCursor = 0;
		std::uint64_t IndexCursor   = 0;
		for (std::uint32_t Slot = 0; Slot < PageCount; ++Slot)
		{
			const FNanoMeshPageDesc& Page = Pages[Slot];
			if (Page.FirstCluster != ClusterCursor || IndexCursor + Page.IndexCount > IndexCount
                || ClusterCursor + Page.ClusterCount > ClusterCount)
			{
				return Reject();
			}
			const std::span<const std::byte> Block(
				Payload.data() + static_cast<std::ptrdiff_t>(Page.FileOffset),
				static_cast<std::size_t>(Page.DiskBytes));

			FNanoMeshPageData PageData;
			if (!DecodePage(Page, Block, PageData))
			{
				return Reject();
			}
			if (PageData.PageIndex != Slot || PageData.ClusterCount != Page.ClusterCount
				|| PageData.IndexCount != Page.IndexCount || PageData.VertexCount != Page.VertexCount
				|| PageData.Attributes.size() != AuxStreams.size())
			{
				return Reject();
			}
			// The page's own descriptor list must agree with the payload's stream table, or the flat-asset
			// reconstruction would append the wrong stream's data.
			for (std::size_t AuxIndex = 0; AuxIndex < AuxStreams.size(); ++AuxIndex)
			{
				const FNanoAttributeStream& PageStream = PageData.Attributes[AuxIndex];
				if (PageStream.AttributeType != AuxStreams[AuxIndex].AttributeType
					|| PageStream.InterpolationType != AuxStreams[AuxIndex].InterpolationType
					|| PageStream.ComponentCount != AuxStreams[AuxIndex].ComponentCount)
				{
					return Reject();
				}
			}

			const std::uint32_t VertexBase = static_cast<std::uint32_t>(Out.Positions.size());
			Out.Positions.insert(Out.Positions.end(), PageData.Positions.begin(), PageData.Positions.end());
			for (const FVec3& Normal : PageData.Normals)
			{
				NormalStream.Data.push_back(Normal.X);
				NormalStream.Data.push_back(Normal.Y);
				NormalStream.Data.push_back(Normal.Z);
			}
			for (const FVec2& Uv : PageData.UV0)
			{
				UvStream.Data.push_back(Uv.X);
				UvStream.Data.push_back(Uv.Y);
			}

			for (std::size_t AuxIndex = 0; AuxIndex < AuxStreams.size(); ++AuxIndex)
			{
				if (AuxIndex >= PageData.Attributes.size())
				{
					return Reject();
				}
				const FNanoAttributeStream& Source = PageData.Attributes[AuxIndex];
				if (Source.ComponentCount != AuxStreams[AuxIndex].ComponentCount)
				{
					return Reject();
				}
				AuxStreams[AuxIndex].Data.insert(AuxStreams[AuxIndex].Data.end(), Source.Data.begin(),
					Source.Data.end());
			}

			for (std::size_t ClusterSlot = 0; ClusterSlot < PageData.Clusters.size(); ++ClusterSlot)
			{
				const FNanoMeshPageCluster& PageCluster = PageData.Clusters[ClusterSlot];
				FNanoCluster&               Cluster     = Clusters[ClusterCursor + ClusterSlot];
				if (Cluster.IndexCount != PageCluster.IndexCount)
				{
					return Reject();
				}
				Cluster.FirstIndex   = static_cast<std::uint32_t>(IndexCursor + PageCluster.FirstIndex);
				Cluster.VertexOffset = 0; // the decoded asset is GLOBALLY addressed
				Cluster.PageIndex    = Slot;
				if (Cluster.PackedNormalCone == 0u)
				{
					Cluster.PackedNormalCone = NanoPackNormalCone(Cluster.NormalCone);
				}
			}

			for (const std::uint32_t LocalIndex : PageData.Indices)
			{
				if (LocalIndex >= PageData.Positions.size())
				{
					return Reject();
				}
				Out.Indices.push_back(VertexBase + LocalIndex);
			}
			IndexCursor += PageData.IndexCount;
			ClusterCursor += Page.ClusterCount;
			Out.Pages.push_back(Page);
            Out.Pages.back().FirstVertex = VertexBase;
            Out.Pages.back().FirstIndex = static_cast<std::uint32_t>(IndexCursor - Page.IndexCount);
		}

		if (ClusterCursor != ClusterCount || IndexCursor != IndexCount
			|| Out.Positions.size() != VertexCount)
		{
			return Reject();
		}
		Out.Clusters   = std::move(Clusters);
		Out.Groups     = std::move(Groups);
		Out.GroupParts = std::move(Parts);

		for (const std::uint32_t Index : Out.Indices)
		{
			if (static_cast<std::size_t>(Index) >= Out.Positions.size())
			{
				return Reject();
			}
		}

		Out.Attributes.push_back(std::move(NormalStream));
		Out.Attributes.push_back(std::move(UvStream));
		for (FNanoAttributeStream& Stream : AuxStreams)
		{
			if (Stream.Data.size() != Out.Positions.size() * static_cast<std::size_t>(Stream.ComponentCount))
			{
				return Reject();
			}
			Out.Attributes.push_back(std::move(Stream));
		}
		std::sort(Out.Attributes.begin(), Out.Attributes.end(),
			[](const FNanoAttributeStream& Left, const FNanoAttributeStream& Right)
			{
				return static_cast<std::uint8_t>(Left.AttributeType)
					< static_cast<std::uint8_t>(Right.AttributeType);
			});

		Out.Normals.resize(Out.Positions.size());
		Out.UV0.resize(Out.Positions.size());
		for (const FNanoAttributeStream& Stream : Out.Attributes)
		{
			if (Stream.AttributeType == ENanoAttributeType::Normal && Stream.ComponentCount == 3u)
			{
				std::memcpy(Out.Normals.data(), Stream.Data.data(), Stream.Data.size() * sizeof(float));
			}
			else if (Stream.AttributeType == ENanoAttributeType::UV0 && Stream.ComponentCount == 2u)
			{
				std::memcpy(Out.UV0.data(), Stream.Data.data(), Stream.Data.size() * sizeof(float));
			}
		}

		Out.LodCount      = LodCount;
		Out.TotalBounds   = TotalBounds;
		Out.RootPageCount = RootPageCount;
		return Out.IsValid();
	}

public:
    // Always compare the exact encoded bytes with their checked
    // directory entry before allocating the decoded page.
    [[nodiscard]] static bool DecodePage(const FNanoMeshPageDesc& D,
        std::span<const std::byte> Bytes, FNanoMeshPageData& Out)
    {
        Out = {};
        if (Bytes.size() != D.DiskBytes || D.PayloadVersion != KNanoMeshPayloadVersion
            || static_cast<std::uint32_t>(ComputeAssetHash64(Bytes.data(), Bytes.size())) != D.Checksum)
            return false;
        FNanoMeshPageData Page;
        if (!NanoMeshPageDecodeDetail::DecodeNanoMeshPageV3(Bytes, Page) || Page.PageIndex != D.PageIndex
            || Page.ClusterCount != D.ClusterCount || Page.IndexCount != D.IndexCount
            || Page.VertexCount != D.VertexCount) return false;
        Out = std::move(Page);
        return true;
    }

    [[nodiscard]] static bool DecodePageDirectory(std::span<const std::byte> Payload,
        std::vector<FNanoMeshPageDesc>& OutPages)
    {
        OutPages.clear();
        const auto Size = MetadataBytes(Payload);
        FNanoMeshAsset Metadata;
        if (!Size || Size > Payload.size()
            || !DecodeMetadata(Payload.first(static_cast<std::size_t>(Size)), Payload.size(), Metadata)) return false;
        OutPages = std::move(Metadata.Pages);
        return true;
    }

private:
    struct FPageQuantization
	{
		std::int32_t  Precision = 0;    ///< `2^Precision` grid steps per object-space unit.
		float         Scale     = 1.0f; ///< `2^Precision`.
		float         RcpScale  = 1.0f; ///< `2^-Precision`.
		std::int64_t  Min[3]    = { 0, 0, 0 };
		std::uint32_t Bits[3]   = { 1u, 1u, 1u };
	};

	/// @brief Quantizes one axis to the page grid. THE single quantizer: the planner, the writer and the
	///        reader must all agree bit for bit, so there is exactly one of these.
	[[nodiscard]] static std::int64_t QuantizeAxis(float Value, float Scale) noexcept
	{
		return static_cast<std::int64_t>(std::llround(
			static_cast<double>(Value) * static_cast<double>(Scale)));
	}

	[[nodiscard]] static std::int32_t InitialPrecision() noexcept
	{
		const auto Initial = static_cast<std::int32_t>(
			std::ceil(std::log2(1.0 / static_cast<double>(NanoMeshCodecDetail::KTargetPositionErrorMeters))));
		return std::clamp(Initial, 4, NanoMeshCodecDetail::KMaxPositionPrecision);
	}

	/// @brief Plans one page's quantization grid, with UE's automatic downgrade loop.
	///
	/// `NaniteEncode.cpp:1052-1080`: if the page's quantized extent does not fit the 21-bit ceiling, the scale
	/// is halved and the precision decremented, up to 100 times. The Maho difference is that the INITIAL
	/// precision comes from the caller's target reconstruction error (`KTargetPositionErrorMeters`) rather than
	/// UE's centimetre-grid heuristic -- see that constant's comment.
	[[nodiscard]] static bool PlanPageQuantization(std::span<const FVec3> Positions,
		std::int32_t Precision, FPageQuantization& Out) noexcept
	{
		if (Positions.empty())
		{
			return false;
		}
		const std::int64_t MaxQuantizedValue =
			static_cast<std::int64_t>((1u << KNanoMeshMaxPositionQuantizationBits) - 1u);

		for (int Iteration = 0; Iteration < NanoMeshCodecDetail::KMaxQuantizationDowngrades; ++Iteration)
		{
			const float Scale = std::exp2(static_cast<float>(Precision));
			if (!(Scale > 0.0f) || !std::isfinite(Scale))
			{
				return false;
			}
			std::int64_t IntMin[3] = { 0, 0, 0 };
			std::int64_t IntMax[3] = { 0, 0, 0 };
			bool         bFits     = true;
			bool         bFirst    = true;
			for (const FVec3& Position : Positions)
			{
				const float Coordinates[3] = { Position.X, Position.Y, Position.Z };
				for (int Axis = 0; Axis < 3; ++Axis)
				{
					if (!std::isfinite(Coordinates[Axis])
						|| std::fabs(Coordinates[Axis]) > NanoMeshCodecDetail::KMaxCoordinateValue)
					{
						return false;
					}
					const std::int64_t Quantized = QuantizeAxis(Coordinates[Axis], Scale);
					if (Quantized < -2147483648LL || Quantized > 2147483647LL)
					{
						bFits = false;
						break;
					}
					IntMin[Axis] = bFirst ? Quantized : (std::min)(IntMin[Axis], Quantized);
					IntMax[Axis] = bFirst ? Quantized : (std::max)(IntMax[Axis], Quantized);
				}
				if (!bFits)
				{
					break;
				}
				bFirst = false;
			}
			if (bFits)
			{
				for (int Axis = 0; Axis < 3; ++Axis)
				{
					const std::int64_t Extent = IntMax[Axis] - IntMin[Axis];
					if (Extent < 0 || Extent > MaxQuantizedValue)
					{
						bFits = false;
						break;
					}
				}
			}
			if (bFits)
			{
				Out.Precision = Precision;
				Out.Scale     = Scale;
				Out.RcpScale  = 1.0f / Scale;
				for (int Axis = 0; Axis < 3; ++Axis)
				{
					Out.Min[Axis]  = IntMin[Axis];
					const std::uint32_t Count = static_cast<std::uint32_t>(IntMax[Axis] - IntMin[Axis] + 1);
					Out.Bits[Axis] = (std::max)(1u, NanoMeshCodecDetail::CeilLogTwo(Count));
				}
				return true;
			}
			--Precision;
			if (Precision < NanoMeshCodecDetail::KAbsoluteMinPrecisionV3)
			{
				return false;
			}
		}
		return false;
	}

	/// @brief The bytes one page's vertex run occupies (`ceil(bits / 8)` per vertex, byte aligned).
	[[nodiscard]] static std::uint32_t VertexStrideBytesV3(const FPageQuantization& Quantization,
		std::uint32_t UvBitsU, std::uint32_t UvBitsV) noexcept
	{
		const std::uint32_t Bits = Quantization.Bits[0] + Quantization.Bits[1] + Quantization.Bits[2]
			+ 2u * NanoMeshCodecDetail::KNormalBitsV3 + UvBitsU + UvBitsV;
		return (Bits + 7u) / 8u;
	}

	/// @brief The `EncodeUVFloat` encoding of `0.0f` (the value an absent UV decodes to).
	[[nodiscard]] static std::uint32_t ZeroUvEncodedV3() noexcept
	{
		return NanoMeshCodecDetail::EncodeUVFloat(0.0f, NanoMeshCodecDetail::KUvMantissaBitsV3);
	}

	/// @brief Builds one page's self-contained geometry block (v3).
	[[nodiscard]] static bool BuildPageBlockV3(const FNanoMeshAsset& Asset, const FNanoMeshPageDesc& Page,
		std::int32_t Precision, const std::vector<std::uint32_t>& AuxStreamSlots, std::vector<std::byte>& OutBlock)
	{
		OutBlock.clear();
		if (Page.ClusterCount == 0u || Page.IndexCount == 0u)
		{
			return false;
		}
		const std::uint64_t PageEnd = static_cast<std::uint64_t>(Page.FirstCluster) + Page.ClusterCount;
		if (PageEnd > Asset.Clusters.size())
		{
			return false;
		}

		// ── 1) the page's PAGE-LOCAL vertex set: ascending unique GLOBAL ids (a total order) ────
		std::vector<std::uint32_t> Globals;
		Globals.reserve(static_cast<std::size_t>(Page.IndexCount));
		for (std::uint32_t Slot = Page.FirstCluster; Slot < PageEnd; ++Slot)
		{
			const FNanoCluster& Cluster = Asset.Clusters[Slot];
			for (std::uint32_t Corner = 0; Corner < Cluster.IndexCount; ++Corner)
			{
				Globals.push_back(Asset.Indices[Cluster.FirstIndex + Corner]);
			}
		}
		std::sort(Globals.begin(), Globals.end());
		Globals.erase(std::unique(Globals.begin(), Globals.end()), Globals.end());
		if (Globals.empty() || Globals.size() > KNanoMeshMaxPageVertices)
		{
			// A page may not exceed the 16-bit reference ceiling. The builder keeps pages far below it; a
			// hand-built asset that does not is refused instead of producing an undecodable payload.
			return false;
		}
		const auto LocalOf = [&Globals](std::uint32_t Global) -> std::uint32_t
		{
			return static_cast<std::uint32_t>(
				std::lower_bound(Globals.begin(), Globals.end(), Global) - Globals.begin());
		};

		std::vector<FVec3> Positions;
		Positions.reserve(Globals.size());
		for (const std::uint32_t Global : Globals)
		{
			Positions.push_back(Asset.Positions[Global]);
		}

		// ── 2) the quantization grid ───────────────────────────────────────────────────────────
		FPageQuantization Quantization;
		if (!PlanPageQuantization(Positions, Precision, Quantization) || Quantization.Precision != Precision)
		{
			return false;
		}

		// ── 3) normals and UVs, per page-local vertex ─────────────────────────────────────────
		const FNanoAttributeStream* NormalStream = Asset.FindAttribute(ENanoAttributeType::Normal);
		const FNanoAttributeStream* UvStream     = Asset.FindAttribute(ENanoAttributeType::UV0);
		const bool bHasNormal = (NormalStream != nullptr && NormalStream->ComponentCount == 3u);
		const bool bHasUv     = (UvStream != nullptr && UvStream->ComponentCount == 2u);

		std::vector<std::uint32_t> EncodedU(Globals.size(), 0u);
		std::vector<std::uint32_t> EncodedV(Globals.size(), 0u);
		std::uint32_t              UvMinU  = ZeroUvEncodedV3();
		std::uint32_t              UvMinV  = UvMinU;
		std::uint32_t              UvBitsU = 1u;
		std::uint32_t              UvBitsV = 1u;
		if (bHasUv)
		{
			std::uint32_t MaxU = 0u;
			std::uint32_t MaxV = 0u;
			for (std::size_t Local = 0; Local < Globals.size(); ++Local)
			{
				const std::size_t Base = static_cast<std::size_t>(Globals[Local]) * 2u;
				EncodedU[Local] = NanoMeshCodecDetail::EncodeUVFloat(UvStream->Data[Base + 0u],
					NanoMeshCodecDetail::KUvMantissaBitsV3);
				EncodedV[Local] = NanoMeshCodecDetail::EncodeUVFloat(UvStream->Data[Base + 1u],
					NanoMeshCodecDetail::KUvMantissaBitsV3);
				UvMinU          = (Local == 0u) ? EncodedU[Local] : (std::min)(UvMinU, EncodedU[Local]);
				UvMinV          = (Local == 0u) ? EncodedV[Local] : (std::min)(UvMinV, EncodedV[Local]);
				MaxU            = (std::max)(MaxU, EncodedU[Local]);
				MaxV            = (std::max)(MaxV, EncodedV[Local]);
			}
			UvBitsU = (std::max)(1u, NanoMeshCodecDetail::CeilLogTwo((MaxU - UvMinU) + 1u));
			UvBitsV = (std::max)(1u, NanoMeshCodecDetail::CeilLogTwo((MaxV - UvMinV) + 1u));
			UvBitsU = (std::min)(UvBitsU, NanoMeshCodecDetail::KUvBitsV3);
			UvBitsV = (std::min)(UvBitsV, NanoMeshCodecDetail::KUvBitsV3);
		}

		const std::uint32_t Stride = VertexStrideBytesV3(Quantization, UvBitsU, UvBitsV);

		// ── 4) the per-cluster vertex tables and their compressed index runs ──────────────────
		struct FClusterPlan
		{
			std::uint32_t             FirstVertexTableEntry = 0;
			std::uint32_t             VertexCount           = 0;
			std::uint32_t             TriangleCount         = 0;
			std::uint32_t             FirstIndex            = 0;
			std::uint32_t             IndexBits             = 0;
			std::uint32_t             FirstIndexByte        = 0;
			std::vector<std::uint16_t> Table;   ///< cluster-local -> page-local
			std::vector<std::byte>     Indices; ///< the zigzag-delta bit stream
		};
		std::vector<FClusterPlan> Plans(Page.ClusterCount);

		std::uint32_t TotalClusterVertices = 0;
		std::uint32_t TotalClusterIndices  = 0;
		for (std::uint32_t Slot = 0; Slot < Page.ClusterCount; ++Slot)
		{
			const FNanoCluster& Cluster = Asset.Clusters[Page.FirstCluster + Slot];
			FClusterPlan&       Plan    = Plans[Slot];
			Plan.FirstVertexTableEntry  = TotalClusterVertices;
			Plan.FirstIndex             = TotalClusterIndices;
			Plan.TriangleCount          = Cluster.IndexCount / 3u;

			// First-use order inside the cluster: deterministic, and it keeps nearby indices close so the
			// zigzag deltas stay small.
			std::vector<std::uint32_t> ClusterLocalOfPage(Globals.size(), 0xFFFFFFFFu);
			std::vector<std::uint32_t> ClusterLocalIndices;
			ClusterLocalIndices.reserve(static_cast<std::size_t>(Cluster.IndexCount));
			for (std::uint32_t Corner = 0; Corner < Cluster.IndexCount; ++Corner)
			{
				const std::uint32_t Global = Asset.Indices[Cluster.FirstIndex + Corner];
				const std::uint32_t PageLocal = LocalOf(Global);
				if (PageLocal >= Globals.size() || Globals[PageLocal] != Global)
				{
					return false; // an index that did not come from this page's own scan: a broken asset
				}
				if (ClusterLocalOfPage[PageLocal] == 0xFFFFFFFFu)
				{
					ClusterLocalOfPage[PageLocal] = static_cast<std::uint32_t>(Plan.Table.size());
					Plan.Table.push_back(static_cast<std::uint16_t>(PageLocal));
				}
				ClusterLocalIndices.push_back(ClusterLocalOfPage[PageLocal]);
			}
			Plan.VertexCount = static_cast<std::uint32_t>(Plan.Table.size());
			if (Plan.VertexCount == 0u || Plan.VertexCount > 0xFFFFu)
			{
				return false;
			}
			// UE uses 8 bits for a 128-vertex cluster; the general rule is `ceilLogTwo(V) + 1`, which gives
			// exactly 8 for 128 and leaves the delta room `ShortestWrap` needs: `[-2^(b-1), 2^(b-1))` has to
			// cover `[-(V-1), V-1]`.
			Plan.IndexBits = (std::min)(NanoMeshCodecDetail::CeilLogTwo(Plan.VertexCount) + 1u, 21u);

			NanoMeshCodecDetail::FBitWriter Writer;
			std::int32_t                   Previous = 0;
			for (const std::uint32_t ClusterLocal : ClusterLocalIndices)
			{
				const std::int32_t Current = static_cast<std::int32_t>(ClusterLocal);
				const std::int32_t Delta =
					NanoMeshCodecDetail::ShortestWrap(Current - Previous, Plan.IndexBits);
				Writer.Write(NanoMeshCodecDetail::EncodeZigZag(Delta), Plan.IndexBits);
				Previous = Current;
			}
			Writer.Align();
			Plan.Indices = Writer.Data();

			TotalClusterVertices += Plan.VertexCount;
			TotalClusterIndices += Cluster.IndexCount;
		}
		if (TotalClusterIndices != Page.IndexCount)
		{
			return false;
		}

		// ── 5) the header and the vertex / reference / cluster tables ─────────────────────────
		const std::uint64_t HeaderBytes  = NanoMeshCodecDetail::KPageBlockHeaderBytesV3;
		const std::uint64_t VertexBytes  = static_cast<std::uint64_t>(Globals.size()) * Stride;
		const std::uint64_t TableBytes   = static_cast<std::uint64_t>(TotalClusterVertices) * 2u;
		const std::uint64_t ClusterBytes = static_cast<std::uint64_t>(Page.ClusterCount)
			* NanoMeshCodecDetail::KPageClusterHeaderBytesV3;

		std::uint64_t IndexBytes = 0u;
		for (FClusterPlan& Plan : Plans)
		{
			Plan.FirstIndexByte = static_cast<std::uint32_t>(IndexBytes);
			IndexBytes += Plan.Indices.size();
		}

		OutBlock.reserve(static_cast<std::size_t>(
			HeaderBytes + VertexBytes + TableBytes + ClusterBytes + IndexBytes + 256u));

		FAssetBinaryWriter(OutBlock).WriteU32(NanoMeshCodecDetail::KNanoMeshPageBlockMagic);
		FAssetBinaryWriter(OutBlock).WriteU32(KNanoMeshPayloadVersion);
		FAssetBinaryWriter(OutBlock).WriteU32(Page.PageIndex);
		FAssetBinaryWriter(OutBlock).WriteU32(Page.ClusterCount);
		FAssetBinaryWriter(OutBlock).WriteU32(static_cast<std::uint32_t>(Globals.size()));
		FAssetBinaryWriter(OutBlock).WriteU32(Page.IndexCount);
		FAssetBinaryWriter(OutBlock).WriteU32(static_cast<std::uint32_t>(Quantization.Precision));
		FAssetBinaryWriter(OutBlock).WriteU32(TotalClusterVertices);
		for (int Axis = 0; Axis < 3; ++Axis)
		{
			FAssetBinaryWriter(OutBlock).WriteU32(static_cast<std::uint32_t>(Quantization.Min[Axis]));
		}
		for (int Axis = 0; Axis < 3; ++Axis)
		{
			FAssetBinaryWriter(OutBlock).WriteU32(Quantization.Bits[Axis]);
		}
		FAssetBinaryWriter(OutBlock).WriteU32(UvBitsU);
		FAssetBinaryWriter(OutBlock).WriteU32(UvBitsV);
		FAssetBinaryWriter(OutBlock).WriteU32(Stride);
		FAssetBinaryWriter(OutBlock).WriteU32(static_cast<std::uint32_t>(AuxStreamSlots.size()));
		FAssetBinaryWriter(OutBlock).WriteU32(UvMinU);
		FAssetBinaryWriter(OutBlock).WriteU32(UvMinV);
		for (int Reserved = 0; Reserved < 4; ++Reserved)
		{
			FAssetBinaryWriter(OutBlock).WriteU32(0u);
		}

		// The page's OWN auxiliary stream descriptors: this is what makes a page block SELF-CONTAINED, i.e.
		// installable from the range bytes alone with no payload-level table in hand (`DecodeSinglePageV3`).
		for (const std::uint32_t StreamSlot : AuxStreamSlots)
		{
			const FNanoAttributeStream& Stream = Asset.Attributes[StreamSlot];
			FAssetBinaryWriter(OutBlock).WriteU32(static_cast<std::uint32_t>(static_cast<std::uint8_t>(Stream.AttributeType))
					| (static_cast<std::uint32_t>(static_cast<std::uint8_t>(Stream.InterpolationType)) << 8)
					| (Stream.ComponentCount << 16));
			FAssetBinaryWriter(OutBlock).WriteU32(0u);
		}

		// ── 6) the bit-packed vertex runs ─────────────────────────────────────────────────────
		{
			NanoMeshCodecDetail::FBitWriter Writer;
			Writer.Data().reserve(static_cast<std::size_t>(VertexBytes));
			for (std::size_t Local = 0; Local < Globals.size(); ++Local)
			{
				const std::uint32_t Global     = Globals[Local];
				const FVec3&        Position   = Asset.Positions[Global];
				const float         Coordinates[3] = { Position.X, Position.Y, Position.Z };
				for (int Axis = 0; Axis < 3; ++Axis)
				{
					const std::int64_t Quantized = QuantizeAxis(Coordinates[Axis], Quantization.Scale);
					const std::int64_t Delta     = Quantized - Quantization.Min[Axis];
					if (Delta < 0 || (Quantization.Bits[Axis] < 32u
										 && Delta >= (1LL << Quantization.Bits[Axis])))
					{
						return false; // the grid plan and the quantizer disagree: a bug, never a silent wrap
					}
					Writer.Write(static_cast<std::uint32_t>(Delta), Quantization.Bits[Axis]);
				}

				FVec3 Normal{ 0.0f, 0.0f, 1.0f };
				if (bHasNormal)
				{
					const std::size_t Base = static_cast<std::size_t>(Global) * 3u;
					Normal = FVec3{ NormalStream->Data[Base + 0u], NormalStream->Data[Base + 1u],
						NormalStream->Data[Base + 2u] };
				}
				const std::uint32_t NormalBits = NanoOctahedralEncode12(Normal);
				Writer.Write(NormalBits & 0xFFFu, NanoMeshCodecDetail::KNormalBitsV3);
				Writer.Write((NormalBits >> 12) & 0xFFFu, NanoMeshCodecDetail::KNormalBitsV3);

				Writer.Write(EncodedU[Local] - UvMinU, UvBitsU);
				Writer.Write(EncodedV[Local] - UvMinV, UvBitsV);
				Writer.Align();
			}
			Writer.Align();
			if (Writer.Data().size() != VertexBytes)
			{
				return false;
			}
			NanoMeshCodecDetail::AppendRaw(OutBlock, Writer.Data().data(), Writer.Data().size());
		}

		// ── 7) the per-cluster 16-bit page-local vertex reference tables ──────────────────────
		for (const FClusterPlan& Plan : Plans)
		{
			for (const std::uint16_t Reference : Plan.Table)
			{
				NanoMeshCodecDetail::AppendU16(OutBlock, Reference);
			}
		}

		// ── 8) the per-cluster headers ────────────────────────────────────────────────────────
		for (std::uint32_t Slot = 0; Slot < Page.ClusterCount; ++Slot)
		{
			const FClusterPlan& Plan = Plans[Slot];
			FAssetBinaryWriter(OutBlock).WriteU32(Slot);
			FAssetBinaryWriter(OutBlock).WriteU32(Plan.FirstVertexTableEntry);
			FAssetBinaryWriter(OutBlock).WriteU32(Plan.VertexCount);
			FAssetBinaryWriter(OutBlock).WriteU32(Plan.TriangleCount);
			FAssetBinaryWriter(OutBlock).WriteU32(Plan.FirstIndexByte);
			FAssetBinaryWriter(OutBlock).WriteU32(Plan.IndexBits);
			FAssetBinaryWriter(OutBlock).WriteU32(Plan.FirstIndex);
			FAssetBinaryWriter(OutBlock).WriteU32(0u);
		}

		// ── 9) the per-cluster index bit streams ──────────────────────────────────────────────
		for (const FClusterPlan& Plan : Plans)
		{
			NanoMeshCodecDetail::AppendRaw(OutBlock, Plan.Indices.data(), Plan.Indices.size());
		}

		// ── 10) the auxiliary stream blocks (16-bit quantized, per page) ──────────────────────
		for (const std::uint32_t StreamSlot : AuxStreamSlots)
		{
			const FNanoAttributeStream& Stream = Asset.Attributes[StreamSlot];
			const std::uint32_t         Count  = Stream.ComponentCount;
			if (Count == 0u || Count > KNanoMeshMaxAttributeComponents)
			{
				return false;
			}
			float Min[KNanoMeshMaxAttributeComponents]   = { 0.0f, 0.0f, 0.0f, 0.0f };
			float Scale[KNanoMeshMaxAttributeComponents] = { 0.0f, 0.0f, 0.0f, 0.0f };
			for (std::uint32_t Component = 0; Component < Count; ++Component)
			{
				float Low    = 0.0f;
				float High   = 0.0f;
				bool  bFirst = true;
				for (std::size_t Local = 0; Local < Globals.size(); ++Local)
				{
					const float Value =
						Stream.Data[static_cast<std::size_t>(Globals[Local]) * Count + Component];
					if (!std::isfinite(Value))
					{
						return false;
					}
					Low    = bFirst ? Value : (std::min)(Low, Value);
					High   = bFirst ? Value : (std::max)(High, Value);
					bFirst = false;
				}
				const float Range = High - Low;
				if (!(Range > 0.0f))
				{
					Min[Component]   = Low;
					Scale[Component] = 0.0f;
				}
				else if (Stream.InterpolationType == ENanoInterpolationType::DiscreteDominant
					&& Range <= 65535.0f)
				{
					// A discrete id must round-trip EXACTLY: an integer range is stored as `value - min`.
					Min[Component]   = std::floor(Low);
					Scale[Component] = 1.0f;
				}
				else
				{
					Min[Component]   = Low;
					Scale[Component] = Range / 65535.0f;
				}
			}
			for (std::uint32_t Component = 0; Component < Count; ++Component)
			{
				FAssetBinaryWriter(OutBlock).WriteF32(Min[Component]);
				FAssetBinaryWriter(OutBlock).WriteF32(Scale[Component]);
			}
			for (std::size_t Local = 0; Local < Globals.size(); ++Local)
			{
				for (std::uint32_t Component = 0; Component < Count; ++Component)
				{
					const float Value =
						Stream.Data[static_cast<std::size_t>(Globals[Local]) * Count + Component];
					std::uint32_t Quantized = 0u;
					if (Scale[Component] > 0.0f)
					{
						const double Scaled = (static_cast<double>(Value)
												  - static_cast<double>(Min[Component]))
							/ static_cast<double>(Scale[Component]);
						const double Clamped = (Scaled < 0.0) ? 0.0 : ((Scaled > 65535.0) ? 65535.0 : Scaled);
						Quantized            = static_cast<std::uint32_t>(Clamped + 0.5);
					}
					NanoMeshCodecDetail::AppendU16(OutBlock, static_cast<std::uint16_t>(Quantized));
				}
			}
		}
		return true;
	}

	/// @brief The exact number of bytes one decoded page needs on the GPU (its vertex block + references).
	[[nodiscard]] static std::uint64_t EstimateGpuBytesV3(std::span<const std::byte> Block) noexcept
	{
		if (Block.size() < NanoMeshCodecDetail::KPageBlockHeaderBytesV3)
		{
			return 0u;
		}
		std::uint32_t VertexCount          = 0u;
		std::uint32_t TotalClusterVertices = 0u;
		if (!NanoMeshCodecDetail::ReadU32At(Block, 16u, VertexCount)
			|| !NanoMeshCodecDetail::ReadU32At(Block, 28u, TotalClusterVertices))
		{
			return 0u;
		}
		// The installed layout is the GPUDriven streaming vertex format (8 B position + 4 B octahedral
		// normal + 4 B UV == 16 B per vertex) plus the 16-bit reference tables.
		return static_cast<std::uint64_t>(VertexCount) * 16u
			+ static_cast<std::uint64_t>(TotalClusterVertices) * 2u;
	}

	/// @brief Fills `OutParts` with one part per group when the asset carries no part table.
	///
	/// The single-part form is the group-aligned page layout (a group's children then live entirely on one
	/// page), which is what a default build produces. A group that straddles pages gets REAL multi-part records
	/// only when the builder emitted them, so this synthesis can never silently "fix" a broken layout.
	///
	/// `OutPartCounts` receives the synthesized part count PER GROUP (aligned with `Asset.Groups`), which is
	/// what lets the encoder publish a consistent `FNanoClusterGroup::FirstPart` / `PartCount` even for an asset
	/// that never had a part table.
	[[nodiscard]] static bool BuildDefaultGroupParts(const FNanoMeshAsset& Asset,
		const std::vector<FNanoMeshPageDesc>& Pages, std::vector<FNanoMeshGroupPart>& OutParts,
		std::vector<std::uint32_t>& OutPartCounts)
	{
		OutParts.clear();
		OutPartCounts.clear();
		OutParts.reserve(Asset.Groups.size());
		OutPartCounts.reserve(Asset.Groups.size());
		for (const FNanoClusterGroup& Group : Asset.Groups)
		{
			std::uint32_t Parts = 0;
			for (const FNanoMeshPageDesc& Page : Pages)
			{
				const std::uint64_t PageBegin  = Page.FirstCluster;
				const std::uint64_t PageEnd    = static_cast<std::uint64_t>(Page.FirstCluster) + Page.ClusterCount;
				const std::uint64_t GroupBegin = Group.FirstCluster;
				const std::uint64_t GroupEnd   = static_cast<std::uint64_t>(Group.FirstCluster) + Group.ClusterCount;
				const std::uint64_t OverlapBegin = (std::max)(PageBegin, GroupBegin);
				const std::uint64_t OverlapEnd   = (std::min)(PageEnd, GroupEnd);
				if (OverlapEnd <= OverlapBegin)
				{
					continue;
				}
				FNanoMeshGroupPart Part;
				Part.PageIndex          = Page.PageIndex;
				Part.FirstClusterInPage = static_cast<std::uint32_t>(OverlapBegin - PageBegin);
				Part.ClusterCount       = static_cast<std::uint32_t>(OverlapEnd - OverlapBegin);
				OutParts.push_back(Part);
				++Parts;
				if (Parts > KNanoMeshMaxGroupParts)
				{
					return false;
				}
			}
			if (Parts == 0u)
			{
				return false; // a group that lives on no page is a broken layout: refuse instead of guessing
			}
			OutPartCounts.push_back(Parts);
		}
		// Root-only assets have no replacement groups and need no parts.
		// A present group with no parts was rejected inside the loop.
		return true;
	}
};

static_assert(NanoMeshCodecDetail::KNanoMeshPageVersionV3 == FNanoMeshCodec::KNanoMeshPayloadVersion);
} // namespace Maho
