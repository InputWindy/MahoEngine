// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Implementation of Material IR reflection and Archive JSON/MARC codecs.

#include "MaterialCodec.h"

#include <Archive/IArchive.h>
#include <Reflect/IReflect.h>

#include <algorithm>
#include <cstddef>
#include <span>
#include <utility>
#include <vector>

namespace Maho::MaterialDetail
{

namespace
{

[[nodiscard]] EArchiveFormatType ToArchiveFormat(EMaterialCodecFormat Format) noexcept
{
	return (Format == EMaterialCodecFormat::Binary)
		? EArchiveFormatType::Binary
		: EArchiveFormatType::Json;
}

} // namespace

bool FMaterialCodec::RegisterReflectionTypes(IReflectRegistry& Reflect) noexcept
{
	const std::size_t First = Registrations.size();
	try
	{
		if (PublishTypes(Reflect)) return true;
	}
	catch (...) {} // Keep the lease while discarding provider exceptions.

	// A failed Initialize must not remove entries published earlier by Startup.
	// Unconfirmed entries stay tracked for teardown or another rollback attempt.
	RevokeTypes(Reflect, First);
	return false;
}

bool FMaterialCodec::PublishTypes(IReflectRegistry& Reflect)
{
	auto Track = [this, &Reflect](const void* TypeId, auto&& Build) -> bool
	{
		if (Reflect.HasType(TypeId))
		{
			return true;
		}
		FReflectTypeDesc Desc = Build();
		const bool bHasArrayOps = std::any_of(Desc.Fields.begin(), Desc.Fields.end(),
			[](const FReflectFieldDesc& Field) { return Field.FieldType == EReflectFieldType::Array; });
		// Allocate tracking storage before exposing any callback. A throwing
		// registry may have published the entry before reporting the error.
		Registrations.push_back({ TypeId, bHasArrayOps });
		if (!Reflect.RegisterType(std::move(Desc)))
		{
			Registrations.pop_back(); // Explicit rejection did not transfer ownership.
			return false;
		}
		return true;
	};

	const std::vector<FReflectEnumEntry> BlendEntries = {
		{ "Opaque",             static_cast<std::int64_t>(EMaterialBlendModeType::Opaque) },
		{ "Masked",             static_cast<std::int64_t>(EMaterialBlendModeType::Masked) },
		{ "Translucent",        static_cast<std::int64_t>(EMaterialBlendModeType::Translucent) },
		{ "Additive",           static_cast<std::int64_t>(EMaterialBlendModeType::Additive) },
		{ "PremultipliedAlpha", static_cast<std::int64_t>(EMaterialBlendModeType::PremultipliedAlpha) },
	};

	const std::vector<FReflectEnumEntry> ParamTypeEntries = {
		{ "Float",          static_cast<std::int64_t>(EMaterialParamType::Float) },
		{ "Float2",         static_cast<std::int64_t>(EMaterialParamType::Float2) },
		{ "Float3",         static_cast<std::int64_t>(EMaterialParamType::Float3) },
		{ "Float4",         static_cast<std::int64_t>(EMaterialParamType::Float4) },
		{ "Int",            static_cast<std::int64_t>(EMaterialParamType::Int) },
		{ "Bool",           static_cast<std::int64_t>(EMaterialParamType::Bool) },
		{ "Mat4",           static_cast<std::int64_t>(EMaterialParamType::Mat4) },
		{ "Texture2D",      static_cast<std::int64_t>(EMaterialParamType::Texture2D) },
		{ "TextureCube",    static_cast<std::int64_t>(EMaterialParamType::TextureCube) },
		{ "Texture2DArray", static_cast<std::int64_t>(EMaterialParamType::Texture2DArray) },
		{ "VirtualTexture", static_cast<std::int64_t>(EMaterialParamType::VirtualTexture) },
	};

	const std::vector<FReflectEnumEntry> ParamSpaceEntries = {
		{ "Uniform",      static_cast<std::int64_t>(EMaterialParamSpaceType::Uniform) },
		{ "StaticSwitch", static_cast<std::int64_t>(EMaterialParamSpaceType::StaticSwitch) },
		{ "CustomData",   static_cast<std::int64_t>(EMaterialParamSpaceType::CustomData) },
	};

	bool bOk = true;
	bOk = bOk && Track(TypeToken<FMaterialParamDesc>(), [&]()
	{
		return TReflectTypeBuilder<FMaterialParamDesc>("FMaterialParamDesc", 1)
			.Field("Name", &FMaterialParamDesc::Name)
			.FieldEnum("Type", &FMaterialParamDesc::Type, ParamTypeEntries)
			.FieldEnum("SpaceType", &FMaterialParamDesc::SpaceType, ParamSpaceEntries)
			.FieldVec4("DefaultFloat4", &FMaterialParamDesc::DefaultFloat4)
			.FieldVec4("DefaultMatCol0", &FMaterialParamDesc::DefaultMatCol0)
			.FieldVec4("DefaultMatCol1", &FMaterialParamDesc::DefaultMatCol1)
			.FieldVec4("DefaultMatCol2", &FMaterialParamDesc::DefaultMatCol2)
			.FieldVec4("DefaultMatCol3", &FMaterialParamDesc::DefaultMatCol3)
			.Field("DefaultInt", &FMaterialParamDesc::DefaultInt)
			.Field("DefaultBool", &FMaterialParamDesc::DefaultBool)
			.FieldGuid("DefaultTextureGuid", &FMaterialParamDesc::DefaultTextureGuid)
			.Field("DefaultTextureSlot", &FMaterialParamDesc::DefaultTextureSlot)
			.Field("MinValue", &FMaterialParamDesc::MinValue)
			.Field("MaxValue", &FMaterialParamDesc::MaxValue)
			.Field("UiGroup", &FMaterialParamDesc::UiGroup)
			.Field("bDeprecated", &FMaterialParamDesc::bDeprecated)
			.GetDesc();
	});

	bOk = bOk && Track(TypeToken<FMaterialCodeBlock>(), []()
	{
		return TReflectTypeBuilder<FMaterialCodeBlock>("FMaterialCodeBlock", 1)
			.Field("Name", &FMaterialCodeBlock::Name)
			.Field("Code", &FMaterialCodeBlock::Code)
			.GetDesc();
	});

	bOk = bOk && Track(TypeToken<FMaterialDependencyRef>(), []()
	{
		return TReflectTypeBuilder<FMaterialDependencyRef>("FMaterialDependencyRef", 1)
			.Field("Kind", &FMaterialDependencyRef::Kind)
			.Field("Name", &FMaterialDependencyRef::Name)
			.FieldGuid("Guid", &FMaterialDependencyRef::Guid)
			.GetDesc();
	});

	bOk = bOk && Track(TypeToken<FMaterialExtensionEntry>(), []()
	{
		return TReflectTypeBuilder<FMaterialExtensionEntry>("FMaterialExtensionEntry", 1)
			.Field("Key", &FMaterialExtensionEntry::Key)
			.Field("Value", &FMaterialExtensionEntry::Value)
			.GetDesc();
	});

	bOk = bOk && Track(TypeToken<FMaterialAsset>(), [&]()
	{
		return TReflectTypeBuilder<FMaterialAsset>("FMaterialAsset", KMaterialAssetVersion)
			.Field("Name", &FMaterialAsset::Name)
			.FieldGuid("Guid", &FMaterialAsset::Guid)
			.Field("Version", &FMaterialAsset::Version)
			.Field("Domain", &FMaterialAsset::Domain)
			.Field("ShadingModel", &FMaterialAsset::ShadingModel)
			.FieldEnum("BlendMode", &FMaterialAsset::BlendMode, BlendEntries)
			.Field("CullMode", &FMaterialAsset::CullMode)
			.Field("bTwoSided", &FMaterialAsset::bTwoSided)
			.Field("bDepthTest", &FMaterialAsset::bDepthTest)
			.Field("bDepthWrite", &FMaterialAsset::bDepthWrite)
			.Field("AlphaClipValue", &FMaterialAsset::AlphaClipValue)
			.Field("bCastShadow", &FMaterialAsset::bCastShadow)
			.Field("bReceiveShadow", &FMaterialAsset::bReceiveShadow)
			.Field("UsageTags", &FMaterialAsset::UsageTags)
			.Field("Params", &FMaterialAsset::Params)
			.Field("CodeBlocks", &FMaterialAsset::CodeBlocks)
			.Field("Dependencies", &FMaterialAsset::Dependencies)
			.Field("Extensions", &FMaterialAsset::Extensions)
			.GetDesc();
	});

	bOk = bOk && Track(TypeToken<FMaterialScalarOverride>(), []()
	{
		return TReflectTypeBuilder<FMaterialScalarOverride>("FMaterialScalarOverride", 1)
			.Field("Name", &FMaterialScalarOverride::Name)
			.Field("Value", &FMaterialScalarOverride::Value)
			.GetDesc();
	});

	bOk = bOk && Track(TypeToken<FMaterialVectorOverride>(), []()
	{
		return TReflectTypeBuilder<FMaterialVectorOverride>("FMaterialVectorOverride", 1)
			.Field("Name", &FMaterialVectorOverride::Name)
			.FieldVec4("Value", &FMaterialVectorOverride::Value)
			.GetDesc();
	});

	bOk = bOk && Track(TypeToken<FMaterialIntOverride>(), []()
	{
		return TReflectTypeBuilder<FMaterialIntOverride>("FMaterialIntOverride", 1)
			.Field("Name", &FMaterialIntOverride::Name)
			.Field("Value", &FMaterialIntOverride::Value)
			.GetDesc();
	});

	bOk = bOk && Track(TypeToken<FMaterialBoolOverride>(), []()
	{
		return TReflectTypeBuilder<FMaterialBoolOverride>("FMaterialBoolOverride", 1)
			.Field("Name", &FMaterialBoolOverride::Name)
			.Field("Value", &FMaterialBoolOverride::Value)
			.GetDesc();
	});

	bOk = bOk && Track(TypeToken<FMaterialTextureOverride>(), []()
	{
		return TReflectTypeBuilder<FMaterialTextureOverride>("FMaterialTextureOverride", 1)
			.Field("Name", &FMaterialTextureOverride::Name)
			.FieldGuid("TextureGuid", &FMaterialTextureOverride::TextureGuid)
			.Field("PackedRef", &FMaterialTextureOverride::PackedRef)
			.GetDesc();
	});

	bOk = bOk && Track(TypeToken<FMaterialMatrixOverride>(), []()
	{
		return TReflectTypeBuilder<FMaterialMatrixOverride>("FMaterialMatrixOverride", 1)
			.Field("Name", &FMaterialMatrixOverride::Name)
			.FieldVec4("Col0", &FMaterialMatrixOverride::Col0)
			.FieldVec4("Col1", &FMaterialMatrixOverride::Col1)
			.FieldVec4("Col2", &FMaterialMatrixOverride::Col2)
			.FieldVec4("Col3", &FMaterialMatrixOverride::Col3)
			.GetDesc();
	});

	bOk = bOk && Track(TypeToken<FMaterialInstanceAsset>(), []()
	{
		return TReflectTypeBuilder<FMaterialInstanceAsset>("FMaterialInstanceAsset", KMaterialAssetVersion)
			.Field("Name", &FMaterialInstanceAsset::Name)
			.FieldGuid("Guid", &FMaterialInstanceAsset::Guid)
			.Field("Version", &FMaterialInstanceAsset::Version)
			.FieldGuid("ParentMaterialGuid", &FMaterialInstanceAsset::ParentMaterialGuid)
			.FieldGuid("ParentInstanceGuid", &FMaterialInstanceAsset::ParentInstanceGuid)
			.Field("Scalars", &FMaterialInstanceAsset::Scalars)
			.Field("Vectors", &FMaterialInstanceAsset::Vectors)
			.Field("Ints", &FMaterialInstanceAsset::Ints)
			.Field("Bools", &FMaterialInstanceAsset::Bools)
			.Field("Textures", &FMaterialInstanceAsset::Textures)
			.Field("Matrices", &FMaterialInstanceAsset::Matrices)
			.FieldVec4("CustomData0", &FMaterialInstanceAsset::CustomData0)
			.FieldVec4("CustomData1", &FMaterialInstanceAsset::CustomData1)
			.FieldVec4("CustomData2", &FMaterialInstanceAsset::CustomData2)
			.FieldVec4("CustomData3", &FMaterialInstanceAsset::CustomData3)
			.GetDesc();
	});

	bOk = bOk && Track(TypeToken<FMaterialPsoStencilDesc>(), []()
	{
		return TReflectTypeBuilder<FMaterialPsoStencilDesc>("FMaterialPsoStencilDesc", KMaterialPsoCollectionVersion)
			.Field("FailOp", &FMaterialPsoStencilDesc::FailOp)
			.Field("PassOp", &FMaterialPsoStencilDesc::PassOp)
			.Field("DepthFailOp", &FMaterialPsoStencilDesc::DepthFailOp)
			.Field("CompareOp", &FMaterialPsoStencilDesc::CompareOp)
			.Field("CompareMask", &FMaterialPsoStencilDesc::CompareMask)
			.Field("WriteMask", &FMaterialPsoStencilDesc::WriteMask)
			.GetDesc();
	});

	bOk = bOk && Track(TypeToken<FMaterialPsoTargetDesc>(), []()
	{
		return TReflectTypeBuilder<FMaterialPsoTargetDesc>("FMaterialPsoTargetDesc", KMaterialPsoCollectionVersion)
			.Field("ColorFormats", &FMaterialPsoTargetDesc::ColorFormats)
			.Field("ColorBlendModes", &FMaterialPsoTargetDesc::ColorBlendModes)
			.Field("bUsePerAttachmentBlend", &FMaterialPsoTargetDesc::bUsePerAttachmentBlend)
			.Field("DepthFormat", &FMaterialPsoTargetDesc::DepthFormat)
			.Field("bOverrideDepth", &FMaterialPsoTargetDesc::bOverrideDepth)
			.Field("bDepthTest", &FMaterialPsoTargetDesc::bDepthTest)
			.Field("bDepthWrite", &FMaterialPsoTargetDesc::bDepthWrite)
			.Field("DepthCompareOp", &FMaterialPsoTargetDesc::DepthCompareOp)
			.Field("bStencilTest", &FMaterialPsoTargetDesc::bStencilTest)
			.Field("StencilFront", &FMaterialPsoTargetDesc::StencilFront)
			.Field("StencilBack", &FMaterialPsoTargetDesc::StencilBack)
			.Field("bOverrideCull", &FMaterialPsoTargetDesc::bOverrideCull)
			.Field("CullMode", &FMaterialPsoTargetDesc::CullMode)
			.Field("FrontFace", &FMaterialPsoTargetDesc::FrontFace)
			.Field("bOverrideBlend", &FMaterialPsoTargetDesc::bOverrideBlend)
			.Field("BlendMode", &FMaterialPsoTargetDesc::BlendMode)
			.Field("Topology", &FMaterialPsoTargetDesc::Topology)
			.Field("PolygonMode", &FMaterialPsoTargetDesc::PolygonMode)
			.Field("bDepthClamp", &FMaterialPsoTargetDesc::bDepthClamp)
			.Field("bDepthBias", &FMaterialPsoTargetDesc::bDepthBias)
			.Field("DepthBiasConstant", &FMaterialPsoTargetDesc::DepthBiasConstant)
			.Field("DepthBiasSlope", &FMaterialPsoTargetDesc::DepthBiasSlope)
			.Field("SampleCount", &FMaterialPsoTargetDesc::SampleCount)
			.GetDesc();
	});

	bOk = bOk && Track(TypeToken<FMaterialPsoRecipe>(), []()
	{
		return TReflectTypeBuilder<FMaterialPsoRecipe>("FMaterialPsoRecipe", KMaterialPsoCollectionVersion)
			.FieldGuid("MaterialGuid", &FMaterialPsoRecipe::MaterialGuid)
			.FieldGuid("MaterialIrHash", &FMaterialPsoRecipe::MaterialIrHash)
			.Field("MaterialName", &FMaterialPsoRecipe::MaterialName)
			.Field("VertexFactoryName", &FMaterialPsoRecipe::VertexFactoryName)
			.Field("PassName", &FMaterialPsoRecipe::PassName)
			.Field("StaticSwitches", &FMaterialPsoRecipe::StaticSwitches)
			.Field("bCompute", &FMaterialPsoRecipe::bCompute)
			.Field("TargetDesc", &FMaterialPsoRecipe::TargetDesc)
			.GetDesc();
	});

	bOk = bOk && Track(TypeToken<FMaterialPsoCollection>(), []()
	{
		return TReflectTypeBuilder<FMaterialPsoCollection>("FMaterialPsoCollection", KMaterialPsoCollectionVersion)
			.Field("Version", &FMaterialPsoCollection::Version)
			.Field("Name", &FMaterialPsoCollection::Name)
			.Field("Recipes", &FMaterialPsoCollection::Recipes)
			.GetDesc();
	});

	return bOk;
}

bool FMaterialCodec::RevokeTypes(IReflectRegistry& Reflect, std::size_t First) noexcept
{
	for (std::size_t I = Registrations.size(); I > First; --I)
	{
		const void* TypeId = Registrations[I - 1].TypeId;
		bool Removed = false;
		try { Removed = Reflect.UnregisterType(TypeId); }
		catch (...) {}
		if (!Removed)
		{
			// A failed insertion or a throw after removal can leave no entry.
			try { Removed = !Reflect.HasType(TypeId); }
			catch (...) {}
		}
		if (Removed)
			Registrations.erase(Registrations.begin() + static_cast<std::ptrdiff_t>(I - 1));
	}
	return Registrations.size() == First;
}

bool FMaterialCodec::UnregisterReflectionTypes(IReflectRegistry& Reflect) noexcept
{
	return RevokeTypes(Reflect, 0);
}

bool FMaterialCodec::HasRegisteredArrayOps() const noexcept
{
	return std::any_of(Registrations.begin(), Registrations.end(),
		[](const FRegistration& Entry) { return Entry.bHasArrayOps; });
}

bool FMaterialCodec::SerializeMaterial(const FServiceRegistry& Services, const FMaterialAsset& Asset,
	EMaterialCodecFormat Format, std::vector<std::byte>& OutBytes) const
{
	auto Archive = GetArchiveService(Services);
	if (!Archive)
	{
		OutBytes.clear();
		return false;
	}
	return Archive->Serialize(Asset, ToArchiveFormat(Format), OutBytes).bSucceeded;
}

bool FMaterialCodec::DeserializeMaterial(const FServiceRegistry& Services, FMaterialAsset& OutAsset,
	EMaterialCodecFormat Format, std::span<const std::byte> Bytes) const
{
	auto Archive = GetArchiveService(Services);
	if (!Archive)
	{
		return false;
	}
	FMaterialAsset Temp{};
	if (!Archive->Deserialize(Temp, ToArchiveFormat(Format), Bytes).bSucceeded)
	{
		return false;
	}
	OutAsset = std::move(Temp);
	return true;
}

bool FMaterialCodec::SerializeInstance(const FServiceRegistry& Services,
	const FMaterialInstanceAsset& Asset, EMaterialCodecFormat Format,
	std::vector<std::byte>& OutBytes) const
{
	auto Archive = GetArchiveService(Services);
	if (!Archive)
	{
		OutBytes.clear();
		return false;
	}
	return Archive->Serialize(Asset, ToArchiveFormat(Format), OutBytes).bSucceeded;
}

bool FMaterialCodec::DeserializeInstance(const FServiceRegistry& Services,
	FMaterialInstanceAsset& OutAsset, EMaterialCodecFormat Format,
	std::span<const std::byte> Bytes) const
{
	auto Archive = GetArchiveService(Services);
	if (!Archive)
	{
		return false;
	}
	FMaterialInstanceAsset Temp{};
	if (!Archive->Deserialize(Temp, ToArchiveFormat(Format), Bytes).bSucceeded)
	{
		return false;
	}
	OutAsset = std::move(Temp);
	return true;
}

bool FMaterialCodec::SerializePsoCollection(const FServiceRegistry& Services,
	const FMaterialPsoCollection& Collection, EMaterialCodecFormat Format,
	std::vector<std::byte>& OutBytes) const
{
	auto Archive = GetArchiveService(Services);
	if (!Archive || Collection.Version != KMaterialPsoCollectionVersion)
	{
		OutBytes.clear();
		return false;
	}
	return Archive->Serialize(Collection, ToArchiveFormat(Format), OutBytes).bSucceeded;
}

bool FMaterialCodec::DeserializePsoCollection(const FServiceRegistry& Services,
	FMaterialPsoCollection& OutCollection, EMaterialCodecFormat Format,
	std::span<const std::byte> Bytes) const
{
	auto Archive = GetArchiveService(Services);
	if (!Archive)
	{
		return false;
	}
	FMaterialPsoCollection Temp{};
	if (!Archive->Deserialize(Temp, ToArchiveFormat(Format), Bytes).bSucceeded
		|| Temp.Version != KMaterialPsoCollectionVersion)
	{
		return false;
	}
	OutCollection = std::move(Temp);
	return true;
}

} // namespace Maho::MaterialDetail
