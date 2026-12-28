// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <SceneFeature/SceneComposition.h>
#include <SceneFeature/SceneFeature.h>

namespace Maho
{
// Builder valid only during the project callback. Values are copied. No ECS
// pointers, runtime handles, borrowed services or non-owning views in input.
class FSceneRow final
{
public:
    FSceneRow(const FSceneRow&) = delete;
    FSceneRow& operator=(const FSceneRow&) = delete;

    // Definition owns this entire column. Other features should read it.
    template<CComponent T>
    [[nodiscard]] bool Set(const T& Value) { return Append(Value, 0); }

    // A default for new entities. Existing state belongs to gameplay.
    // Changing its schema requires an explicit migration outside this apply.
    template<CComponent T>
    [[nodiscard]] bool Seed(const T& Value, std::uint32_t Version = 1)
    {
        if (!Version) { return Valid = false; }
        return Append(Value, Version);
    }

private:
    template <ESpaceDimType> friend class TSceneAssembly;
    FSceneRow() = default;
    struct FEntry
    {
        FComponentTypeDesc Desc;
        std::uint32_t StateVersion;
        std::vector<std::byte> Bytes;
    };
    std::vector<FEntry> Entries;
    bool Valid = true;
    template<CComponent T>
    bool Append(const T& Value, std::uint32_t Version)
    {
        static_assert(!std::is_pointer_v<T>);
        const auto Desc = MakeComponentDesc<T>();
        for (const auto& Item : Entries)
            if (Item.Desc.TypeId == Desc.TypeId) { return Valid = false; }
        const auto Bytes = std::as_bytes(std::span(&Value, 1)).first(Desc.Size);
        Entries.push_back({Desc, Version, {Bytes.begin(), Bytes.end()}});
        return Valid;
    }
};

// Pure projection of a single node. A role target is a persistent GUID, even
// for a forward reference. Reject unrecognised project data explicitly.
using FSceneBinder = std::function<bool(const FScenePlanNode&, FSceneRow&)>;

struct FSceneAssemblyStats
{
    std::size_t Created{}, Updated{}, Removed{}, Unchanged{}, Edits{};
};

// One live placement in one world. Driver only, at a structural sync point.
// The world owns the entities. Explicitly Unload before reusing this object,
// or discard it together with its world / streamed partition. No service or
// project function is retained. Project component types must outlive the world.
template<ESpaceDimType Dim>
class TSceneAssembly final
{
public:
    TSceneAssembly() = default;
    ~TSceneAssembly() { if (World) { World->erase(Previous.Instance()); } }
    TSceneAssembly(const TSceneAssembly&) = delete;
    TSceneAssembly& operator=(const TSceneAssembly&) = delete;

    // The binder need only run for changed definitions. Bump PolicyVersion
    // when the projection itself changes. Failure preserves the live instance.
    [[nodiscard]] bool Apply(TSceneFeature<Dim>& Scene, const FScenePlan& Plan,
        const FSceneBinder& Bind, std::string& Error, FChunkGroupId Group = KGlobalChunkGroup,
        std::uint64_t PolicyVersion = 1);
    [[nodiscard]] bool Unload(TSceneFeature<Dim>& Scene, std::string& Error);
    [[nodiscard]] FSceneAssemblyStats Stats() const noexcept { return Last; }

private:
    struct FColumn
    {
        const void* Id;
        std::uint32_t StateVersion;
    };
    struct FRecord
    {
        FEntity Entity;
        FEntity Parent;
        std::vector<FColumn> Columns;
        std::uint32_t Depth{};
    };
    FScenePlan Previous;
    std::vector<FRecord> Live; // dense, indexed like Previous.Nodes()
    FSceneAssemblyStats Last{};
    std::shared_ptr<typename TSceneFeature<Dim>::FPlacements> World;
    std::uint64_t CheckedVersion{};
    std::uint64_t CheckedLifecycle{};
    FChunkGroupId Partition{};
    std::uint64_t Policy{};
    bool Applying = false;

    bool Commit(TSceneFeature<Dim>& Scene, const FScenePlan* Plan, const FSceneBinder& Bind,
        std::string& Error, FChunkGroupId Group, std::uint64_t PolicyVersion);
};
} // namespace Maho
