// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/AssetTypes.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace Maho::Gameplay
{
struct FMeshMaterialOverride
{
    std::uint32_t Slot = 0;
    FAssetGuid Material{};
    bool operator==(const FMeshMaterialOverride&) const noexcept = default;
};

// Value semantics. Copies retain immutable, sorted sparse bindings. Only the
// producer allocates them. Its code must outlive the last snapshot, as for
// other data published through IRenderScene. Empty overrides cost no allocation.
class FMeshMaterialOverrides
{
    using FEntries = std::vector<FMeshMaterialOverride>;

public:
    [[nodiscard]] std::size_t Size() const noexcept { return Entries ? Entries->size() : 0; }

    // Only queries explicit overrides. Resolve checks the mesh and its defaults.
    [[nodiscard]] FAssetGuid GetMaterial(std::uint32_t Slot) const noexcept
    {
        if (!Entries) { return {}; }
        auto It = Find(Slot);
        return It != Entries->end() && It->Slot == Slot ? It->Material : FAssetGuid{};
    }

    // For projects that create or replace many slots together. Duplicates or
    // invalid entries reject the entire operation and retain the previous value.
    [[nodiscard]] bool Assign(std::span<const FMeshMaterialOverride> Values) noexcept
    try
    {
        if (Values.empty()) { Entries.reset(); return true; }
        if (Values.size() > KMaxMeshMaterialSlots) { return false; }
        FEntries Sorted(Values.begin(), Values.end());
        std::ranges::sort(Sorted, {}, &FMeshMaterialOverride::Slot);
        std::uint32_t Last = KMaxMeshMaterialSlots;
        for (const auto& V : Sorted)
        {
            if (V.Slot >= KMaxMeshMaterialSlots || V.Slot == Last || !V.Material.IsValid()) { return false; }
            Last = V.Slot;
        }
        if (!Entries || *Entries != Sorted) { Entries = std::make_shared<const FEntries>(std::move(Sorted)); }
        return true;
    }
    catch (...) { return false; }

    [[nodiscard]] bool SetMaterial(std::uint32_t Slot, FAssetGuid Id) noexcept
    {
        return Id.IsValid() && Edit(Slot, Id);
    }

    [[nodiscard]] bool ClearMaterial(std::uint32_t Slot) noexcept { return Edit(Slot, {}); }

    // A mesh can be streamed in after its instance. Check the actual layout
    // before drawing. An override for an unknown slot invalidates the binding.
    [[nodiscard]] bool Fits(std::size_t SlotCount) const noexcept
    {
        return SlotCount <= KMaxMeshMaterialSlots && (!Entries || Entries->back().Slot < SlotCount);
    }

    // The pipeline selects the LOD and supplies the submesh's material slot.
    // A missing default without an override or a bad binding yields no material.
    [[nodiscard]] FAssetGuid Resolve(std::uint32_t Slot, std::span<const FMeshMaterialSlot> Slots) const noexcept
    {
        if (Slot >= Slots.size() || !Fits(Slots.size())) { return {}; }
        const auto Id = GetMaterial(Slot);
        return Id.IsValid() ? Id : Slots[Slot].DefaultMaterial;
    }

    bool operator==(const FMeshMaterialOverrides& Other) const noexcept
    {
        return Entries == Other.Entries || (Entries && Other.Entries && *Entries == *Other.Entries);
    }

private:
    [[nodiscard]] FEntries::const_iterator Find(std::uint32_t Slot) const noexcept
    {
        return std::ranges::lower_bound(*Entries, Slot, {}, &FMeshMaterialOverride::Slot);
    }

    bool Edit(std::uint32_t Slot, FAssetGuid Id) noexcept
    try
    {
        if (Slot >= KMaxMeshMaterialSlots) { return false; }
        const auto Previous = GetMaterial(Slot);
        if (Previous == Id) { return true; }
        if (!Id.IsValid() && Size() == 1) { Entries.reset(); return true; }
        FEntries Next;
        Next.reserve(Size() + (Previous.IsValid() ? 0 : 1));
        if (Entries) { Next.assign(Entries->begin(), Entries->end()); }
        auto It = std::ranges::lower_bound(Next, Slot, {}, &FMeshMaterialOverride::Slot);
        if (!Id.IsValid()) { Next.erase(It); }
        else if (Previous.IsValid()) { It->Material = Id; }
        else { Next.insert(It, FMeshMaterialOverride{Slot, Id}); }
        Entries = std::make_shared<const FEntries>(std::move(Next));
        return true;
    }
    catch (...) { return false; }

    std::shared_ptr<const FEntries> Entries;
};
} // namespace Maho::Gameplay
