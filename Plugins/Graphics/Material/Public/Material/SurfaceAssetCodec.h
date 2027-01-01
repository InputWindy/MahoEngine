// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/IAsset.h>
#include <Material/SurfaceDocument.h>

#include <map>
#include <set>

namespace Maho
{
// The asset envelope is stable. The embedded SURF payload uses v1 for
// complete surfaces and v2 for specialized or multi-stage documents. Both
// carry named source and defaults, never XML or source texture paths.
inline constexpr std::uint32_t KSurfaceAssetSchemaVersion = 1;

namespace SurfaceAssetDetail
{
inline constexpr std::string_view TypeTag = "Maho.SurfaceDocument";
inline constexpr std::uint32_t Magic = 0x46525553u; // SURF, little endian
inline constexpr std::uint32_t Plain = 1, Extended = 2;
inline constexpr std::size_t MaxBytes = 8u * 1024u * 1024u;
inline constexpr std::uint32_t MaxInputs = 1024u;
inline constexpr std::size_t MaxCode = 120'000u;
inline constexpr std::size_t MaxName = 1024u;

inline bool Name(FAssetBinaryReader& Reader, std::string& Value)
{
    return Reader.ReadString(Value, MaxName) && !Value.empty() && Value.find('\0') == Value.npos;
}

inline bool IsExtended(const FMaterialSource& Source)
{
    return Source.Outputs != ESurfaceOutput::All || !Source.WorldPositionOffset.empty()
        || !Source.Coverage.empty() || !Source.Varyings.empty() || Source.MaxDisplacement != 0;
}

inline bool ReadStages(FAssetBinaryReader& R, FMaterialSource& Source)
{
    const auto Code=[&](std::string& Text)
    {
        return R.ReadString(Text, MaxCode) && Text.find('\0')==std::string::npos;
    };
    std::uint16_t Mask{};
    std::uint32_t Count{};
    if (!R.ReadU16(Mask) || !Code(Source.WorldPositionOffset) || !R.ReadF32(Source.MaxDisplacement)
        || !Code(Source.Coverage) || !R.ReadU32(Count) || Count>MaxInputs) return false;
    Source.Outputs=static_cast<ESurfaceOutput>(Mask);
    if (Source.Outputs>ESurfaceOutput::All || !UsesAnySurfaceOutput(Source.Outputs,ESurfaceOutput::Surface))
        return false;
    Source.Varyings.resize(Count);
    for (auto& V:Source.Varyings)
    {
        std::uint8_t Type{};
        if (!Name(R,V.Name) || !R.ReadU8(Type) || !Code(V.Expression)) return false;
        V.Type=static_cast<EMaterialInput>(Type);
        if (!V.IsValid()) return false;
    }
    return IsExtended(Source);
}

inline bool RestoreProgram(FSurfaceDocument& Document)
{
    FMaterialSourceError Error;
    auto Program = CompileMaterialSurface(Document.Source, Error);
    if (!Program || Program->Bindings.size() != Document.Source.Inputs.size()
        || Program->TextureCount != Document.Textures.size() || !Program->IsValid()) { return false; }
    const auto Usage = Program->Inputs();
    if (Usage.Values != Document.Parameters.size()
        || Usage.OpticalOpacity != (Document.Blend == EDocumentBlend::Translucent)
        || (Document.Blend == EDocumentBlend::Opaque && !Document.Source.Coverage.empty())) { return false; }

    // Match the actual first-use layout, independently of declaration order.
    for (const auto& Binding : Program->Bindings)
    {
        if (Binding.IsValue())
        {
            if (Binding.Index >= Document.Parameters.size()
                || Document.Parameters[Binding.Index].Name != Binding.Name) { return false; }
        }
        else if (Binding.Type == EMaterialInput::Texture2D)
        {
            if (Binding.Index >= Document.Textures.size()
                || Document.Textures[Binding.Index].Name != Binding.Name) { return false; }
        }
        else if (Binding.Type != EMaterialInput::UV && Binding.Type != EMaterialInput::Color
            && Binding.Type != EMaterialInput::Data) { return false; }
    }
    Document.Program = std::move(*Program);
    return true;
}
} // namespace SurfaceAssetDetail

// Read the uncompressed DataBlob. The caller owns immutable input bytes.
// Validation covers the cooked format and CPU front end. As with all material
// source, shader code is trusted and the target compiler still checks GLSL.
// Both overloads leave Out unchanged on any failure and require no services.
[[nodiscard]] inline bool ReadSurfaceAsset(std::span<const std::byte> Payload, FSurfaceDocument& Out) noexcept
try
{
    using namespace SurfaceAssetDetail;
    if (Payload.size() <= 8u || Payload.size() > MaxBytes) { return false; }
    FAssetBinaryReader Trailer(Payload.last(8));
    Payload = Payload.first(Payload.size() - 8);
    std::uint64_t Hash{};
    if (!Trailer.ReadU64(Hash) || Hash != ComputeAssetHash64(Payload.data(), Payload.size())) { return false; }

    FAssetBinaryReader R(Payload);
    std::uint32_t Marker{}, Version{}, Count{};
    std::uint8_t Model{}, Blend{};
    FSurfaceDocument Doc;
    if (!R.ReadU32(Marker) || Marker != Magic || !R.ReadU32(Version) || (Version != Plain && Version != Extended)
        || !R.ReadU8(Model) || Model > static_cast<std::uint8_t>(EDocumentModel::Unlit)
        || !R.ReadU8(Blend) || Blend > static_cast<std::uint8_t>(EDocumentBlend::Translucent)
        || !Name(R, Doc.Source.Name) || !R.ReadString(Doc.Source.Surface, MaxCode)
        || Doc.Source.Surface.find_first_not_of(" \t\r\n") == std::string::npos
        || Doc.Source.Surface.find('\0') != std::string::npos
        || (Version == Extended && !ReadStages(R,Doc.Source))
        || !R.ReadU32(Count) || Count > MaxInputs) { return false; }
    Doc.Model = static_cast<EDocumentModel>(Model);
    Doc.Blend = static_cast<EDocumentBlend>(Blend);
    Doc.Source.Inputs.resize(Count);
    for (auto& Field : Doc.Source.Inputs)
    {
        std::uint8_t Type{};
        if (!Name(R, Field.Name) || !R.ReadU8(Type) || Type > static_cast<std::uint8_t>(EMaterialInput::Float4)
            || !R.ReadU32(Field.Channel)) { return false; }
        Field.Type = static_cast<EMaterialInput>(Type);
    }
    if (!R.ReadU32(Count) || Count > Doc.Source.Inputs.size()) { return false; }
    Doc.Parameters.resize(Count);
    std::set<std::string_view> Properties;
    for (auto& Parameter : Doc.Parameters)
    {
        std::uint8_t Required{};
        if (!Name(R, Parameter.Name) || !Name(R, Parameter.Property) || !Properties.insert(Parameter.Property).second
            || !R.ReadU8(Required) || Required > 1) { return false; }
        Parameter.Required = Required != 0;
        for (auto& Component : Parameter.Value)
        {
            if (!R.ReadF32(Component) || !std::isfinite(Component)) { return false; }
        }
    }
    if (!R.ReadU32(Count) || Count > Doc.Source.Inputs.size() - Doc.Parameters.size()) { return false; }
    Doc.Textures.resize(Count);
    std::map<FAssetGuid, bool> Colors;
    for (auto& Texture : Doc.Textures)
    {
        std::uint8_t Flags{};
        if (!Name(R, Texture.Name) || !R.ReadGuid(Texture.Guid) || !Texture.Guid.IsValid()
            || !R.ReadU8(Flags) || Flags > 7u) { return false; }
        Texture.SRGB = (Flags & 1u) != 0;
        Texture.Clamp = (Flags & 2u) != 0;
        Texture.Nearest = (Flags & 4u) != 0;
        if (Colors.emplace(Texture.Guid, Texture.SRGB).first->second != Texture.SRGB) { return false; }
    }
    if (R.Remaining() || !RestoreProgram(Doc)) { return false; }
    Out = std::move(Doc);
    return true;
}
catch (...) { return false; }

// For a fully resident immutable Asset object, also bind the payload to
// the exact set of direct dependencies tracked by the streaming service.
[[nodiscard]] inline bool ReadSurfaceAsset(const IAssetObject& Object, FSurfaceDocument& Out) noexcept
try
{
    const auto& Header = Object.GetHeader();
    if (Header.FormatVersion != KAssetFormatVersion || Header.AssetType != EAssetType::Material
        || Header.TargetPlatform != EAssetTargetPlatform::Neutral || Header.Flags
        || !Header.Guid.IsValid() || Header.Guid != Object.GetGuid() || Header.AssetType != Object.GetAssetType()
        || Header.SchemaVersion != KSurfaceAssetSchemaVersion || Header.TypeTag != SurfaceAssetDetail::TypeTag
        || Header.Dependencies.size() > SurfaceAssetDetail::MaxInputs || Header.Chunks.size() != 2) { return false; }
    const FAssetChunkData* Meta = nullptr;
    const FAssetChunkData* Blob = nullptr;
    for (const auto& Desc : Header.Chunks)
    {
        if (Desc.LevelIndex || Desc.Flags || Desc.Reserved || !Desc.CompressedSize
            || Desc.UncompressedSize > SurfaceAssetDetail::MaxBytes
            || (Desc.Compression == EAssetCompressionType::None ? Desc.CompressedSize != Desc.UncompressedSize
                : Desc.Compression != EAssetCompressionType::LZ4))
        {
            return false;
        }
        const auto* Chunk = Object.FindChunk(Desc.Kind);
        if (!Chunk || Chunk->Kind != Desc.Kind || Chunk->LevelIndex
            || Chunk->Bytes.size() != Desc.UncompressedSize
            || ComputeAssetHash64(Chunk->Bytes.data(), Chunk->Bytes.size()) != Desc.ContentHash64) { return false; }
        if (Desc.Kind == EAssetChunkKind::Metadata) { Meta = Chunk; }
        if (Desc.Kind == EAssetChunkKind::DataBlob) { Blob = Chunk; }
    }
    FDataAssetMeta Data;
    FSurfaceDocument Doc;
    if (!Meta || !Blob || !DeserializeDataAssetMeta(Meta->Bytes, Data) || Data.Reserved
        || Data.Encoding != EAssetDataEncoding::Raw || Data.PayloadBytes != Blob->Bytes.size()
        || Data.ReflectedTypeName != Header.TypeTag || Meta->Bytes.size() != 12u + Header.TypeTag.size()
        || !ReadSurfaceAsset(Blob->Bytes, Doc)) { return false; }

    std::vector<FAssetGuid> Dependencies;
    for (const auto& Texture : Doc.Textures)
    {
        if (Texture.Guid == Header.Guid) { return false; }
        Dependencies.push_back(Texture.Guid);
    }
    std::sort(Dependencies.begin(), Dependencies.end());
    Dependencies.erase(std::unique(Dependencies.begin(), Dependencies.end()), Dependencies.end());
    if (Dependencies != Header.Dependencies) { return false; }
    Out = std::move(Doc);
    return true;
}
catch (...) { return false; }

// Encode only the normalized document, with all texture paths resolved.
// Like the decoder, leave the output unchanged on failure.
[[nodiscard]] inline bool WriteSurfaceAsset(const FSurfaceDocument& Doc, std::vector<std::byte>& Out) noexcept
try
{
    std::vector<std::byte> Bytes;
    using namespace SurfaceAssetDetail;
    const auto& Source = Doc.Source;
    if (Source.WorldPositionOffset.size()>MaxCode || Source.Coverage.size()>MaxCode
        || Source.Varyings.size()>MaxInputs || Source.Inputs.size() > MaxInputs || Source.Name.size() > MaxName
        || Source.Surface.size() > MaxCode || Doc.Textures.size() + Doc.Parameters.size() > Source.Inputs.size())
    {
        return false;
    }
    FAssetBinaryWriter W(Bytes);
    W.WriteU32(Magic);
    const bool ExtendedSource=IsExtended(Source);
    W.WriteU32(ExtendedSource ? Extended : Plain);
    W.WriteU8(static_cast<std::uint8_t>(Doc.Model));
    W.WriteU8(static_cast<std::uint8_t>(Doc.Blend));
    W.WriteString(Source.Name);
    W.WriteString(Source.Surface);
    if (ExtendedSource)
    {
        W.WriteU16(static_cast<std::uint16_t>(Source.Outputs));
        W.WriteString(Source.WorldPositionOffset);
        W.WriteF32(Source.MaxDisplacement);
        W.WriteString(Source.Coverage);
        W.WriteU32(static_cast<std::uint32_t>(Source.Varyings.size()));
        for (const auto& V:Source.Varyings)
        {
            if (V.Name.size()>MaxName || V.Expression.size()>MaxCode) return false;
            W.WriteString(V.Name);
            W.WriteU8(static_cast<std::uint8_t>(V.Type));
            W.WriteString(V.Expression);
            if (Bytes.size()>MaxBytes) return false;
        }
    }
    W.WriteU32(static_cast<std::uint32_t>(Source.Inputs.size()));
    for (const auto& Field : Source.Inputs)
    {
        if (Field.Name.size() > MaxName) { return false; }
        W.WriteString(Field.Name);
        W.WriteU8(static_cast<std::uint8_t>(Field.Type));
        W.WriteU32(Field.Channel);
    }
    W.WriteU32(static_cast<std::uint32_t>(Doc.Parameters.size()));
    for (const auto& Parameter : Doc.Parameters)
    {
        if (Parameter.Name.size() > MaxName || Parameter.Property.size() > MaxName) { return false; }
        W.WriteString(Parameter.Name);
        W.WriteString(Parameter.Property);
        W.WriteU8(Parameter.Required ? 1u : 0u);
        for (float Value : Parameter.Value) { W.WriteF32(Value); }
    }
    W.WriteU32(static_cast<std::uint32_t>(Doc.Textures.size()));
    for (const auto& Texture : Doc.Textures)
    {
        if (!Texture.Path.empty() || Texture.Name.size() > MaxName) { return false; }
        W.WriteString(Texture.Name);
        W.WriteGuid(Texture.Guid);
        W.WriteU8(static_cast<std::uint8_t>((Texture.SRGB ? 1u : 0u)
            | (Texture.Clamp ? 2u : 0u) | (Texture.Nearest ? 4u : 0u)));
    }
    W.WriteU64(ComputeAssetHash64(Bytes.data(), Bytes.size()));
    // Reject an incompatible encoder or a lost binding before replacing the
    // last successful output. The runtime decoder owns the validation rules.
    FSurfaceDocument Decoded;
    if (!ReadSurfaceAsset(Bytes, Decoded) || Decoded.Program != Doc.Program) { return false; }
    Out = std::move(Bytes);
    return true;
}
catch (...) { return false; }
} // namespace Maho
