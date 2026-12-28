// Copyright (c) 2026 Maho Engine contributors.
#include "ArchetypeStorage.h"

#include <Core/Memory/Memory.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <tuple>

namespace Maho::EcsDetail
{
namespace
{
// Every live slot can be released by a partition unload. Reserve the return
// path before publishing new entities, never after the first tombstone.
template<class T>
void ReserveSlots(std::vector<T>& Items, std::size_t Required)
{
    if (Required > Items.capacity())
    {
        Items.reserve(std::max(Required, Items.capacity() + Items.capacity() / 2));
    }
}

// Zero reports exhaustion. Wrapping to one could revive a handle from any registry.
[[nodiscard]] constexpr std::uint32_t NextGeneration(std::uint32_t Last) noexcept
{
    return Last == UINT32_MAX ? 0u : Last + 1u;
}
static_assert(NextGeneration(0u) == 1u && NextGeneration(UINT32_MAX - 1u) == UINT32_MAX
    && NextGeneration(UINT32_MAX) == 0u);

// Distinct indices share a batch. Only first use and reuse within that batch
// need to reserve a generation from the cross-registry counter.
[[nodiscard]] std::uint32_t NewGeneration() noexcept
{
    static std::atomic<std::uint32_t> Last{0};
    auto Previous = Last.load(std::memory_order_relaxed);
    while (const auto Next = NextGeneration(Previous))
    {
        if (Last.compare_exchange_weak(Previous, Next, std::memory_order_relaxed)) { return Next; }
    }
    return 0u;
}

[[nodiscard]] std::size_t AlignUp(std::size_t Value, std::size_t Alignment) noexcept
{
    if (Alignment <= 1u) { return Value; }
    return ((Value + Alignment - 1u) / Alignment) * Alignment;
}

[[nodiscard]] bool IsPowerOfTwo(std::uint32_t Value) noexcept
{
    return Value != 0u && (Value & (Value - 1u)) == 0u;
}

struct FChunkHeader
{
    const FArchetype* Archetype = nullptr;
    FChunk*           Chunk     = nullptr;
};

} // namespace

FChunk::~FChunk()
{
    FreeMemory();
}

bool FChunk::AllocateMemory() noexcept
{
    if (Memory != nullptr)
    {
        return true;
    }
    void* Raw = FMemory::Malloc(KChunkBytes, KChunkAlignment);
    if (Raw == nullptr)
    {
        return false;
    }
    Memory = static_cast<std::byte*>(Raw);
    std::memset(Memory, 0, KChunkBytes);
    return true;
}

void FChunk::FreeMemory() noexcept
{
    if (Memory != nullptr)
    {
        FMemory::Free(Memory, KChunkBytes, KChunkAlignment);
        Memory = nullptr;
    }
}

CArchetypeStorage::CArchetypeStorage()
{
    // Archetype 0 is always the empty archetype (entities with zero components).
    (void)GetOrCreateArchetype({});
}

// Member destruction frees chunks without allocating tombstones or free-list entries.
CArchetypeStorage::~CArchetypeStorage() = default;

bool CArchetypeStorage::RegisterComponent(const FComponentTypeDesc& Desc)
{
    if (Desc.TypeId == nullptr)
    {
        return false;
    }
    // Every row, including those after the first, must meet the alignment requirement.
    if (!IsPowerOfTwo(Desc.Alignment) || Desc.Alignment > KChunkAlignment
        || Desc.Size % Desc.Alignment != 0 || (Desc.Size == 0 && Desc.Alignment != 1))
    {
        return false;
    }
    if (Desc.Size > (KChunkBytes / 2u))
    {
        return false;
    }

    auto It = Components.find(Desc.TypeId);
    if (It != Components.end())
    {
        return It->second.Size == Desc.Size && It->second.Alignment == Desc.Alignment;
    }

    FComponentRecord Rec{};
    Rec.TypeId      = Desc.TypeId;
    Rec.Size        = Desc.Size;
    Rec.Alignment   = Desc.Alignment;
    Rec.Name        = std::string(Desc.Name);
    Components.emplace(Desc.TypeId, std::move(Rec));
    return true;
}

bool CArchetypeStorage::IsComponentRegistered(const void* TypeId) const noexcept
{
    return TypeId != nullptr && Components.find(TypeId) != Components.end();
}

std::string_view CArchetypeStorage::GetComponentName(const void* TypeId) const noexcept
{
    if (TypeId == nullptr) { return {}; }
    const auto It = Components.find(TypeId);
    return (It != Components.end()) ? std::string_view(It->second.Name) : std::string_view{};
}

std::uint8_t* CArchetypeStorage::GetOrCreateLedgerToken(const void* TypeId)
{
    if (TypeId == nullptr) { return nullptr; }
    return &LedgerTokens[TypeId];
}

FArchetype* CArchetypeStorage::GetOrCreateArchetype(const std::vector<const void*>& SortedTypes)
{
    for (const auto& Arch : Archetypes)
    {
        if (Arch->SortedTypes == SortedTypes)
        {
            return Arch.get();
        }
    }

    if (Archetypes.size() >= UINT32_MAX) { return nullptr; }
    auto Arch = std::make_unique<FArchetype>();
    Arch->Id          = static_cast<std::uint32_t>(Archetypes.size());
    Arch->SortedTypes = SortedTypes;
    Arch->Sizes.reserve(SortedTypes.size());
    Arch->Alignments.reserve(SortedTypes.size());
    Arch->ColumnOffsets.resize(SortedTypes.size(), 0);

    std::size_t BytesPerEntity = sizeof(FEntity);
    for (std::size_t I = 0; I < SortedTypes.size(); ++I)
    {
        const FComponentRecord& Rec = Components.at(SortedTypes[I]);
        Arch->Sizes.push_back(Rec.Size);
        Arch->Alignments.push_back(Rec.Alignment);
        Arch->TypeToColumn.emplace(SortedTypes[I], I);
        BytesPerEntity += Rec.Size;
    }

    // Reserve leading header space for FChunkHeader so GetColumnDataStatic can resolve without extra maps.
    const std::size_t DataStart = AlignUp(sizeof(FChunkHeader), alignof(FEntity));
    const std::size_t Usable    = KChunkBytes - DataStart;

    std::uint32_t Cap = static_cast<std::uint32_t>(Usable / std::max<std::size_t>(BytesPerEntity, sizeof(FEntity)));
    while (Cap > 0)
    {
        std::size_t Cursor = DataStart + static_cast<std::size_t>(Cap) * sizeof(FEntity);
        bool bFits = true;
        for (std::size_t I = 0; I < SortedTypes.size(); ++I)
        {
            if (Arch->Sizes[I] == 0)
            {
                Arch->ColumnOffsets[I] = 0;
                continue;
            }
            Cursor = AlignUp(Cursor, Arch->Alignments[I]);
            Arch->ColumnOffsets[I] = Cursor;
            Cursor += static_cast<std::size_t>(Cap) * Arch->Sizes[I];
            if (Cursor > KChunkBytes)
            {
                bFits = false;
                break;
            }
        }
        if (bFits)
        {
            break;
        }
        --Cap;
    }
    // A legal component can still be part of a layout that cannot fit the header,
    // entity and aligned columns. Never publish that partially computed layout.
    if (!Cap) { return nullptr; }
    Arch->ChunkCapacity = Cap;
    Archetypes.push_back(std::move(Arch));
    return Archetypes.back().get();
}

bool CArchetypeStorage::AllocateRow(FArchetype& Arch, FChunkGroupId Group,
    std::size_t& OutChunkIdx, std::uint32_t& OutRow)
{
    auto It = Arch.Groups.find(Group);
    if (It != Arch.Groups.end() && It->second.NonFull)
    {
        auto& Ch = *It->second.NonFull;
        OutChunkIdx = Ch.Index;
        OutRow = Ch.Count++;
        if (Ch.Count == Ch.Capacity) { It->second.Unlink(Ch); }
        return true;
    }

    auto NewChunk = std::make_unique<FChunk>();
    if (!NewChunk->AllocateMemory())
    {
        return false;
    }

    NewChunk->ArchetypeId   = Arch.Id;
    NewChunk->Capacity      = Arch.ChunkCapacity;
    NewChunk->Count         = 1;
    NewChunk->ChunkGroup    = Group;
    NewChunk->bActive       = (InactiveGroups.find(Group) == InactiveGroups.end());
    NewChunk->ColumnOffsets = Arch.ColumnOffsets;
    NewChunk->LastWriteFrames.assign(Arch.SortedTypes.size(), CurrentFrame);
    NewChunk->LastWriteVersions.assign(Arch.SortedTypes.size(), WriteVersion + 1u);

    auto* Header      = reinterpret_cast<FChunkHeader*>(NewChunk->Memory);
    Header->Archetype = &Arch;
    Header->Chunk     = NewChunk.get();

    const std::size_t NewIdx = Arch.Chunks.size();
    NewChunk->Index = NewIdx;
    Arch.Chunks.push_back(std::move(NewChunk));
    try
    {
        auto& GroupChunks = Arch.Groups[Group];
        ++GroupChunks.Count;
        if (Arch.ChunkCapacity > 1) { GroupChunks.Link(*Arch.Chunks[NewIdx]); }
    }
    catch (...)
    {
        Arch.Chunks.pop_back();
        throw;
    }
    ++TotalChunkCount;

    OutChunkIdx = NewIdx;
    OutRow      = 0;
    return true;
}

void CArchetypeStorage::RemoveRowSwapBack(FArchetype& Arch, std::size_t ChunkIdx, std::uint32_t Row) noexcept
{
    FChunk& Ch = *Arch.Chunks[ChunkIdx];
    const std::size_t DataStart = AlignUp(sizeof(FChunkHeader), alignof(FEntity));
    auto* EntArr = reinterpret_cast<FEntity*>(Ch.Memory + DataStart);

    const std::uint32_t LastRow = Ch.Count - 1u;
    if (Row != LastRow)
    {
        const FEntity Moved = EntArr[LastRow];
        EntArr[Row]         = Moved;
        for (std::size_t Col = 0; Col < Arch.SortedTypes.size(); ++Col)
        {
            const std::uint32_t Sz = Arch.Sizes[Col];
            if (Sz == 0) { continue; }
            std::byte* Base = Ch.ColumnPtr(Col);
            std::memcpy(Base + static_cast<std::size_t>(Row) * Sz,
                        Base + static_cast<std::size_t>(LastRow) * Sz, Sz);
        }
        EntitySlots[Moved.Index].Row = Row;
    }

    --Ch.Count;
    if (Ch.Count == 0)
    {
        auto Group = Arch.Groups.find(Ch.ChunkGroup);
        if (Ch.Capacity > 1) { Group->second.Unlink(Ch); }
        if (--Group->second.Count == 0) { Arch.Groups.erase(Group); }
        const std::size_t LastChunkIdx = Arch.Chunks.size() - 1u;
        if (ChunkIdx != LastChunkIdx)
        {
            Arch.Chunks[ChunkIdx] = std::move(Arch.Chunks[LastChunkIdx]);
            FChunk& MovedChunk = *Arch.Chunks[ChunkIdx];
            MovedChunk.Index = ChunkIdx;
            auto* MovedEnts    = reinterpret_cast<FEntity*>(MovedChunk.Memory + DataStart);
            for (std::uint32_t R = 0; R < MovedChunk.Count; ++R)
            {
                EntitySlots[MovedEnts[R].Index].ChunkIndex = ChunkIdx;
            }
        }
        Arch.Chunks.pop_back();
        --TotalChunkCount;
    }
    else if (Ch.Count == Ch.Capacity - 1u)
    {
        Arch.Groups.find(Ch.ChunkGroup)->second.Link(Ch);
    }
}

void CArchetypeStorage::EmitEntityDestroyEvents(const FArchetype& Arch, FEntity Entity, FChunkGroupId Group) noexcept
{
    for (const void* TypeId : Arch.SortedTypes)
    {
        LifecycleRing.Push(EEcsLifecycleEventType::ComponentRemoved, Entity, TypeId, Group);
    }
    LifecycleRing.Push(EEcsLifecycleEventType::EntityDestroyed, Entity, nullptr, Group);
}

// Preparation appends only to unused rows. Live rows, their slots, timestamps
// and event cursors remain untouched until every fallible operation has passed.
struct CArchetypeStorage::FEditBatch
{
    CArchetypeStorage& Storage;
    const std::size_t OriginalLayouts;
    std::vector<const void*> NewComponents;
    std::vector<FEntitySlot> Destinations;
    std::vector<FEntitySlot> OldRows;
    std::vector<std::byte> InPlaceBytes;
    std::size_t Creates = 0;
    std::size_t Destroys = 0;
    bool HasChanges = false;
    bool HasResolvers = false;
    bool Committed = false;

