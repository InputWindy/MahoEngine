// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/ResidentAsset.h>
#include <Material/SurfaceAssetCodec.h>

namespace Maho
{
// Public immutable CPU result. Keep the shared object for document access
// and the Asset handle for its resident dependencies. Ready is independent
// of texture upload, GPU program compilation and per-instance overrides.
class FSurfaceAsset final : public FResidentAsset
{
public:
    [[nodiscard]] const FSurfaceDocument& GetDocument() const noexcept { return Document; }

    [[nodiscard]] std::uint64_t GetMemoryFootprintBytes() const noexcept override
    {
        return FResidentAsset::GetMemoryFootprintBytes() + DecodedBytes;
    }

private:
    friend class FSurfaceAssetFactory;
    FSurfaceAsset(const FAssetHeader& Header, std::vector<FAssetChunkData>&& Chunks)
        : FResidentAsset(Header, std::move(Chunks)) {}

    void AccountDocument() noexcept
    {
        const auto& Source = Document.Source;
        const auto& Program = Document.Program;
        DecodedBytes = sizeof(FSurfaceAsset) - sizeof(FResidentAsset)
            + Source.Name.size() + Source.Surface.size() + Program.Name.size() + Program.Body.size()
            + Source.WorldPositionOffset.size() + Source.Coverage.size()
            + Program.Silhouette.WorldPositionOffset.size() + Program.Silhouette.Coverage.size();
        for (const auto& V : Source.Varyings) DecodedBytes += sizeof(V) + V.Name.size() + V.Expression.size();
        for (const auto& V : Program.Varyings) DecodedBytes += sizeof(V) + V.Name.size() + V.Expression.size();
        for (const auto& Field : Source.Inputs) DecodedBytes += sizeof(Field) + Field.Name.size();
        for (const auto& Binding : Program.Bindings) DecodedBytes += sizeof(Binding) + Binding.Name.size();
        for (const auto& Value : Document.Parameters)
            DecodedBytes += sizeof(Value) + Value.Name.size() + Value.Property.size();
        for (const auto& Texture : Document.Textures) DecodedBytes += sizeof(Texture) + Texture.Name.size();
    }

    FSurfaceDocument Document;
    std::uint64_t DecodedBytes{};
};

// Register for EAssetType::Material from resident host code before loading
// any assets. Non-SURF material data (.mmat) keeps its generic representation.
// One immutable result per residency period. No runtime MaterialX dependency.
class FSurfaceAssetFactory final : public IAssetFactory
{
public:
    [[nodiscard]] std::shared_ptr<IAssetObject> DecodeOnIOThread(const FAssetHeader& Header,
        std::vector<FAssetChunkData>&& Chunks, std::string& Error) override
    {
        Error.clear();
        if (Header.AssetType != EAssetType::Material)
        {
            Error = "expected a material asset";
            return {};
        }
        if (Header.TypeTag != SurfaceAssetDetail::TypeTag)
            return std::make_shared<FResidentAsset>(Header, std::move(Chunks));

        auto Asset = std::shared_ptr<FSurfaceAsset>(new FSurfaceAsset(Header, std::move(Chunks)));
        if (!ReadSurfaceAsset(*Asset, Asset->Document))
        {
            Error = "invalid surface version, payload, bindings or texture dependencies";
            return {};
        }
        Asset->AccountDocument();
        return Asset;
    }
};
} // namespace Maho
