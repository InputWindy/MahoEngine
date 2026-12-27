// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Per-graph exchange blackboard (`FRenderBlackboard`) shared across `IRenderFeature`s.
///
/// Because `TRenderFramework` hard-codes neither fixed render stages nor fixed target names
/// (`SceneColor`, `GBuffer`, `ShadowMap`), upstream features publish named RDG handles or typed
/// frame descriptors into `FRenderBlackboard`, and downstream features consume them while letting
/// `FRDGBuilder` derive all GPU barriers, transient aliasing, and dead-pass culling automatically.
#pragma once

#include <RDG/IRDG.h>

#include <any>
#include <cstddef>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Maho
{

class FRenderBlackboard
{
public:
    /// @brief Clears handles and typed entries before each recording, including repeated renders in one frame.
    void Clear() noexcept
    {
        Textures.clear();
        Buffers.clear();
        TypedEntries.clear();
        Required.clear();
        Borrowed.clear();
    }

    // A multi-stage operation may require a later acknowledgement. Missing
    // acknowledgement rejects the graph before any slot or GPU admission.
    template<class T>
    void RequireResult() { Required.emplace_back(typeid(T)); }

    [[nodiscard]] bool HasRequiredResults() const noexcept
    {
        for (const auto& Key : Required)
            if (!TypedEntries.contains(Key)) return false;
        return true;
    }

    // Never expose declaration-only pointers in the last submitted results.
    void EndDeclaration() noexcept
    {
        for (const auto& Key : Borrowed) TypedEntries.erase(Key);
        Borrowed.clear();
        Required.clear();
    }

    // ── Named RDG texture handles ─────────────────────────────────────────────────────────────────

    void SetTexture(std::string_view Name, FRDGTextureHandle Handle)
    {
        if (Name.empty()) { return; }
        Textures[std::string(Name)] = Handle;
    }

    [[nodiscard]] FRDGTextureHandle FindTexture(std::string_view Name) const noexcept
    {
        const auto It = Textures.find(Name);
        return (It != Textures.end()) ? It->second : FRDGTextureHandle{};
    }

    [[nodiscard]] bool HasTexture(std::string_view Name) const noexcept
    {
        const auto It = Textures.find(Name);
        return It != Textures.end() && It->second.IsValid();
    }

    // ── Named RDG buffer handles ──────────────────────────────────────────────────────────────────

    void SetBuffer(std::string_view Name, FRDGBufferHandle Handle)
    {
        if (Name.empty()) { return; }
        Buffers[std::string(Name)] = Handle;
    }

    [[nodiscard]] FRDGBufferHandle FindBuffer(std::string_view Name) const noexcept
    {
        const auto It = Buffers.find(Name);
        return (It != Buffers.end()) ? It->second : FRDGBufferHandle{};
    }

    [[nodiscard]] bool HasBuffer(std::string_view Name) const noexcept
    {
        const auto It = Buffers.find(Name);
        return It != Buffers.end() && It->second.IsValid();
    }

    // ── Strongly-typed per-frame data exchange (e.g. project-defined GBuffer / View / Shadow structs)

    template <typename T, typename... TArgs>
    T& Emplace(TArgs&&... Args)
    {
        using FValue = std::decay_t<T>;
        // Publish atomically even if an input aliases a previous entry or construction throws.
        std::any Value(std::in_place_type<FValue>, std::forward<TArgs>(Args)...);
        const std::type_index Key(typeid(FValue));
        if constexpr (requires { FValue::bDeclarationOnly; })
            if constexpr (FValue::bDeclarationOnly) Borrowed.emplace_back(Key);
        const auto It = TypedEntries.insert_or_assign(Key, std::move(Value)).first;
        return *std::any_cast<FValue>(&It->second);
    }

    template <typename T>
    [[nodiscard]] T* Find() noexcept
    {
        using FValue = std::decay_t<T>;
        const auto It = TypedEntries.find(std::type_index(typeid(FValue)));
        return (It != TypedEntries.end()) ? std::any_cast<FValue>(&It->second) : nullptr;
    }

    template <typename T>
    [[nodiscard]] const T* Find() const noexcept
    {
        using FValue = std::decay_t<T>;
        const auto It = TypedEntries.find(std::type_index(typeid(FValue)));
        return (It != TypedEntries.end()) ? std::any_cast<const FValue>(&It->second) : nullptr;
    }

    template <typename T>
    [[nodiscard]] bool Contains() const noexcept
    {
        using FValue = std::decay_t<T>;
        return TypedEntries.find(std::type_index(typeid(FValue))) != TypedEntries.end();
    }

    [[nodiscard]] std::size_t GetTextureCount() const noexcept { return Textures.size(); }
    [[nodiscard]] std::size_t GetBufferCount() const noexcept  { return Buffers.size(); }
    [[nodiscard]] std::size_t GetTypedEntryCount() const noexcept { return TypedEntries.size(); }

private:
    struct FTransparentStringHash
    {
        using is_transparent = void;

        [[nodiscard]] std::size_t operator()(std::string_view S) const noexcept
        {
            return std::hash<std::string_view>{}(S);
        }
        [[nodiscard]] std::size_t operator()(const std::string& S) const noexcept
        {
            return std::hash<std::string_view>{}(S);
        }
    };

    struct FTransparentStringEq
    {
        using is_transparent = void;

        [[nodiscard]] bool operator()(std::string_view A, std::string_view B) const noexcept
        {
            return A == B;
        }
    };

    std::unordered_map<std::string, FRDGTextureHandle, FTransparentStringHash, FTransparentStringEq> Textures;
    std::unordered_map<std::string, FRDGBufferHandle, FTransparentStringHash, FTransparentStringEq>  Buffers;
    std::vector<std::type_index> Borrowed, Required;
    std::unordered_map<std::type_index, std::any>                                                    TypedEntries;
};

} // namespace Maho