    explicit FEditBatch(CArchetypeStorage& Owner) noexcept
        : Storage(Owner), OriginalLayouts(Owner.Archetypes.size()) {}

    ~FEditBatch()
    {
        if (Committed) { return; }
        // Reverse allocation order means each reserved row is still its chunk's
        // tail and each newly emptied chunk is its archetype's tail.
        for (auto It = Destinations.rbegin(); It != Destinations.rend(); ++It)
        {
            if (It->bAlive)
            {
                Storage.RemoveRowSwapBack(*Storage.Archetypes[It->ArchetypeId], It->ChunkIndex, It->Row);
            }
        }
        while (Storage.Archetypes.size() > OriginalLayouts) { Storage.Archetypes.pop_back(); }
        for (const void* Type : NewComponents) { Storage.Components.erase(Type); }
    }

    bool PrepareRow(const FEcsEntityEdit& Edit, FEntitySlot& Destination, std::vector<const void*>& Types)
    {
        const bool Create = Edit.Target == KInvalidEntity;
        const FEntitySlot* Source = Create ? nullptr : &Storage.EntitySlots[Edit.Target.Index];
        const FArchetype* Old = Source ? Storage.Archetypes[Source->ArchetypeId].get() : nullptr;
        if (Edit.bDestroy)
        {
            if (Create || !Edit.Writes.empty() || !Edit.RemoveTypes.empty()) { return false; }
            OldRows.push_back(*Source);
            ++Destroys;
            HasChanges = true;
            return true;
        }

        if (Edit.Writes.size() > KMaxArchetypeComponents || Edit.RemoveTypes.size() > KMaxArchetypeComponents)
        {
            return false;
        }
        bool Move = Create || !Edit.RemoveTypes.empty();
        for (auto It = Edit.Writes.begin(); It != Edit.Writes.end(); ++It)
        {
            const auto& Desc = It->Desc;
            HasResolvers |= It->Resolve != nullptr;
            if (!Desc.TypeId || It->Bytes.size() != Desc.Size) { return false; }
            for (auto Prev = Edit.Writes.begin(); Prev != It; ++Prev)
            {
                if (Prev->Desc.TypeId == Desc.TypeId) { return false; }
            }
            if (std::find(Edit.RemoveTypes.begin(), Edit.RemoveTypes.end(), Desc.TypeId) != Edit.RemoveTypes.end())
            {
                return false;
            }
            if (!Storage.IsComponentRegistered(Desc.TypeId)) { NewComponents.push_back(Desc.TypeId); }
            if (!Storage.RegisterComponent(Desc)) { return false; }
            if (!Old || !Old->HasType(Desc.TypeId)) { Move = true; }
        }
        HasChanges |= Move || !Edit.Writes.empty();
        if (!Move)
        {
            // Snapshot only supplied values. A caller may swap existing values
            // or borrow a column from an entity destroyed in the same batch.
            for (const auto& Write : Edit.Writes)
            {
                if (!Write.Bytes.empty())
                {
                    InPlaceBytes.insert(InPlaceBytes.end(), Write.Bytes.begin(), Write.Bytes.end());
                }
            }
            return true;
        }

        Types.clear();
        if (Old) { Types = Old->SortedTypes; }
        for (const void* Type : Edit.RemoveTypes)
        {
            const auto It = std::find(Types.begin(), Types.end(), Type);
            if (It == Types.end()) { return false; }
            Types.erase(It);
        }
        for (const auto& Write : Edit.Writes)
        {
            if (!Old || !Old->HasType(Write.Desc.TypeId)) { Types.push_back(Write.Desc.TypeId); }
        }
        if (Types.size() > KMaxArchetypeComponents) { return false; }
        std::sort(Types.begin(), Types.end());
        auto* Layout = Storage.GetOrCreateArchetype(Types);
        if (!Layout) { return false; }
        const auto Group = Old ? Old->Chunks[Source->ChunkIndex]->ChunkGroup : Edit.CreateGroup;
        if (!Storage.AllocateRow(*Layout, Group, Destination.ChunkIndex, Destination.Row)) { return false; }
        Destination.ArchetypeId = Layout->Id;
        Destination.bAlive = true;
        if (Source) { OldRows.push_back(*Source); }
        else { ++Creates; }

        auto& Chunk = *Layout->Chunks[Destination.ChunkIndex];
        for (std::size_t Col = 0; Col < Types.size(); ++Col)
        {
            const auto Size = Layout->Sizes[Col];
            if (!Size) { continue; }
            const auto Write = std::find_if(Edit.Writes.begin(), Edit.Writes.end(),
                [Type = Types[Col]](const auto& W) { return W.Desc.TypeId == Type; });
            const void* From = Write != Edit.Writes.end() ? Write->Bytes.data()
                : Storage.GetComponentConst(Edit.Target, Types[Col]);
            std::memcpy(Chunk.ColumnPtr(Col) + static_cast<std::size_t>(Destination.Row) * Size, From, Size);
        }
        return true;
    }

