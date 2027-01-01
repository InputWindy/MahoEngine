// Copyright (c) 2026 Maho Engine contributors.
#include "CompilerInternal.h"
#include <AssetCompiler/MaterialX.h>
#include <Material/SurfaceAssetCodec.h>

namespace Maho::AssetCompiler::Detail
{
namespace
{
namespace Fs = std::filesystem;

bool ResolveTexture(const Fs::path& Root, const Fs::path& Directory, std::string_view VirtualRoot,
    FSurfaceTexture& Texture, std::map<FAssetGuid, Fs::path>& Dependencies, std::string& Error)
{
    const auto Fail = [&](std::string_view Message)
    {
        Error = "MaterialX texture " + Texture.Name + ": " + std::string(Message);
        return false;
    };
    if (Texture.Guid.IsValid() || Texture.Path.empty() || Texture.Path.size() > KAssetMaxPathBytes
        || Texture.Path.find('\0') != std::string::npos || Texture.Path.find_first_of(":\\") != std::string::npos)
    {
        return Fail("expected a relative filename with forward slashes");
    }
    const auto Input = Utf8ToPath(Texture.Path);
    if (Input.has_root_path()) { return Fail("absolute paths are unsupported"); }

    // Check the actual target, including parent-directory symlinks. Use the
    // same source-root-relative cooked name as standalone texture compilation.
    std::error_code Ec;
    const auto File = Fs::canonical(Directory / Input, Ec);
    if (Ec) { return Fail("missing source file"); }
    auto Relative = File.lexically_relative(Root);
    if (Relative.empty() || Relative.has_root_path() || *Relative.begin() == ".."
        || DetectAssetTypeFromExtension(File) != EAssetType::Texture)
    {
        return Fail("expected a supported texture inside the source root");
    }
    if (!Fs::is_regular_file(File, Ec) || Ec || Fs::file_size(File, Ec) == 0 || Ec)
    {
        return Fail("missing or empty source file");
    }
    Relative.replace_extension(".masset");
    const auto VirtualPath = BuildVirtualPath(VirtualRoot, Relative);
    if (VirtualPath.size() > KAssetMaxPathBytes) { return Fail("virtual path is too long"); }
    FAssetMetaSettings Meta;
    std::string MetaError;
    if (!LoadMaterialTextureMeta(File, VirtualPath, Meta, MetaError)) { return Fail(MetaError); }
    // The texture compiler disables sRGB for normal maps and HDR images.
    // Both the view format and the decoded mips must agree with the document.
    const bool SRGB = Meta.bSRGB && !Meta.bIsNormalMap && ToLowerAscii(PathToUtf8(File.extension())) != ".hdr";
    using F = EAssetTextureFormat;
    const auto Format = Meta.OverrideFormat;
    const bool FormatSRGB = Format == F::RGBA8_SRGB || Format == F::BC1_SRGB || Format == F::BC7_SRGB
        || Format == F::ASTC_4x4_SRGB || Format == F::ASTC_6x6_SRGB;
    if (SRGB != Texture.SRGB || (Format != F::Unknown && FormatSRGB != SRGB))
    {
        return Fail("color space conflicts with .meta srgb, normalMap or overrideFormat");
    }
    if (Dependencies.emplace(Meta.Guid, File).first->second != File)
    {
        return Fail("distinct texture files share a GUID");
    }
    Texture.Guid = Meta.Guid;
    Texture.Path.clear();
    return true;
}
} // namespace

bool PrepareMaterialX(const Fs::path& SourcePath, const Fs::path& SourceRoot, std::span<const std::byte> Xml,
    const FCompileOptions& Options, FAssetMetaSettings& Meta, std::vector<std::byte>& Payload, std::string& Error)
try
{
    FSurfaceDocument Doc;
    const std::string_view Text(reinterpret_cast<const char*>(Xml.data()), Xml.size());
    if (const auto* Variant=Options.MaterialXVariant)
    {
        if (!CompileMaterialXOutputs(Text,{Variant->Material},Variant->Outputs,Doc,Error)) return false;
        FMaterialSourceError Issue;
        if (!Variant->Deformations.empty() &&
            !Geometry::ComposeDeformedDocument(Doc,Variant->Deformations,Issue))
        {
            Error = Issue.Message();
            return false;
        }
    }
    else if (!CompileMaterialX(Text, {}, Doc, Error)) { return false; }
    std::error_code Ec;
    const auto Root = Fs::canonical(SourceRoot, Ec);
    if (Ec) { Error = "invalid MaterialX source root"; return false; }
    std::map<FAssetGuid, Fs::path> Dependencies;
    for (auto& Texture : Doc.Textures)
    {
        if (!ResolveTexture(Root, SourcePath.parent_path(), Options.VirtualRoot, Texture, Dependencies, Error))
        {
            return false;
        }
        if (Texture.Guid == Meta.Guid) { Error = "MaterialX texture GUID equals the material GUID"; return false; }
    }
    if (!WriteSurfaceAsset(Doc, Payload))
    {
        Error = "MaterialX result exceeds SURF limits or has incompatible bindings";
        return false;
    }
    for (const auto& Entry : Dependencies) { Meta.ExtraDependencies.push_back(Entry.first); }
    return true;
}
catch (const std::exception&)
{
    Error = "failed to resolve or encode the MaterialX document";
    return false;
}
} // namespace Maho::AssetCompiler::Detail
