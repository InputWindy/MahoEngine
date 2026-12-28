// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/MaterialIR.h>
#include <Material/SurfaceProgram.h>
#include <RDG/IRDG.h>

#include <algorithm>
#include <charconv>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{
// Graph-local resources belong to a view. A name selects a snapshot produced
// upstream; an asset never owns or caches a graph handle. Share one table
// between independent material programs. Only live fields create dependencies.
class FMaterialResources
{
public:
    struct FEntry
    {
        std::string Name;
        FRDGTextureHandle Texture{};
        FRDGBufferHandle Buffer{};
    };
    [[nodiscard]] const FEntry* Find(std::string_view Name) const noexcept
    {
        for (const auto& Item : Entries) if (Item.Name==Name) return &Item;
        return nullptr;
    }
    [[nodiscard]] bool Bind(std::string_view Name, FRDGTextureHandle Texture)
    {
        if (Name.empty() || !Texture.IsValid() || Find(Name)) return false;
        Entries.push_back({std::string(Name),Texture,{}});
        return true;
    }
    [[nodiscard]] bool Bind(std::string_view Name, FRDGBufferHandle Buffer)
    {
        if (Name.empty() || !Buffer.IsValid() || Find(Name)) return false;
        Entries.push_back({std::string(Name),{},Buffer});
        return true;
    }
private:
    std::vector<FEntry> Entries;
};

namespace MaterialResourceDetail
{
using E = EMaterialInput;
inline constexpr std::string_view Prefix = "Maho.SurfaceResource.";
[[nodiscard]] constexpr std::string_view Tag(E Type) noexcept
{
    switch (Type)
    {
    case E::GraphTexture2D: return "Texture2D.";
    case E::GraphTextureCube: return "Cube.";
    case E::GraphDepth: return "Depth.";
    case E::GraphBuffer: return "Buffer.";
    default: return {};
    }
}

struct FField
{
    std::string Name;
    std::string Symbol;
    E Type{};
    [[nodiscard]] FShaderField Parameter() const noexcept
    {
        if (Type == E::GraphBuffer) return {Symbol,EShaderField::ReadBuffer};
        using D = ERHITextureDimension;
        using S = ERHISamplerType;
        return {Symbol,EShaderField::SampledTexture,ERHIFormat::Unknown,
            Type==E::GraphDepth ? S::NearestClamp : S::LinearClamp,
            Type==E::GraphTextureCube ? D::TextureCube : D::Texture2D};
    }
};

// Extensions participate in the material hash, independently of their vector
// order. Each explicit ordinal identifies the same logical field after reload.
[[nodiscard]] inline bool Load(const FMaterialAsset& Asset, std::vector<FField>& Fields)
{
    for (const auto& Ext : Asset.Extensions)
    {
        std::string_view Key = Ext.Key;
        if (!Key.starts_with(Prefix)) continue;
        Key.remove_prefix(Prefix.size());
        const auto Name = std::string_view(Ext.Value);
        if (Name.empty() || Name.find('\0')!=Name.npos || Key.empty()
            || (Key.size()>1 && Key.front()=='0')) return false;
        unsigned Index{};
        const auto End = Key.data()+Key.size();
        const auto Read = std::from_chars(Key.data(),End,Index);
        if (Read.ec!=std::errc{} || Read.ptr!=End || Index>=KMaxSampledTextureBindings+KMaxStorageBufferBindings)
            return false;
        if (Fields.size()<=Index) Fields.resize(Index+1);
        auto& Field = Fields[Index];
        if (!Field.Name.empty()) return false;
        for (auto Type : {E::GraphTexture2D,E::GraphTextureCube,E::GraphDepth,E::GraphBuffer})
        {
            if (!Name.starts_with(Tag(Type))) continue;
            const auto Semantic = Name.substr(Tag(Type).size());
            if (Semantic.empty() || std::ranges::find(Fields,Semantic,&FField::Name)!=Fields.end()) return false;
            Field = {std::string(Semantic),"mahoGraph"+std::to_string(Index),Type};
            break;
        }
        if (Field.Name.empty()) return false;
    }
    return std::ranges::none_of(Fields,[](const FField& Field){ return Field.Name.empty(); });
}

// All resource indices have already been checked as integer literals. Make
// each lookup a direct descriptor reference, including unoptimized shaders.
inline void AppendAccessors(std::span<const FField> Fields, std::string& Header)
{
    if (Fields.empty()) return;
    Header += R"glsl(
#define SampleGraph(i,uv,lod) textureLod(mahoGraph##i,uv,lod)
#define SampleCube(i,dir,lod) textureLod(mahoGraph##i,dir,lod)
#define SampleDepth(i,uv) textureLod(mahoGraph##i,uv,0.0).r
#define ReadBuffer(i,word) mahoReadGraph##i(uint(word))
)glsl";
    for (std::size_t I = 0; I<Fields.size(); ++I)
    {
        if (Fields[I].Type!=E::GraphBuffer) continue;
        const auto& Symbol = Fields[I].Symbol;
        Header += "uint mahoReadGraph"+std::to_string(I)+"(uint index) {\n"
            "    if (index >= uint("+Symbol+".length())) return 0u;\n"
            "    return "+Symbol+"[index];\n}\n";
    }
}
} // namespace MaterialResourceDetail