    bool Prepare(std::span<const FEcsEntityEdit> Edits)
    {
        std::vector<std::uint32_t> Targets;
        for (const auto& Edit : Edits)
        {
            if (Edit.Target == KInvalidEntity) { continue; }
            if (Edit.CreateGroup != KGlobalChunkGroup || !Storage.IsAlive(Edit.Target)) { return false; }
            Targets.push_back(Edit.Target.Index);
        }
        std::sort(Targets.begin(), Targets.end());
        if (std::adjacent_find(Targets.begin(), Targets.end()) != Targets.end()) { return false; }

        Destinations.resize(Edits.size());
        std::vector<const void*> Types;
        for (std::size_t I = 0; I < Edits.size(); ++I)
        {
            if (!PrepareRow(Edits[I], Destinations[I], Types)) { return false; }
        }

        // Descending locations ensure swap-back can move only final rows.
        // Neither a row nor a chunk pending removal can change its address.
        std::sort(OldRows.begin(), OldRows.end(), [](const FEntitySlot& A, const FEntitySlot& B) noexcept
        {
            return std::tie(A.ArchetypeId, A.ChunkIndex, A.Row) > std::tie(B.ArchetypeId, B.ChunkIndex, B.Row);
        });

        auto& Free = Storage.FreeEntityIndices;
        auto& Slots = Storage.EntitySlots;
        const auto Reused = std::min(Creates, Free.size());
        if (Creates - Reused > UINT32_MAX - Slots.size()) { return false; }
        const auto Required = Slots.size() + (Creates - Reused);
        ReserveSlots(Slots, Required);
        ReserveSlots(Free, Required);

        bool NeedGeneration = Creates && !Storage.CurrentGeneration;
        for (std::size_t I = Free.size() - Reused; I < Free.size(); ++I)
        {
            NeedGeneration |= Slots[Free[I]].Generation == Storage.CurrentGeneration;
        }
        if (NeedGeneration)
        {
            // One generation suffices for all distinct indices.
            const auto Next = NewGeneration();
            if (!Next) { return false; }
            Storage.CurrentGeneration = Next;
        }
        return true;
    }

    void AssignHandles(std::span<const FEcsEntityEdit> Edits, std::span<FEntity> Out) const noexcept
    {
        const auto& Free = Storage.FreeEntityIndices;
        auto Remaining = Free.size();
        auto Next = Storage.EntitySlots.size();
        // Claim only indices that were free before the batch. A destruction in
        // this batch cannot accidentally retarget a subsequent edit.
        for (std::size_t I = 0; I < Edits.size(); ++I)
        {
            const auto& Edit = Edits[I];
            if (Edit.Target != KInvalidEntity)
            {
                Out[I] = Edit.bDestroy ? KInvalidEntity : Edit.Target;
                continue;
            }
            const auto Index = Remaining ? Free[--Remaining] : static_cast<std::uint32_t>(Next++);
            Out[I] = {Index, Storage.CurrentGeneration};
        }
    }

    bool ResolveRows(std::span<const FEcsEntityEdit> Edits)
    {
        if (!HasResolvers) { return true; }
        std::vector<FEntity> Handles(Edits.size());
        AssignHandles(Edits, Handles);
        std::size_t Offset = 0;
        for (std::size_t I = 0; I != Edits.size(); ++I)
        {
            const auto& Dest = Destinations[I];
            for (const auto& Write : Edits[I].Writes)
            {
                const auto Size = Write.Desc.Size;
                std::span<std::byte> Row;
                if (!Dest.bAlive)
                {
                    Row = std::span(InPlaceBytes).subspan(Offset, Size);
                    Offset += Size;
                }
                else if (Write.Resolve && Size)
                {
                    const auto& Layout = *Storage.Archetypes[Dest.ArchetypeId];
                    auto& Chunk = *Layout.Chunks[Dest.ChunkIndex];
                    auto* Column = Chunk.ColumnPtr(Layout.FindColumn(Write.Desc.TypeId));
                    Row = {Column + static_cast<std::size_t>(Dest.Row) * Size, Size};
                }
                if (Write.Resolve && !Write.Resolve(Write.Context, Handles, Row)) { return false; }
            }
        }
        return true;
    }

