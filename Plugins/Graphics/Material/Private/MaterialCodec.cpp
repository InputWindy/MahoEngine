// Adapted from Maho2 Material (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Implementation of Material IR reflection and Archive JSON/MARC codecs.

#include "MaterialCodec.h"

#include <Archive/IArchive.h>
#include <Reflect/IReflect.h>

#include <cstddef>
#include <span>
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

bool FMaterialCodec::RegisterReflectionTypes(const FServiceRegistry& Services)
{
	auto Reflect = GetReflectRegistry(Services);
	if (!Reflect)
	{
		return false;
	}

	auto Track = [this, &Reflect](const void* TypeId, auto&& RegisterFn) -> bool
	{
		if (Reflect->HasType(TypeId))
		{
			return true;
		}
		if (!RegisterFn(*Reflect))
		{
			return false;
		}
		RegisteredTypeIds.push_back(TypeId);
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
	bOk = bOk && Track(TypeToken<FMaterialParamDesc>(), [&](IReflectRegistry& R)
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
			.Register(R);
	});

	bOk = bOk && Track(TypeToken<FMaterialCodeBlock>(), [](IReflectRegistry& R)
	{
		return TReflectTypeBuilder<FMaterialCodeBlock>("FMaterialCodeBlock", 1)
			.Field("Name", &FMaterialCodeBlock::Name)
			.Field("Code", &FMaterialCodeBlock::Code)
			.Register(R);
	});

	bOk = bOk && Track(TypeToken<FMaterialDependencyRef>(), [](IReflectRegistry& R)
	{
		return TReflectTypeBuilder<FMaterialDependencyRef>("FMaterialDependencyRef", 1)
			.Field("Kind", &FMaterialDependencyRef::Kind)
			.Field("Name", &FMaterialDependencyRef::Name)
			.FieldGuid("Guid", &FMaterialDependencyRef::Guid)
			.Register(R);
	});

	bOk = bOk && Track(TypeToken<FMaterialExtensionEntry>(), [](IReflectRegistry& R)
	{
		return TReflectTypeBuilder<FMaterialExtensionEntry>("FMaterialExtensionEntry", 1)
			.Field("Key", &FMaterialExtensionEntry::Key)
			.Field("Value", &FMaterialExtensionEntry::Value)
			.Register(R);
	});

	bOk = bOk && Track(TypeToken<FMaterialAsset>(), [&](IReflectRegistry& R)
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
			.Register(R);
	});

	bOk = bOk && Track(TypeToken<FMaterialScalarOverride>(), [](IReflectRegistry& R)
	{
		return TReflectTypeBuilder<FMaterialScalarOverride>("FMaterialScalarOverride", 1)
			.Field("Name", &FMaterialScalarOverride::Name)
			.Field("Value", &FMaterialScalarOverride::Value)
			.Register(R);
	});

	bOk = bOk && Track(TypeToken<FMaterialVectorOverride>(), [](IReflectRegistry& R)
	{
		return TReflectTypeBuilder<FMaterialVectorOverride>("FMaterialVectorOverride", 1)
			.Field("Name", &FMaterialVectorOverride::Name)
			.FieldVec4("Value", &FMaterialVectorOverride::Value)
			.Register(R);
	});

	bOk = bOk && Track(TypeToken<FMaterialIntOverride>(), [](IReflectRegistry& R)
	{
		return TReflectTypeBuilder<FMaterialIntOverride>("FMaterialIntOverride", 1)
			.Field("Name", &FMaterialIntOverride::Name)
			.Field("Value", &FMaterialIntOverride::Value)
			.Register(R);
	});

	bOk = bOk && Track(TypeToken<FMaterialBoolOverride>(), [](IReflectRegistry& R)
	{
		return TReflectTypeBuilder<FMaterialBoolOverride>("FMaterialBoolOverride", 1)
			.Field("Name", &FMaterialBoolOverride::Name)
			.Field("Value", &FMaterialBoolOverride::Value)
			.Register(R);
	});

	bOk = bOk && Track(TypeToken<FMaterialTextureOverride>(), [](IReflectRegistry& R)
	{
		return TReflectTypeBuilder<FMaterialTextureOverride>("FMaterialTextureOverride", 1)
			.Field("Name", &FMaterialTextureOverride::Name)
			.FieldGuid("TextureGuid", &FMaterialTextureOverride::TextureGuid)
			.Field("PackedRef", &FMaterialTextureOverride::PackedRef)
			.Register(R);
	});

	bOk = bOk && Track(TypeToken<FMaterialMatrixOverride>(), [](IReflectRegistry& R)
	{
		return TReflectTypeBuilder<FMaterialMatrixOverride>("FMaterialMatrixOverride", 1)
			.Field("Name", &FMaterialMatrixOverride::Name)
			.FieldVec4("Col0", &FMaterialMatrixOverride::Col0)
			.FieldVec4("Col1", &FMaterialMatrixOverride::Col1)
			.FieldVec4("Col2", &FMaterialMatrixOverride::Col2)
			.FieldVec4("Col3", &FMaterialMatrixOverride::Col3)
			.Register(R);
	});

	bOk = bOk && Track(TypeToken<FMaterialInstanceAsset>(), [](IReflectRegistry& R)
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
			.Register(R);
	});

	bOk = bOk && Track(TypeToken<FMaterialPsoStencilDesc>(), [](IReflectRegistry& R)
	{
		return TReflectTypeBuilder<FMaterialPsoStencilDesc>("FMaterialPsoStencilDesc", 1)
			.Field("FailOp", &FMaterialPsoStencilDesc::FailOp)
			.Field("PassOp", &FMaterialPsoStencilDesc::PassOp)
			.Field("DepthFailOp", &FMaterialPsoStencilDesc::DepthFailOp)
			.Field("CompareOp", &FMaterialPsoStencilDesc::CompareOp)
			.Field("CompareMask", &FMaterialPsoStencilDesc::CompareMask)
			.Field("WriteMask", &FMaterialPsoStencilDesc::WriteMask)
			.Field("Reference", &FMaterialPsoStencilDesc::Reference)
			.Register(R);
	});

	bOk = bOk && Track(TypeToken<FMaterialPsoTargetDesc>(), [](IReflectRegistry& R)
	{
		return TReflectTypeBuilder<FMaterialPsoTargetDesc>("FMaterialPsoTargetDesc", 1)
			.Field("ColorFormat", &FMaterialPsoTargetDesc::ColorFormat)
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
			.Field("PushConstantBytes", &FMaterialPsoTargetDesc::PushConstantBytes)
			.Field("UniformBindingCount", &FMaterialPsoTargetDesc::UniformBindingCount)
			.Field("SampledTextureBindingCount", &FMaterialPsoTargetDesc::SampledTextureBindingCount)
			.Field("StorageBufferBindingCount", &FMaterialPsoTargetDesc::StorageBufferBindingCount)
			.Field("StorageImageBindingCount", &FMaterialPsoTargetDesc::StorageImageBindingCount)
			.Register(R);
	});

	bOk = bOk && Track(TypeToken<FMaterialPsoRecipe>(), [](IReflectRegistry& R)
	{
		return TReflectTypeBuilder<FMaterialPsoRecipe>("FMaterialPsoRecipe", 1)
			.FieldGuid("MaterialGuid", &FMaterialPsoRecipe::MaterialGuid)
			.FieldGuid("MaterialIrHash", &FMaterialPsoRecipe::MaterialIrHash)
			.Field("MaterialName", &FMaterialPsoRecipe::MaterialName)
			.Field("VertexFactoryName", &FMaterialPsoRecipe::VertexFactoryName)
			.Field("PassName", &FMaterialPsoRecipe::PassName)
			.Field("StaticSwitches", &FMaterialPsoRecipe::StaticSwitches)
			.Field("bCompute", &FMaterialPsoRecipe::bCompute)
			.Field("TargetDesc", &FMaterialPsoRecipe::TargetDesc)
			.Register(R);
	});

	bOk = bOk && Track(TypeToken<FMaterialPsoCollection>(), [](IReflectRegistry& R)
	{
		return TReflectTypeBuilder<FMaterialPsoCollection>("FMaterialPsoCollection", KMaterialPsoCollectionVersion)
			.Field("Version", &FMaterialPsoCollection::Version)
			.Field("Name", &FMaterialPsoCollection::Name)
			.Field("Recipes", &FMaterialPsoCollection::Recipes)
			.Register(R);
	});

	if (!bOk)
	{
		UnregisterReflectionTypes(Services);
	}
	return bOk;
}

void FMaterialCodec::UnregisterReflectionTypes(const FServiceRegistry& Services) noexcept
{
	if (RegisteredTypeIds.empty())
	{
		return;
	}
	try
	{
		auto Reflect = GetReflectRegistry(Services);
		if (Reflect)
		{
			for (auto It = RegisteredTypeIds.rbegin(); It != RegisteredTypeIds.rend(); ++It)
			{
				(void)Reflect->UnregisterType(*It);
			}
		}
	}
	catch (...)
	{
	}
	RegisteredTypeIds.clear();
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
	if (!Archive)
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
	if (!Archive->Deserialize(Temp, ToArchiveFormat(Format), Bytes).bSucceeded)
	{
		return false;
	}
	OutCollection = std::move(Temp);
	return true;
}

} // namespace Maho::MaterialDetail