// Called once for a master, with the program whose fragment body it owns.
// Names, resource kinds and order are part of the key. Per-view handles are not.
[[nodiscard]] inline bool AppendMaterialResources(FMaterialAsset& Asset, const FMaterialSurfaceProgram& Program)
{
    namespace R = MaterialResourceDetail;
    if (!Program.IsValid() || std::ranges::any_of(Asset.Extensions,
            [](const auto& E) { return E.Key.starts_with(R::Prefix); })) return false;
    for (const auto& B : Program.Bindings)
        if (B.IsGraphResource())
            Asset.Extensions.push_back({std::string(R::Prefix)+std::to_string(B.Index),std::string(R::Tag(B.Type))+B.Name});
    return true;
}

// Captured by value by the recorder. No view, registration, user strings or
// graph builder remain reachable on the recording thread.
class FPreparedMaterialResources
{
public:
    void Bind(const FRDGPassContext& Ctx) const
    {
        for (const auto& Item : Items)
        {
            if (Item.Buffer.IsValid())
                Ctx.CommandList.BindStorageBuffer(Item.Slot,Ctx.GetRHIBuffer(Item.Buffer,ERHIBufferState::ShaderRead));
            else Ctx.CommandList.BindSampledTexture(Item.Slot,Ctx.GetRHITexture(Item.Texture),Item.Sampler);
        }
    }

    [[nodiscard]] bool Prepare(FRDGGraphView& Graph, IRDGPassBuilder& Pass,
        std::span<const MaterialResourceDetail::FField> Fields, std::span<const FShaderBinding> Slots,
        const FMaterialResources& Resources, const FRDGRenderTargetBindingSlots& Targets)
    {
        using E = EMaterialInput;
        if (Fields.size()!=Slots.size() || !Items.empty()) return false;
        Items.reserve(Fields.size());
        for (std::size_t I=0; I<Fields.size(); ++I)
        {
            const auto& Field = Fields[I];
            const auto* Resource = Resources.Find(Field.Name);
            if (!Resource || !Slots[I].Active) return false;
            const auto Texture = Resource->Texture;
            const auto Buffer = Resource->Buffer;
            const auto Spec = Field.Parameter();
            if (Field.Type == E::GraphBuffer)
            {
                if (!Buffer.IsValid()) return false;
                const auto Size = Graph.GetBufferSize(Buffer);
                if (!Size || Size%4 || !Pass.ReadBuffer(Buffer)) return false;
            }
            else
            {
                if (!Texture.IsValid() || Targets.DepthStencil.Texture==Texture) return false;
                for (const auto& T : Targets.Colors)
                    if (T.Texture==Texture || T.ResolveTexture==Texture) return false;
                const auto D = Graph.GetTextureDesc(Texture);
                if (!D || D->Dimension!=Spec.Dimension || D->Depth!=1 || D->SampleCount!=ERHISampleCount::Count1
                    || (D->ArrayLayers!=1 && !(Field.Type==E::GraphTextureCube && D->ArrayLayers==6))
                    || (Field.Type==E::GraphTextureCube && D->Width!=D->Height)
                    || D->Format==ERHIFormat::Unknown || IsIntegerColorFormat(D->Format)
                    || IsDepthFormat(D->Format)!=(Field.Type==E::GraphDepth) || !D->HasValidUsage()
                    || !HasFlag(D->Usage,ERHITextureUsage::Sampled) || !Pass.ReadTexture(Texture)) return false;
            }
            Items.push_back({Slots[I].Slot,Spec.Sampler,Texture,Buffer});
        }
        return true;
    }
private:
    struct FItem
    {
        std::uint32_t Slot;
        ERHISamplerType Sampler;
        FRDGTextureHandle Texture;
        FRDGBufferHandle Buffer;
    };
    std::vector<FItem> Items;
};
} // namespace Maho