    void Commit(std::span<const FEcsEntityEdit> Edits, std::span<FEntity> Out) noexcept
    {
        auto& Slots = Storage.EntitySlots;
        auto& Free = Storage.FreeEntityIndices;
        AssignHandles(Edits, Out);
        const auto Reused = std::min(Creates, Free.size());
        Free.resize(Free.size() - Reused);
        Slots.resize(Slots.size() + (Creates - Reused));

        const auto Version = HasChanges ? Storage.MarkColumns() : Storage.WriteVersion;
        const auto DataStart = AlignUp(sizeof(FChunkHeader), alignof(FEntity));
        std::size_t Offset = 0;
        for (std::size_t I = 0; I < Edits.size(); ++I)
        {
            const auto& Edit = Edits[I];
            if (Edit.bDestroy)
            {
                auto& Slot = Slots[Edit.Target.Index];
                const auto& Arch = *Storage.Archetypes[Slot.ArchetypeId];
                Storage.EmitEntityDestroyEvents(Arch, Edit.Target, Arch.Chunks[Slot.ChunkIndex]->ChunkGroup);
                Slot.bAlive = false;
                Free.push_back(Edit.Target.Index);
                continue;
            }
            auto& Slot = Slots[Out[I].Index];
            if (Destinations[I].bAlive)
            {
                Slot = Destinations[I];
                Slot.Generation = Out[I].Generation;
                auto& Ch = *Storage.Archetypes[Slot.ArchetypeId]->Chunks[Slot.ChunkIndex];
                reinterpret_cast<FEntity*>(Ch.Memory + DataStart)[Slot.Row] = Out[I];
                std::fill(Ch.LastWriteFrames.begin(), Ch.LastWriteFrames.end(), Storage.CurrentFrame);
                std::fill(Ch.LastWriteVersions.begin(), Ch.LastWriteVersions.end(), Version);
                for (const void* Type : Edit.RemoveTypes)
                {
                    Storage.LifecycleRing.Push(EEcsLifecycleEventType::ComponentRemoved, Edit.Target, Type, Ch.ChunkGroup);
                }
                continue;
            }
            auto& Arch = *Storage.Archetypes[Slot.ArchetypeId];
            auto& Ch = *Arch.Chunks[Slot.ChunkIndex];
            for (const auto& Write : Edit.Writes)
            {
                const auto Col = Arch.FindColumn(Write.Desc.TypeId);
                const auto Size = Write.Desc.Size;
                Ch.LastWriteFrames[Col] = Storage.CurrentFrame;
                Ch.LastWriteVersions[Col] = Version;
                if (!Size) { continue; }
                std::memcpy(Ch.ColumnPtr(Col) + static_cast<std::size_t>(Slot.Row) * Size, InPlaceBytes.data() + Offset, Size);
                Offset += Size;
            }
        }
        for (const auto& Old : OldRows)
        {
            Storage.RemoveRowSwapBack(*Storage.Archetypes[Old.ArchetypeId], Old.ChunkIndex, Old.Row);
        }
        Storage.LiveEntityCount += Creates;
        Storage.LiveEntityCount -= Destroys;
        Committed = true;
    }
};

bool CArchetypeStorage::ApplyBatch(std::span<const FEcsEntityEdit> Edits, std::span<FEntity> OutEntities) noexcept
{
    if (Edits.size() != OutEntities.size()) { return false; }
    if (Edits.empty()) { return true; }
    try
    {
        FEditBatch Batch(*this);
        if (!Batch.Prepare(Edits) || !Batch.ResolveRows(Edits)) { return false; }
        Batch.Commit(Edits, OutEntities);
        return true;
    }
    catch (...) { return false; }
}

FEntity CArchetypeStorage::CreateEntity(FChunkGroupId ChunkGroup,
    std::span<const FComponentTypeDesc> Types,
    std::span<const void* const> InitialData)
{
    if (!InitialData.empty() && InitialData.size() != Types.size())
    {
        return KInvalidEntity;
    }
    if (Types.size() > KMaxArchetypeComponents)
    {
        return KInvalidEntity;
    }

    std::vector<const void*> SortedTypes;
    SortedTypes.reserve(Types.size());
    std::unordered_map<const void*, const void*> InitMap;
    for (std::size_t I = 0; I < Types.size(); ++I)
    {
        if (!RegisterComponent(Types[I]))
        {
            return KInvalidEntity;
        }
        if (InitMap.find(Types[I].TypeId) != InitMap.end())
        {
            // Duplicate component in same CreateEntity call: reject cleanly.
            return KInvalidEntity;
        }
        SortedTypes.push_back(Types[I].TypeId);
        InitMap.emplace(Types[I].TypeId, InitialData.empty() ? nullptr : InitialData[I]);
    }
    std::sort(SortedTypes.begin(), SortedTypes.end());

    auto* Layout = GetOrCreateArchetype(SortedTypes);
    if (!Layout) { return KInvalidEntity; }
    FArchetype& Arch = *Layout;

    // Reject exhausted identities before consuming a free index or a chunk row.
    // Clear() also requires the slot count itself to fit in uint32_t.
    const bool Reuse = !FreeEntityIndices.empty();
    if (!Reuse && (EntitySlots.size() >= UINT32_MAX || EntitySlots.size() == EntitySlots.max_size()))
    {
        return KInvalidEntity;
    }
    const auto EntityIdx = Reuse ? FreeEntityIndices.back() : static_cast<std::uint32_t>(EntitySlots.size());
    if (!CurrentGeneration || (Reuse && EntitySlots[EntityIdx].Generation == CurrentGeneration))
    {
        const auto Next = NewGeneration();
        if (!Next) { return KInvalidEntity; }
        CurrentGeneration = Next;
    }
    if (!Reuse)
    {
        ReserveSlots(FreeEntityIndices, EntitySlots.size() + 1);
        EntitySlots.emplace_back();
    }
    std::size_t   ChunkIdx = 0;
    std::uint32_t Row      = 0;
    try
    {
        if (!AllocateRow(Arch, ChunkGroup, ChunkIdx, Row))
        {
            if (!Reuse) { EntitySlots.pop_back(); }
            return KInvalidEntity;
        }
    }
    catch (...)
    {
        if (!Reuse) { EntitySlots.pop_back(); }
        throw;
    }
    if (Reuse) { FreeEntityIndices.pop_back(); }

    FEntitySlot& Slot = EntitySlots[EntityIdx];
    Slot.Generation   = CurrentGeneration;
    Slot.ArchetypeId  = Arch.Id;
    Slot.ChunkIndex   = ChunkIdx;
    Slot.Row          = Row;
    Slot.bAlive       = true;

    const FEntity Entity{ EntityIdx, Slot.Generation };

    FChunk&           Ch        = *Arch.Chunks[ChunkIdx];
    const std::size_t DataStart = AlignUp(sizeof(FChunkHeader), alignof(FEntity));
    auto*             EntArr    = reinterpret_cast<FEntity*>(Ch.Memory + DataStart);
    EntArr[Row]                 = Entity;

    const std::uint64_t NextVer = MarkColumns();
    for (std::size_t Col = 0; Col < Arch.SortedTypes.size(); ++Col)
    {
        Ch.LastWriteFrames[Col]   = CurrentFrame;
        Ch.LastWriteVersions[Col] = NextVer;
        const std::uint32_t Sz = Arch.Sizes[Col];
        if (Sz == 0) { continue; }
        std::byte* Dst = Ch.ColumnPtr(Col) + static_cast<std::size_t>(Row) * Sz;
        const void* Src = InitMap[Arch.SortedTypes[Col]];
        if (Src != nullptr)
        {
            std::memcpy(Dst, Src, Sz);
        }
        else
        {
            std::memset(Dst, 0, Sz);
        }
    }

    ++LiveEntityCount;
    return Entity;
}

bool CArchetypeStorage::DestroyEntity(FEntity Entity)
{
    if (!IsAlive(Entity))
    {
        return false;
    }
    FEntitySlot&        Slot   = EntitySlots[Entity.Index];
    FArchetype&         Arch   = *Archetypes[Slot.ArchetypeId];
    const FChunkGroupId Group  = Arch.Chunks[Slot.ChunkIndex]->ChunkGroup;

    EmitEntityDestroyEvents(Arch, Entity, Group);
    RemoveRowSwapBack(Arch, Slot.ChunkIndex, Slot.Row);

    Slot.bAlive = false;
    FreeEntityIndices.push_back(Entity.Index);

    --LiveEntityCount;
    MarkColumns();
    return true;
}

bool CArchetypeStorage::IsAlive(FEntity Entity) const noexcept
{
    if (!Entity.IsValid() || Entity.Index >= EntitySlots.size())
    {
        return false;
    }
    const FEntitySlot& Slot = EntitySlots[Entity.Index];
    return Slot.bAlive && Slot.Generation == Entity.Generation;
}

void CArchetypeStorage::Clear()
{
    const std::size_t DataStart = AlignUp(sizeof(FChunkHeader), alignof(FEntity));
    for (auto& Arch : Archetypes)
    {
        for (auto& Ch : Arch->Chunks)
        {
            const auto* EntArr = reinterpret_cast<const FEntity*>(Ch->Memory + DataStart);
            for (std::uint32_t R = 0; R < Ch->Count; ++R)
            {
                EmitEntityDestroyEvents(*Arch, EntArr[R], Ch->ChunkGroup);
            }
        }
        Arch->Chunks.clear();
        Arch->Groups.clear();
    }

    for (std::uint32_t I = 0; I < EntitySlots.size(); ++I)
    {
        if (EntitySlots[I].bAlive)
        {
            EntitySlots[I].bAlive = false;
            FreeEntityIndices.push_back(I);
        }
    }

    InactiveGroups.clear();
    Singletons.clear();
    LiveEntityCount = 0;
    TotalChunkCount = 0;
    MarkColumns();
}

bool CArchetypeStorage::AddComponent(FEntity Entity, const FComponentTypeDesc& Desc, const void* Data)
{
    if (!IsAlive(Entity) || !RegisterComponent(Desc))
    {
        return false;
    }

    FEntitySlot& Slot    = EntitySlots[Entity.Index];
    FArchetype&  OldArch = *Archetypes[Slot.ArchetypeId];

    // If component already exists, overwrite in place.
    const std::size_t ExistingCol = OldArch.FindColumn(Desc.TypeId);
    if (ExistingCol != static_cast<std::size_t>(-1))
    {
        FChunk& Ch = *OldArch.Chunks[Slot.ChunkIndex];
        if (OldArch.Sizes[ExistingCol] > 0 && Data != nullptr)
        {
            std::memmove(Ch.ColumnPtr(ExistingCol) + static_cast<std::size_t>(Slot.Row) * OldArch.Sizes[ExistingCol],
                Data, OldArch.Sizes[ExistingCol]);
        }
        const std::uint64_t NextVer = MarkColumns();
        Ch.LastWriteFrames[ExistingCol]   = CurrentFrame;
        Ch.LastWriteVersions[ExistingCol] = NextVer;
        return true;
    }

    if (OldArch.SortedTypes.size() >= KMaxArchetypeComponents)
    {
        return false;
    }

    std::vector<const void*> NewTypes = OldArch.SortedTypes;
    NewTypes.push_back(Desc.TypeId);
    std::sort(NewTypes.begin(), NewTypes.end());

    auto* Layout = GetOrCreateArchetype(NewTypes);
    if (!Layout) { return false; }
    FArchetype&         NewArch   = *Layout;
    FArchetype&         SrcArch   = *Archetypes[Slot.ArchetypeId];
    const FChunkGroupId Group     = SrcArch.Chunks[Slot.ChunkIndex]->ChunkGroup;

    std::size_t   NewChunkIdx = 0;
    std::uint32_t NewRow      = 0;
    if (!AllocateRow(NewArch, Group, NewChunkIdx, NewRow))
    {
        return false;
    }

    FChunk&           SrcChunk  = *SrcArch.Chunks[Slot.ChunkIndex];
    FChunk&           DstChunk  = *NewArch.Chunks[NewChunkIdx];
    const std::size_t DataStart = AlignUp(sizeof(FChunkHeader), alignof(FEntity));
    reinterpret_cast<FEntity*>(DstChunk.Memory + DataStart)[NewRow] = Entity;

    const std::uint64_t NextVer = MarkColumns();
    for (std::size_t DstCol = 0; DstCol < NewArch.SortedTypes.size(); ++DstCol)
    {
        DstChunk.LastWriteFrames[DstCol]   = CurrentFrame;
        DstChunk.LastWriteVersions[DstCol] = NextVer;
        const std::uint32_t Sz = NewArch.Sizes[DstCol];
        if (Sz == 0) { continue; }
        std::byte* DstPtr = DstChunk.ColumnPtr(DstCol) + static_cast<std::size_t>(NewRow) * Sz;
        const void* TypeId = NewArch.SortedTypes[DstCol];
        if (TypeId == Desc.TypeId)
        {
            if (Data != nullptr) { std::memcpy(DstPtr, Data, Sz); }
            else                 { std::memset(DstPtr, 0, Sz); }
        }
        else
        {
            const std::size_t SrcCol = SrcArch.FindColumn(TypeId);
            std::memcpy(DstPtr, SrcChunk.ColumnPtr(SrcCol) + static_cast<std::size_t>(Slot.Row) * Sz, Sz);
        }
    }

    RemoveRowSwapBack(SrcArch, Slot.ChunkIndex, Slot.Row);
    Slot.ArchetypeId = NewArch.Id;
    Slot.ChunkIndex  = NewChunkIdx;
    Slot.Row         = NewRow;
    return true;
}

bool CArchetypeStorage::RemoveComponent(FEntity Entity, const void* TypeId)
{
    if (!IsAlive(Entity) || TypeId == nullptr)
    {
        return false;
    }

    FEntitySlot& Slot    = EntitySlots[Entity.Index];
    FArchetype&  SrcArch = *Archetypes[Slot.ArchetypeId];
    if (!SrcArch.HasType(TypeId))
    {
        return false;
    }

    std::vector<const void*> NewTypes;
    NewTypes.reserve(SrcArch.SortedTypes.size() - 1u);
    for (const void* T : SrcArch.SortedTypes)
    {
        if (T != TypeId) { NewTypes.push_back(T); }
    }

    auto* Layout = GetOrCreateArchetype(NewTypes);
    if (!Layout) { return false; }
    FArchetype&         NewArch   = *Layout;
    FArchetype&         OldArch   = *Archetypes[Slot.ArchetypeId];
    const FChunkGroupId Group     = OldArch.Chunks[Slot.ChunkIndex]->ChunkGroup;

    std::size_t   NewChunkIdx = 0;
    std::uint32_t NewRow      = 0;
    if (!AllocateRow(NewArch, Group, NewChunkIdx, NewRow))
    {
        return false;
    }

    FChunk&           SrcChunk  = *OldArch.Chunks[Slot.ChunkIndex];
    FChunk&           DstChunk  = *NewArch.Chunks[NewChunkIdx];
    const std::size_t DataStart = AlignUp(sizeof(FChunkHeader), alignof(FEntity));
    reinterpret_cast<FEntity*>(DstChunk.Memory + DataStart)[NewRow] = Entity;

    const std::uint64_t NextVer = MarkColumns();
    for (std::size_t DstCol = 0; DstCol < NewArch.SortedTypes.size(); ++DstCol)
    {
        DstChunk.LastWriteFrames[DstCol]   = CurrentFrame;
        DstChunk.LastWriteVersions[DstCol] = NextVer;
        const std::uint32_t Sz = NewArch.Sizes[DstCol];
        if (Sz == 0) { continue; }
        const std::size_t SrcCol = OldArch.FindColumn(NewArch.SortedTypes[DstCol]);
        std::memcpy(DstChunk.ColumnPtr(DstCol) + static_cast<std::size_t>(NewRow) * Sz,
                    SrcChunk.ColumnPtr(SrcCol) + static_cast<std::size_t>(Slot.Row) * Sz, Sz);
    }

    LifecycleRing.Push(EEcsLifecycleEventType::ComponentRemoved, Entity, TypeId, Group);
    RemoveRowSwapBack(OldArch, Slot.ChunkIndex, Slot.Row);
    Slot.ArchetypeId = NewArch.Id;
    Slot.ChunkIndex  = NewChunkIdx;
    Slot.Row         = NewRow;
    return true;
}

bool CArchetypeStorage::HasComponent(FEntity Entity, const void* TypeId) const noexcept
{
    if (!IsAlive(Entity) || TypeId == nullptr) { return false; }
    return Archetypes[EntitySlots[Entity.Index].ArchetypeId]->HasType(TypeId);
}

void* CArchetypeStorage::GetComponent(FEntity Entity, const void* TypeId) noexcept
{
    if (!IsAlive(Entity) || TypeId == nullptr) { return nullptr; }
    const FEntitySlot& Slot = EntitySlots[Entity.Index];
    FArchetype&        Arch = *Archetypes[Slot.ArchetypeId];
    const std::size_t  Col  = Arch.FindColumn(TypeId);
    if (Col == static_cast<std::size_t>(-1) || Arch.Sizes[Col] == 0)
    {
        return nullptr;
    }
    FChunk& Ch = *Arch.Chunks[Slot.ChunkIndex];
    {
        const std::uint64_t NextVer = MarkColumns();
        Ch.LastWriteFrames[Col]   = CurrentFrame;
        Ch.LastWriteVersions[Col] = NextVer;
    }
    return Ch.ColumnPtr(Col) + static_cast<std::size_t>(Slot.Row) * Arch.Sizes[Col];
}

const void* CArchetypeStorage::GetComponentConst(FEntity Entity, const void* TypeId) const noexcept
{
    if (!IsAlive(Entity) || TypeId == nullptr) { return nullptr; }
    const FEntitySlot& Slot = EntitySlots[Entity.Index];
    const FArchetype&  Arch = *Archetypes[Slot.ArchetypeId];
    const std::size_t  Col  = Arch.FindColumn(TypeId);
    if (Col == static_cast<std::size_t>(-1) || Arch.Sizes[Col] == 0)
    {
        return nullptr;
    }
    const FChunk& Ch = *Arch.Chunks[Slot.ChunkIndex];
    return Ch.ColumnPtr(Col) + static_cast<std::size_t>(Slot.Row) * Arch.Sizes[Col];
}

bool CArchetypeStorage::SetEntityChunkGroup(FEntity Entity, FChunkGroupId ChunkGroup)
{
    if (!IsAlive(Entity)) { return false; }
    FEntitySlot& Slot = EntitySlots[Entity.Index];
    FArchetype&  Arch = *Archetypes[Slot.ArchetypeId];
    FChunk&      Src  = *Arch.Chunks[Slot.ChunkIndex];
    if (Src.ChunkGroup == ChunkGroup)
    {
        return true;
    }

    std::size_t   DstChunkIdx = 0;
    std::uint32_t DstRow      = 0;
    if (!AllocateRow(Arch, ChunkGroup, DstChunkIdx, DstRow))
    {
        return false;
    }

    FChunk&           SrcChunk  = *Arch.Chunks[Slot.ChunkIndex];
    FChunk&           DstChunk  = *Arch.Chunks[DstChunkIdx];
    const std::size_t DataStart = AlignUp(sizeof(FChunkHeader), alignof(FEntity));
    reinterpret_cast<FEntity*>(DstChunk.Memory + DataStart)[DstRow] = Entity;

    const std::uint64_t NextVer = MarkColumns();
    for (std::size_t Col = 0; Col < Arch.SortedTypes.size(); ++Col)
    {
        DstChunk.LastWriteFrames[Col]   = CurrentFrame;
        DstChunk.LastWriteVersions[Col] = NextVer;
        const std::uint32_t Sz = Arch.Sizes[Col];
        if (Sz == 0) { continue; }
        std::memcpy(DstChunk.ColumnPtr(Col) + static_cast<std::size_t>(DstRow) * Sz,
                    SrcChunk.ColumnPtr(Col) + static_cast<std::size_t>(Slot.Row) * Sz, Sz);
    }

    if (SrcChunk.bActive != DstChunk.bActive) { ++VisibilityVersion; }
    // Both chunks belong to this archetype. If removing the last source row moves
    // the destination into its slot, the compactor must make the final index update.
    const auto SrcChunkIdx = Slot.ChunkIndex;
    const auto SrcRow = Slot.Row;
    Slot.ChunkIndex = DstChunkIdx;
    Slot.Row        = DstRow;
    RemoveRowSwapBack(Arch, SrcChunkIdx, SrcRow);
    return true;
}

FChunkGroupId CArchetypeStorage::GetEntityChunkGroup(FEntity Entity) const noexcept
{
    if (!IsAlive(Entity)) { return KGlobalChunkGroup; }
    const FEntitySlot& Slot = EntitySlots[Entity.Index];
    return Archetypes[Slot.ArchetypeId]->Chunks[Slot.ChunkIndex]->ChunkGroup;
}

void CArchetypeStorage::SetChunkGroupActive(FChunkGroupId ChunkGroup, bool bActive)
{
    const bool Changed = bActive ? InactiveGroups.erase(ChunkGroup) != 0 : InactiveGroups.insert(ChunkGroup).second;
    if (!Changed) { return; }
    ++VisibilityVersion;

    const std::uint64_t NextVer = MarkColumns();
    for (auto& Arch : Archetypes)
    {
        for (auto& Ch : Arch->Chunks)
        {
            if (Ch->ChunkGroup == ChunkGroup)
            {
                const bool bReactivated = bActive && !Ch->bActive;
                Ch->bActive = bActive;
                if (bReactivated)
                {
                    for (std::size_t Col = 0; Col < Ch->LastWriteFrames.size(); ++Col)
                    {
                        Ch->LastWriteFrames[Col]   = CurrentFrame;
                        Ch->LastWriteVersions[Col] = NextVer;
                    }
                }
            }
        }
    }
}

bool CArchetypeStorage::IsChunkGroupActive(FChunkGroupId ChunkGroup) const noexcept
{
    return InactiveGroups.find(ChunkGroup) == InactiveGroups.end();
}

std::size_t CArchetypeStorage::DestroyChunkGroup(FChunkGroupId ChunkGroup)
{
    std::size_t       Destroyed = 0;
    const std::size_t DataStart = AlignUp(sizeof(FChunkHeader), alignof(FEntity));

    for (auto& Arch : Archetypes)
    {
        std::size_t Idx = 0;
        while (Idx < Arch->Chunks.size())
        {
            FChunk& Ch = *Arch->Chunks[Idx];
            if (Ch.ChunkGroup != ChunkGroup)
            {
                ++Idx;
                continue;
            }
            const auto* EntArr = reinterpret_cast<const FEntity*>(Ch.Memory + DataStart);
            for (std::uint32_t R = 0; R < Ch.Count; ++R)
            {
                const FEntity E = EntArr[R];
                EmitEntityDestroyEvents(*Arch, E, ChunkGroup);
                FEntitySlot& Slot = EntitySlots[E.Index];
                Slot.bAlive = false;
                FreeEntityIndices.push_back(E.Index);
                ++Destroyed;
            }

            const std::size_t LastIdx = Arch->Chunks.size() - 1u;
            if (Idx != LastIdx)
            {
                Arch->Chunks[Idx] = std::move(Arch->Chunks[LastIdx]);
                FChunk& Moved     = *Arch->Chunks[Idx];
                Moved.Index = Idx;
                const auto* MEnts = reinterpret_cast<const FEntity*>(Moved.Memory + DataStart);
                for (std::uint32_t R = 0; R < Moved.Count; ++R)
                {
                    EntitySlots[MEnts[R].Index].ChunkIndex = Idx;
                }
            }
            Arch->Chunks.pop_back();
            --TotalChunkCount;
        }
        Arch->Groups.erase(ChunkGroup);
    }

    InactiveGroups.erase(ChunkGroup);
    if (Destroyed > 0)
    {
        LiveEntityCount -= Destroyed;
        MarkColumns();
    }
    return Destroyed;
}

std::size_t CArchetypeStorage::GetChunkGroupEntityCount(FChunkGroupId ChunkGroup) const noexcept
{
    std::size_t Total = 0;
    for (const auto& Arch : Archetypes)
    {
        for (const auto& Ch : Arch->Chunks)
        {
            if (Ch->ChunkGroup == ChunkGroup)
            {
                Total += Ch->Count;
            }
        }
    }
    return Total;
}

FSingletonEntry::~FSingletonEntry()
{
    if (Bytes) { FMemory::Free(Bytes, Size, KChunkAlignment); }
}

bool CArchetypeStorage::SetSingleton(const FComponentTypeDesc& Desc, const void* Data)
{
    if (Desc.TypeId == nullptr || Desc.Size == 0 || Data == nullptr)
    {
        return false;
    }
    if (!RegisterComponent(Desc))
    {
        return false;
    }
    auto [It, Inserted] = Singletons.try_emplace(Desc.TypeId);
    auto& Entry = It->second;
    if (Inserted)
    {
        Entry.Size = Desc.Size;
        Entry.Bytes = FMemory::Malloc(Entry.Size, KChunkAlignment);
        if (!Entry.Bytes) { Singletons.erase(It); return false; }
    }
    std::memmove(Entry.Bytes, Data, Desc.Size);
    ++WriteVersion;
    return true;
}

bool CArchetypeStorage::RemoveSingleton(const void* TypeId)
{
    if (TypeId == nullptr) { return false; }
    const bool bErased = Singletons.erase(TypeId) > 0;
    if (bErased) { ++WriteVersion; }
    return bErased;
}

bool CArchetypeStorage::HasSingleton(const void* TypeId) const noexcept
{
    return TypeId != nullptr && Singletons.find(TypeId) != Singletons.end();
}

void* CArchetypeStorage::GetSingleton(const void* TypeId) noexcept
{
    if (TypeId == nullptr) { return nullptr; }
    auto It = Singletons.find(TypeId);
    return (It != Singletons.end()) ? static_cast<void*>(It->second.Bytes) : nullptr;
}

const void* CArchetypeStorage::GetSingletonConst(const void* TypeId) const noexcept
{
    if (TypeId == nullptr) { return nullptr; }
    const auto It = Singletons.find(TypeId);
    return (It != Singletons.end()) ? static_cast<const void*>(It->second.Bytes) : nullptr;
}

std::size_t CArchetypeStorage::ReadLifecycleEvents(std::uint64_t& InOutCursor,
    std::vector<FEcsLifecycleEvent>& OutEvents,
    const void* FilterComponentTypeId,
    bool* OutOverflowed) const
{
    return LifecycleRing.ReadSince(InOutCursor, OutEvents, FilterComponentTypeId, OutOverflowed);
}

void CArchetypeStorage::MatchArchetypes(const FEntityQueryDesc& Desc, std::vector<std::uint32_t>& OutIds) const
{
    OutIds.clear();
    for (const auto& Arch : Archetypes)
    {
        if (Arch->Chunks.empty()) { continue; }

        bool bMatch = true;
        for (const void* T : Desc.WithAll)
        {
            if (!Arch->HasType(T)) { bMatch = false; break; }
        }
        if (!bMatch) { continue; }

        for (const void* T : Desc.WithNone)
        {
            if (Arch->HasType(T)) { bMatch = false; break; }
        }
        if (!bMatch) { continue; }

        if (!Desc.WithAny.empty())
        {
            bool bAny = false;
            for (const void* T : Desc.WithAny)
            {
                if (Arch->HasType(T)) { bAny = true; break; }
            }
            if (!bAny) { continue; }
        }

        OutIds.push_back(Arch->Id);
    }
}

static std::uint32_t ColumnMask(const FArchetype& Arch, std::span<const void* const> Types) noexcept
{
    static_assert(KMaxArchetypeComponents <= 32);
    std::uint32_t Mask = 0;
    for (const auto* Type : Types)
    {
        const auto Column = Arch.FindColumn(Type);
        if (Column < KMaxArchetypeComponents) { Mask |= std::uint32_t{1} << Column; }
    }
    return Mask;
}

void CArchetypeStorage::QueryChunks(const FEntityQueryDesc& Desc, std::vector<FEntityChunkView>& OutChunks)
{
    OutChunks.clear();
    std::vector<std::uint32_t> Matched;
    MatchArchetypes(Desc, Matched);

    const std::size_t DataStart = AlignUp(sizeof(FChunkHeader), alignof(FEntity));

    const std::uint64_t PendingWriteVer = (!Desc.WriteTypes.empty()) ? (WriteVersion + 1u) : WriteVersion;

    for (const std::uint32_t ArchId : Matched)
    {
        FArchetype& Arch = *Archetypes[ArchId];
        const auto Reads = ColumnMask(Arch, Desc.WithAll);
        const auto Writes = ColumnMask(Arch, Desc.WriteTypes);
        for (auto& Ch : Arch.Chunks)
        {
            if (Ch->Count == 0) { continue; }
            if (!Desc.bIncludeInactive && !Ch->bActive) { continue; }
            if (Desc.bFilterPartitionGroup && Ch->ChunkGroup != Desc.PartitionGroup) { continue; }

            bool bChangedOk = true;
            for (const FChangeFilterDesc& Cf : Desc.ChangedFilters)
            {
                const std::size_t Col = Arch.FindColumn(Cf.TypeId);
                if (Col == static_cast<std::size_t>(-1))
                {
                    bChangedOk = false;
                    break;
                }
                const std::uint64_t Stamp = Cf.bUseVersion ? Ch->LastWriteVersions[Col] : Ch->LastWriteFrames[Col];
                if (Stamp <= Cf.SinceFrame)
                {
                    bChangedOk = false;
                    break;
                }
            }
            if (!bChangedOk) { continue; }

            for (const void* Wt : Desc.WriteTypes)
            {
                const std::size_t Col = Arch.FindColumn(Wt);
                if (Col != static_cast<std::size_t>(-1))
                {
                    Ch->LastWriteFrames[Col]   = CurrentFrame;
                    Ch->LastWriteVersions[Col] = PendingWriteVer;
                }
            }

            FEntityChunkView View(Ch->Memory, &CArchetypeStorage::GetColumnDataStatic, Reads, Writes);
            View.Entities        = reinterpret_cast<const FEntity*>(Ch->Memory + DataStart);
            View.EntityCount     = Ch->Count;
            View.ArchetypeId     = Arch.Id;
            View.PartitionGroup  = Ch->ChunkGroup;
            View.bActive         = Ch->bActive;
            OutChunks.push_back(View);
        }
    }
    if (!Desc.WriteTypes.empty() && !OutChunks.empty())
    {
        ComponentWriteVersion = WriteVersion = PendingWriteVer;
    }
}

void CArchetypeStorage::QueryChunksConst(const FEntityQueryDesc& Desc, std::vector<FEntityChunkView>& OutChunks) const
{
    OutChunks.clear();
    std::vector<std::uint32_t> Matched;
    MatchArchetypes(Desc, Matched);

    const std::size_t DataStart = AlignUp(sizeof(FChunkHeader), alignof(FEntity));

    for (const std::uint32_t ArchId : Matched)
    {
        const FArchetype& Arch = *Archetypes[ArchId];
        const auto Reads = ColumnMask(Arch, Desc.WithAll);
        const auto Writes = 0u;
        for (const auto& Ch : Arch.Chunks)
        {
            if (Ch->Count == 0) { continue; }
            if (!Desc.bIncludeInactive && !Ch->bActive) { continue; }
            if (Desc.bFilterPartitionGroup && Ch->ChunkGroup != Desc.PartitionGroup) { continue; }

            bool bChangedOk = true;
            for (const FChangeFilterDesc& Cf : Desc.ChangedFilters)
            {
                const std::size_t Col = Arch.FindColumn(Cf.TypeId);
                if (Col == static_cast<std::size_t>(-1))
                {
                    bChangedOk = false;
                    break;
                }
                const std::uint64_t Stamp = Cf.bUseVersion ? Ch->LastWriteVersions[Col] : Ch->LastWriteFrames[Col];
                if (Stamp <= Cf.SinceFrame)
                {
                    bChangedOk = false;
                    break;
                }
            }
            if (!bChangedOk) { continue; }

            FEntityChunkView View(Ch->Memory, &CArchetypeStorage::GetColumnDataStatic, Reads, Writes);
            View.Entities        = reinterpret_cast<const FEntity*>(Ch->Memory + DataStart);
            View.EntityCount     = Ch->Count;
            View.ArchetypeId     = Arch.Id;
            View.PartitionGroup  = Ch->ChunkGroup;
            View.bActive         = Ch->bActive;
            OutChunks.push_back(View);
        }
    }
}

void* CArchetypeStorage::GetColumnDataStatic(const void* ChunkHandle, const void* TypeId, std::uint32_t Mask) noexcept
{
    if (ChunkHandle == nullptr || TypeId == nullptr) { return nullptr; }
    const auto* Header = static_cast<const FChunkHeader*>(ChunkHandle);
    if (Header->Archetype == nullptr || Header->Chunk == nullptr) { return nullptr; }
    const std::size_t Col = Header->Archetype->FindColumn(TypeId);
    if (Col >= KMaxArchetypeComponents || (Mask & (std::uint32_t{1} << Col)) == 0 || Header->Archetype->Sizes[Col] == 0)
    {
        return nullptr;
    }
    return Header->Chunk->ColumnPtr(Col);
}

void CArchetypeStorage::EnumerateRegisteredComponents(std::vector<FComponentTypeDesc>& OutDescs) const
{
    OutDescs.clear();
    OutDescs.reserve(Components.size());
    for (const auto& [TypeId, Rec] : Components)
    {
        FComponentTypeDesc Desc{};
        Desc.TypeId    = Rec.TypeId;
        Desc.Size      = Rec.Size;
        Desc.Alignment = Rec.Alignment;
        Desc.Name      = Rec.Name;
        OutDescs.push_back(Desc);
    }
    std::sort(OutDescs.begin(), OutDescs.end(),
        [](const FComponentTypeDesc& A, const FComponentTypeDesc& B) noexcept
        {
            if (A.Name != B.Name) { return A.Name < B.Name; }
            return A.TypeId < B.TypeId;
        });
}

void CArchetypeStorage::EnumerateArchetypes(std::vector<FArchetypeInspectInfo>& OutArchetypes) const
{
    OutArchetypes.clear();
    OutArchetypes.reserve(Archetypes.size());
    for (const auto& Arch : Archetypes)
    {
        if (!Arch) { continue; }
        FArchetypeInspectInfo Info{};
        Info.ArchetypeId    = Arch->Id;
        Info.ChunkCapacity  = Arch->ChunkCapacity;
        Info.ChunkCount     = Arch->Chunks.size();
        Info.ComponentTypes = Arch->SortedTypes;
        std::size_t Entities = 0;
        for (const auto& Ch : Arch->Chunks)
        {
            if (Ch) { Entities += Ch->Count; }
        }
        Info.EntityCount = Entities;
        OutArchetypes.push_back(std::move(Info));
    }
}

void CArchetypeStorage::EnumerateSingletonTypes(std::vector<const void*>& OutTypeIds) const
{
    OutTypeIds.clear();
    OutTypeIds.reserve(Singletons.size());
    for (const auto& [TypeId, _] : Singletons)
    {
        OutTypeIds.push_back(TypeId);
    }
    std::sort(OutTypeIds.begin(), OutTypeIds.end());
}

bool CArchetypeStorage::GetEntityComponentTypes(FEntity Entity, std::vector<const void*>& OutTypeIds) const
{
    OutTypeIds.clear();
    if (!IsAlive(Entity)) { return false; }
    const FEntitySlot& Slot = EntitySlots[Entity.Index];
    if (Slot.ArchetypeId >= Archetypes.size() || !Archetypes[Slot.ArchetypeId]) { return false; }
    OutTypeIds = Archetypes[Slot.ArchetypeId]->SortedTypes;
    return true;
}

bool CArchetypeStorage::GetComponentDescriptor(const void* TypeId, FComponentTypeDesc& OutDesc) const noexcept
{
    const auto It = Components.find(TypeId);
    if (It == Components.end()) { return false; }
    OutDesc.TypeId    = It->second.TypeId;
    OutDesc.Size      = It->second.Size;
    OutDesc.Alignment = It->second.Alignment;
    OutDesc.Name      = It->second.Name;
    return true;
}

} // namespace Maho::EcsDetail
