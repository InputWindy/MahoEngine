// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include "ArchetypeStorage.h"

#include <Core/Diagnostics/Fatal.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace Maho::Detail
{
namespace
{

constexpr std::size_t KColumnGranularity = 16;

[[nodiscard]] constexpr std::size_t AlignUp(std::size_t Value, std::size_t Alignment) noexcept
{
    return (Alignment <= 1u) ? Value : ((Value + Alignment - 1u) / Alignment) * Alignment;
}

[[nodiscard]] std::size_t HashCombine(std::size_t Seed, std::size_t Value) noexcept
{
    return Seed ^ (Value + 0x9E3779B97F4A7C15ull + (Seed << 6) + (Seed >> 2));
}

[[nodiscard]] std::size_t HashTypes(const std::vector<const void*>& Types, std::size_t Seed) noexcept
{
    for (const void* TypeId : Types)
    {
        Seed = HashCombine(Seed, reinterpret_cast<std::size_t>(TypeId));
    }
    return Seed;
}

[[nodiscard]] FEntity* ChunkEntities(FChunk& Chunk, const FArchetype& Archetype) noexcept
{
    return reinterpret_cast<FEntity*>(Chunk.Storage + Archetype.EntitiesOffset);
}

[[nodiscard]] const FEntity* ChunkEntities(const FChunk& Chunk, const FArchetype& Archetype) noexcept
{
    return reinterpret_cast<const FEntity*>(Chunk.Storage + Archetype.EntitiesOffset);
}

[[nodiscard]] std::byte* ChunkColumnBase(FChunk& Chunk, const FArchetype& Archetype, std::size_t Col) noexcept
{
    return Chunk.Storage + Archetype.ColumnOffsets[Col];
}

[[nodiscard]] std::vector<const void*> CanonicalizeTypes(std::span<const void* const> Raw)
{
    std::vector<const void*> Sorted(Raw.begin(), Raw.end());
    std::sort(Sorted.begin(), Sorted.end());
    Sorted.erase(std::unique(Sorted.begin(), Sorted.end()), Sorted.end());
    return Sorted;
}

} // namespace

std::size_t FArchetypeStorage::FSignatureHash::operator()(
    const std::vector<const void*>& Signature) const noexcept
{
    return HashTypes(Signature, 0xCBF29CE484222325ull);
}

std::size_t FArchetypeStorage::FQueryKeyHash::operator()(const FQueryKey& Key) const noexcept
{
    std::size_t Seed = HashTypes(Key.WithAll, 0xCBF29CE484222325ull);
    Seed = HashTypes(Key.WithNone, HashCombine(Seed, 0xA5A5A5A5u));
    Seed = HashTypes(Key.WithAny, HashCombine(Seed, 0x5A5A5A5Au));
    return Seed;
}

FArchetypeStorage::FArchetypeStorage()  = default;
FArchetypeStorage::~FArchetypeStorage() = default;

std::size_t FArchetypeStorage::GetChunkCount() const noexcept
{
    std::size_t Total = 0;
    for (const std::unique_ptr<FArchetype>& Archetype : Archetypes)
    {
        Total += Archetype->Chunks.size();
    }
    return Total;
}

bool FArchetypeStorage::RegisterComponent(const FComponentTypeDesc& Desc)
{
    if (Desc.TypeId == nullptr)
    {
        ReportError("ECS: RegisterComponent with null TypeId");
        return false;
    }

    const std::uint32_t Alignment = (Desc.Size == 0) ? 1u : ((Desc.Alignment == 0) ? 1u : Desc.Alignment);
    if (Alignment > KChunkAlignment || (Alignment & (Alignment - 1u)) != 0)
    {
        ReportError("ECS: component alignment must be a power of two <= 64");
        return false;
    }

    const auto Existing = Components.find(Desc.TypeId);
    if (Existing != Components.end())
    {
        FComponentRecord& Record = Existing->second;
        if (!Record.bLayoutRegistered)
        {
            Record.Size              = Desc.Size;
            Record.Alignment         = Alignment;
            Record.Name              = Desc.Name;
            Record.bLayoutRegistered = true;
            return true;
        }
        if (Record.Size != Desc.Size || Record.Alignment != Alignment)
        {
            ReportError("ECS: component re-registered with conflicting layout");
            return false;
        }
        return true;
    }

    FComponentRecord Record;
    Record.Size              = Desc.Size;
    Record.Alignment         = Alignment;
    Record.Name              = Desc.Name;
    Record.bLayoutRegistered = true;
    Record.LedgerToken       = std::make_unique<std::uint8_t>(std::uint8_t{ 0 });
    Components.emplace(Desc.TypeId, std::move(Record));
    return true;
}

std::uint8_t* FArchetypeStorage::GetOrCreateLedgerToken(const void* TypeId)
{
    if (TypeId == nullptr)
    {
        return nullptr;
    }
    const auto Existing = Components.find(TypeId);
    if (Existing != Components.end())
    {
        return Existing->second.LedgerToken.get();
    }

    FComponentRecord Record;
    Record.bLayoutRegistered = false;
    Record.LedgerToken       = std::make_unique<std::uint8_t>(std::uint8_t{ 0 });
    const auto Inserted = Components.emplace(TypeId, std::move(Record));
    return Inserted.first->second.LedgerToken.get();
}

bool FArchetypeStorage::ComputeLayout(std::uint32_t Capacity, const std::vector<std::uint32_t>& Sizes,
    const std::vector<std::uint32_t>& Alignments, std::vector<std::uint32_t>& OutColumnOffsets,
    std::uint32_t& OutEntitiesOffset, std::size_t& OutTotalBytes)
{
    OutColumnOffsets.assign(Sizes.size(), 0u);

    std::size_t Offset = AlignUp(sizeof(FChunkHeader), alignof(FEntity));
    OutEntitiesOffset  = static_cast<std::uint32_t>(Offset);
    Offset += static_cast<std::size_t>(Capacity) * sizeof(FEntity);
    if (Offset > KChunkBytes)
    {
        OutTotalBytes = Offset;
        return false;
    }

    for (std::size_t Index = 0; Index < Sizes.size(); ++Index)
    {
        if (Sizes[Index] == 0)
        {
            OutColumnOffsets[Index] = 0;
            continue;
        }
        const std::size_t Align = std::max(KColumnGranularity, static_cast<std::size_t>(Alignments[Index]));
        Offset = AlignUp(Offset, Align);
        if (Offset > KChunkBytes)
        {
            OutTotalBytes = Offset;
            return false;
        }
        OutColumnOffsets[Index] = static_cast<std::uint32_t>(Offset);
        Offset += static_cast<std::size_t>(Capacity) * Sizes[Index];
        if (Offset > KChunkBytes)
        {
            OutTotalBytes = Offset;
            return false;
        }
    }

    OutTotalBytes = Offset;
    return Offset <= KChunkBytes;
}

std::uint32_t FArchetypeStorage::ComputeCapacity(const std::vector<std::uint32_t>& Sizes,
    const std::vector<std::uint32_t>& Alignments)
{
    std::size_t BytesPerRow = sizeof(FEntity);
    for (std::uint32_t Size : Sizes)
    {
        BytesPerRow += Size;
    }
    const std::size_t Usable = (KChunkBytes > sizeof(FChunkHeader)) ? (KChunkBytes - sizeof(FChunkHeader)) : 0u;
    std::uint32_t Cap = static_cast<std::uint32_t>(Usable / BytesPerRow);

    std::vector<std::uint32_t> Offsets;
    std::uint32_t EntitiesOff = 0;
    std::size_t Total = 0;
    while (Cap > 0 && !ComputeLayout(Cap, Sizes, Alignments, Offsets, EntitiesOff, Total))
    {
        --Cap;
    }
    return Cap;
}

std::size_t FArchetypeStorage::FindTypeIndex(const FArchetype& Archetype, const void* TypeId) noexcept
{
    const auto It = std::lower_bound(Archetype.Types.begin(), Archetype.Types.end(), TypeId);
    if (It == Archetype.Types.end() || *It != TypeId)
    {
        return Archetype.Types.size();
    }
    return static_cast<std::size_t>(It - Archetype.Types.begin());
}

void* FArchetypeStorage::GetColumnDataCallback(const void* ChunkHandle, const void* TypeId) noexcept
{
    if (ChunkHandle == nullptr || TypeId == nullptr)
    {
        return nullptr;
    }
    auto* Chunk = const_cast<FChunk*>(static_cast<const FChunk*>(ChunkHandle));
    const auto* Archetype = static_cast<const FArchetype*>(Chunk->Header()->Owner);
    if (Archetype == nullptr)
    {
        return nullptr;
    }
    const std::size_t Col = FindTypeIndex(*Archetype, TypeId);
    if (Col >= Archetype->Types.size() || Archetype->Sizes[Col] == 0)
    {
        return nullptr;
    }
    return Chunk->Storage + Archetype->ColumnOffsets[Col];
}

std::uint32_t FArchetypeStorage::GetOrCreateArchetype(const std::vector<const void*>& SortedTypes)
{
    const auto Found = SignatureToArchetype.find(SortedTypes);
    if (Found != SignatureToArchetype.end())
    {
        return Found->second;
    }
    if (SortedTypes.size() > KMaxArchetypeComponents)
    {
        ReportError("ECS: archetype exceeds KMaxArchetypeComponents");
        return KNoArchetype;
    }

    auto Arch   = std::make_unique<FArchetype>();
    Arch->Id    = static_cast<std::uint32_t>(Archetypes.size());
    Arch->Types = SortedTypes;
    Arch->Sizes.reserve(SortedTypes.size());
    Arch->Alignments.reserve(SortedTypes.size());

    for (const void* TypeId : SortedTypes)
    {
        const auto It = Components.find(TypeId);
        if (It == Components.end() || !It->second.bLayoutRegistered)
        {
            ReportError("ECS: attempted to create archetype with unregistered component");
            return KNoArchetype;
        }
        Arch->Sizes.push_back(It->second.Size);
        Arch->Alignments.push_back(It->second.Alignment);
    }

    Arch->Capacity = ComputeCapacity(Arch->Sizes, Arch->Alignments);
    if (Arch->Capacity == 0)
    {
        ReportError("ECS: archetype row too large to fit inside a 16 KB chunk");
        return KNoArchetype;
    }

    std::size_t TotalBytes = 0;
    if (!ComputeLayout(Arch->Capacity, Arch->Sizes, Arch->Alignments,
            Arch->ColumnOffsets, Arch->EntitiesOffset, TotalBytes))
    {
        return KNoArchetype;
    }

    const std::uint32_t NewId = Arch->Id;
    SignatureToArchetype.emplace(SortedTypes, NewId);
    Archetypes.push_back(std::move(Arch));
    InvalidateQueryCache();
    return NewId;
}

std::uint32_t FArchetypeStorage::AllocateRow(FArchetype& Archetype, FPartitionGroupId PartitionGroup,
    std::uint32_t& OutChunkIndex)
{
    for (std::uint32_t Index = 0; Index < Archetype.Chunks.size(); ++Index)
    {
        FChunkHeader* Header = Archetype.Chunks[Index]->Header();
        if (Header->PartitionGroup == PartitionGroup && Header->Count < Header->Capacity)
        {
            OutChunkIndex = Index;
            return Header->Count++;
        }
    }

    auto Chunk = std::make_unique<FChunk>();
    std::memset(Chunk->Storage, 0, sizeof(FChunkHeader));
    FChunkHeader* Header   = Chunk->Header();
    Header->Count          = 1;
    Header->Capacity       = Archetype.Capacity;
    Header->Owner          = &Archetype;
    Header->PartitionGroup = PartitionGroup;
    Header->LastWriteFrames.fill(WriteVersion);

    OutChunkIndex = static_cast<std::uint32_t>(Archetype.Chunks.size());
    Archetype.Chunks.push_back(std::move(Chunk));
    return 0u;
}

void FArchetypeStorage::SwapRemoveRow(FArchetype& Archetype, std::uint32_t ChunkIndex, std::uint32_t RowIndex)
{
    FChunk& Chunk        = *Archetype.Chunks[ChunkIndex];
    FChunkHeader* Header = Chunk.Header();
    const std::uint32_t LastRow = Header->Count - 1u;

    if (RowIndex != LastRow)
    {
        FEntity* Entities  = ChunkEntities(Chunk, Archetype);
        const FEntity Moved = Entities[LastRow];
        Entities[RowIndex] = Moved;

        for (std::size_t Col = 0; Col < Archetype.Types.size(); ++Col)
        {
            const std::uint32_t Size = Archetype.Sizes[Col];
            if (Size == 0)
            {
                continue;
            }
            std::byte* Base = ChunkColumnBase(Chunk, Archetype, Col);
            std::memcpy(Base + static_cast<std::size_t>(RowIndex) * Size,
                        Base + static_cast<std::size_t>(LastRow) * Size, Size);
        }

        FEntityLocation& MovedLoc = EntitySlots[Moved.Index];
        MovedLoc.ChunkIndex = ChunkIndex;
        MovedLoc.RowIndex   = RowIndex;
    }

    --Header->Count;
    if (Header->Count == 0)
    {
        const std::uint32_t LastChunkIdx = static_cast<std::uint32_t>(Archetype.Chunks.size() - 1u);
        if (ChunkIndex != LastChunkIdx)
        {
            Archetype.Chunks[ChunkIndex] = std::move(Archetype.Chunks[LastChunkIdx]);
            FChunk& Relocated = *Archetype.Chunks[ChunkIndex];
            const std::uint32_t Count = Relocated.Header()->Count;
            const FEntity* Entities = ChunkEntities(Relocated, Archetype);
            for (std::uint32_t Row = 0; Row < Count; ++Row)
            {
                EntitySlots[Entities[Row].Index].ChunkIndex = ChunkIndex;
            }
        }
        Archetype.Chunks.pop_back();
    }
}

FEntity FArchetypeStorage::CreateEntity(FPartitionGroupId PartitionGroup,
    std::span<const FComponentTypeDesc> Types,
    std::span<const void* const> InitialData)
{
    std::vector<std::pair<const void*, const void*>> Entries;
    Entries.reserve(Types.size());

    for (std::size_t Index = 0; Index < Types.size(); ++Index)
    {
        if (!RegisterComponent(Types[Index]))
        {
            return KInvalidEntity;
        }
        const void* DataPtr = (Index < InitialData.size()) ? InitialData[Index] : nullptr;
        Entries.emplace_back(Types[Index].TypeId, DataPtr);
    }

    std::sort(Entries.begin(), Entries.end(),
        [](const auto& A, const auto& B) { return A.first < B.first; });

    // Deduplicate: last value wins for duplicate type descriptors.
    std::vector<const void*> SortedTypes;
    std::vector<const void*> SortedData;
    SortedTypes.reserve(Entries.size());
    SortedData.reserve(Entries.size());
    for (const auto& [TypeId, DataPtr] : Entries)
    {
        if (!SortedTypes.empty() && SortedTypes.back() == TypeId)
        {
            SortedData.back() = DataPtr;
        }
        else
        {
            SortedTypes.push_back(TypeId);
            SortedData.push_back(DataPtr);
        }
    }

    const std::uint32_t ArchId = GetOrCreateArchetype(SortedTypes);
    if (ArchId == KNoArchetype)
    {
        return KInvalidEntity;
    }

    std::uint32_t SlotIndex = 0;
    if (!FreeSlots.empty())
    {
        SlotIndex = FreeSlots.back();
        FreeSlots.pop_back();
    }
    else
    {
        SlotIndex = static_cast<std::uint32_t>(EntitySlots.size());
        EntitySlots.push_back(FEntityLocation{});
    }

    FArchetype& Arch = *Archetypes[ArchId];
    std::uint32_t ChunkIndex = 0;
    const std::uint32_t RowIndex = AllocateRow(Arch, PartitionGroup, ChunkIndex);

    FEntityLocation& Loc = EntitySlots[SlotIndex];
    if (Loc.Generation == 0)
    {
        Loc.Generation = 1;
    }
    Loc.ArchetypeId    = ArchId;
    Loc.ChunkIndex     = ChunkIndex;
    Loc.RowIndex       = RowIndex;
    Loc.PartitionGroup = PartitionGroup;
    Loc.bAlive         = true;

    const FEntity Handle{ SlotIndex, Loc.Generation };
    FChunk& Chunk = *Arch.Chunks[ChunkIndex];
    ChunkEntities(Chunk, Arch)[RowIndex] = Handle;

    for (std::size_t Col = 0; Col < Arch.Types.size(); ++Col)
    {
        const std::uint32_t Size = Arch.Sizes[Col];
        if (Size == 0)
        {
            continue;
        }
        std::byte* Dst = ChunkColumnBase(Chunk, Arch, Col) + static_cast<std::size_t>(RowIndex) * Size;
        if (SortedData[Col] != nullptr)
        {
            std::memcpy(Dst, SortedData[Col], Size);
        }
        else
        {
            std::memset(Dst, 0, Size);
        }
        Chunk.Header()->LastWriteFrames[Col] = WriteVersion;
    }

    ++LiveEntityCount;
    return Handle;
}

bool FArchetypeStorage::DestroyEntity(FEntity Entity)
{
    if (!IsAlive(Entity))
    {
        return false;
    }

    FEntityLocation& Loc = EntitySlots[Entity.Index];
    FArchetype& Arch     = *Archetypes[Loc.ArchetypeId];
    SwapRemoveRow(Arch, Loc.ChunkIndex, Loc.RowIndex);

    Loc.bAlive         = false;
    Loc.ArchetypeId    = KNoArchetype;
    Loc.PartitionGroup = KGlobalPartitionGroup;
    ++Loc.Generation;
    if (Loc.Generation == 0)
    {
        Loc.Generation = 1;
    }
    FreeSlots.push_back(Entity.Index);
    --LiveEntityCount;
    return true;
}

bool FArchetypeStorage::IsAlive(FEntity Entity) const noexcept
{
    if (!Entity.IsValid() || Entity.Index >= EntitySlots.size())
    {
        return false;
    }
    const FEntityLocation& Loc = EntitySlots[Entity.Index];
    return Loc.bAlive && Loc.Generation == Entity.Generation;
}

void FArchetypeStorage::Clear()
{
    for (std::unique_ptr<FArchetype>& Arch : Archetypes)
    {
        Arch->Chunks.clear();
    }
    for (std::uint32_t Index = 0; Index < EntitySlots.size(); ++Index)
    {
        FEntityLocation& Loc = EntitySlots[Index];
        if (Loc.bAlive)
        {
            Loc.bAlive         = false;
            Loc.ArchetypeId    = KNoArchetype;
            Loc.PartitionGroup = KGlobalPartitionGroup;
            ++Loc.Generation;
            if (Loc.Generation == 0)
            {
                Loc.Generation = 1;
            }
            FreeSlots.push_back(Index);
        }
    }
    InactivePartitionGroups.clear();
    LiveEntityCount = 0;
}

void FArchetypeStorage::MigrateEntity(FEntity Entity, std::uint32_t TargetArchetypeId,
    FPartitionGroupId TargetGroup, const void* AddedTypeId, const void* AddedData)
{
    FEntityLocation& Loc  = EntitySlots[Entity.Index];
    FArchetype& SrcArch   = *Archetypes[Loc.ArchetypeId];
    FArchetype& DstArch   = *Archetypes[TargetArchetypeId];
    FChunk& SrcChunk      = *SrcArch.Chunks[Loc.ChunkIndex];
    const std::uint32_t SrcRow   = Loc.RowIndex;
    const std::uint32_t SrcChunkIdx = Loc.ChunkIndex;

    std::uint32_t DstChunkIdx = 0;
    const std::uint32_t DstRow = AllocateRow(DstArch, TargetGroup, DstChunkIdx);
    FChunk& DstChunk = *DstArch.Chunks[DstChunkIdx];

    ChunkEntities(DstChunk, DstArch)[DstRow] = Entity;

    for (std::size_t DstCol = 0; DstCol < DstArch.Types.size(); ++DstCol)
    {
        const std::uint32_t Size = DstArch.Sizes[DstCol];
        if (Size == 0)
        {
            continue;
        }
        const void* TypeId = DstArch.Types[DstCol];
        std::byte* DstPtr  = ChunkColumnBase(DstChunk, DstArch, DstCol) + static_cast<std::size_t>(DstRow) * Size;

        if (TypeId == AddedTypeId)
        {
            if (AddedData != nullptr)
            {
                std::memcpy(DstPtr, AddedData, Size);
            }
            else
            {
                std::memset(DstPtr, 0, Size);
            }
            DstChunk.Header()->LastWriteFrames[DstCol] = WriteVersion;
        }
        else
        {
            const std::size_t SrcCol = FindTypeIndex(SrcArch, TypeId);
            if (SrcCol < SrcArch.Types.size())
            {
                const std::byte* SrcPtr =
                    ChunkColumnBase(SrcChunk, SrcArch, SrcCol) + static_cast<std::size_t>(SrcRow) * Size;
                std::memcpy(DstPtr, SrcPtr, Size);
                DstChunk.Header()->LastWriteFrames[DstCol] =
                    std::max(DstChunk.Header()->LastWriteFrames[DstCol], SrcChunk.Header()->LastWriteFrames[SrcCol]);
            }
            else
            {
                std::memset(DstPtr, 0, Size);
            }
        }
    }

    Loc.ArchetypeId    = TargetArchetypeId;
    Loc.ChunkIndex     = DstChunkIdx;
    Loc.RowIndex       = DstRow;
    Loc.PartitionGroup = TargetGroup;

    SwapRemoveRow(SrcArch, SrcChunkIdx, SrcRow);
}

bool FArchetypeStorage::AddComponent(FEntity Entity, const FComponentTypeDesc& Desc, const void* Data)
{
    if (!IsAlive(Entity) || !RegisterComponent(Desc))
    {
        return false;
    }

    FEntityLocation& Loc = EntitySlots[Entity.Index];
    FArchetype& Arch     = *Archetypes[Loc.ArchetypeId];

    const std::size_t ExistingCol = FindTypeIndex(Arch, Desc.TypeId);
    if (ExistingCol < Arch.Types.size())
    {
        const std::uint32_t Size = Arch.Sizes[ExistingCol];
        if (Size > 0)
        {
            FChunk& Chunk  = *Arch.Chunks[Loc.ChunkIndex];
            std::byte* Dst = ChunkColumnBase(Chunk, Arch, ExistingCol)
                + static_cast<std::size_t>(Loc.RowIndex) * Size;
            if (Data != nullptr)
            {
                std::memcpy(Dst, Data, Size);
            }
            else
            {
                std::memset(Dst, 0, Size);
            }
            Chunk.Header()->LastWriteFrames[ExistingCol] = WriteVersion;
        }
        return true;
    }

    std::uint32_t TargetId = KNoArchetype;
    const auto EdgeIt = Arch.AddEdges.find(Desc.TypeId);
    if (EdgeIt != Arch.AddEdges.end())
    {
        TargetId = EdgeIt->second;
    }
    else
    {
        std::vector<const void*> NextTypes = Arch.Types;
        NextTypes.push_back(Desc.TypeId);
        std::sort(NextTypes.begin(), NextTypes.end());
        TargetId = GetOrCreateArchetype(NextTypes);
        if (TargetId == KNoArchetype)
        {
            return false;
        }
        Archetypes[Loc.ArchetypeId]->AddEdges.emplace(Desc.TypeId, TargetId);
    }

    MigrateEntity(Entity, TargetId, Loc.PartitionGroup, Desc.TypeId, Data);
    return true;
}

bool FArchetypeStorage::RemoveComponent(FEntity Entity, const void* TypeId)
{
    if (!IsAlive(Entity) || TypeId == nullptr)
    {
        return false;
    }

    FEntityLocation& Loc = EntitySlots[Entity.Index];
    FArchetype& Arch     = *Archetypes[Loc.ArchetypeId];

    const std::size_t ExistingCol = FindTypeIndex(Arch, TypeId);
    if (ExistingCol >= Arch.Types.size())
    {
        return false;
    }

    std::uint32_t TargetId = KNoArchetype;
    const auto EdgeIt = Arch.RemoveEdges.find(TypeId);
    if (EdgeIt != Arch.RemoveEdges.end())
    {
        TargetId = EdgeIt->second;
    }
    else
    {
        std::vector<const void*> NextTypes;
        NextTypes.reserve(Arch.Types.size() - 1);
        for (const void* Id : Arch.Types)
        {
            if (Id != TypeId)
            {
                NextTypes.push_back(Id);
            }
        }
        TargetId = GetOrCreateArchetype(NextTypes);
        if (TargetId == KNoArchetype)
        {
            return false;
        }
        Archetypes[Loc.ArchetypeId]->RemoveEdges.emplace(TypeId, TargetId);
    }

    MigrateEntity(Entity, TargetId, Loc.PartitionGroup, nullptr, nullptr);
    return true;
}

bool FArchetypeStorage::HasComponent(FEntity Entity, const void* TypeId) const noexcept
{
    if (!IsAlive(Entity) || TypeId == nullptr)
    {
        return false;
    }
    const FEntityLocation& Loc = EntitySlots[Entity.Index];
    const FArchetype& Arch     = *Archetypes[Loc.ArchetypeId];
    return FindTypeIndex(Arch, TypeId) < Arch.Types.size();
}

void* FArchetypeStorage::GetComponent(FEntity Entity, const void* TypeId, bool bMarkWritten) noexcept
{
    if (!IsAlive(Entity) || TypeId == nullptr)
    {
        return nullptr;
    }
    const FEntityLocation& Loc = EntitySlots[Entity.Index];
    FArchetype& Arch           = *Archetypes[Loc.ArchetypeId];
    const std::size_t Col      = FindTypeIndex(Arch, TypeId);
    if (Col >= Arch.Types.size() || Arch.Sizes[Col] == 0)
    {
        return nullptr;
    }
    FChunk& Chunk = *Arch.Chunks[Loc.ChunkIndex];
    if (bMarkWritten)
    {
        Chunk.Header()->LastWriteFrames[Col] = WriteVersion;
    }
    return ChunkColumnBase(Chunk, Arch, Col) + static_cast<std::size_t>(Loc.RowIndex) * Arch.Sizes[Col];
}

const void* FArchetypeStorage::GetComponentConst(FEntity Entity, const void* TypeId) const noexcept
{
    if (!IsAlive(Entity) || TypeId == nullptr)
    {
        return nullptr;
    }
    const FEntityLocation& Loc = EntitySlots[Entity.Index];
    const FArchetype& Arch     = *Archetypes[Loc.ArchetypeId];
    const std::size_t Col      = FindTypeIndex(Arch, TypeId);
    if (Col >= Arch.Types.size() || Arch.Sizes[Col] == 0)
    {
        return nullptr;
    }
    const FChunk& Chunk = *Arch.Chunks[Loc.ChunkIndex];
    return Chunk.Storage + Arch.ColumnOffsets[Col] + static_cast<std::size_t>(Loc.RowIndex) * Arch.Sizes[Col];
}

bool FArchetypeStorage::SetEntityPartitionGroup(FEntity Entity, FPartitionGroupId PartitionGroup)
{
    if (!IsAlive(Entity))
    {
        return false;
    }
    const FEntityLocation& Loc = EntitySlots[Entity.Index];
    if (Loc.PartitionGroup == PartitionGroup)
    {
        return true;
    }
    MigrateEntity(Entity, Loc.ArchetypeId, PartitionGroup, nullptr, nullptr);
    return true;
}

FPartitionGroupId FArchetypeStorage::GetEntityPartitionGroup(FEntity Entity) const noexcept
{
    if (!IsAlive(Entity))
    {
        return KGlobalPartitionGroup;
    }
    return EntitySlots[Entity.Index].PartitionGroup;
}

void FArchetypeStorage::SetPartitionGroupActive(FPartitionGroupId PartitionGroup, bool bActive)
{
    if (bActive)
    {
        InactivePartitionGroups.erase(PartitionGroup);
    }
    else
    {
        InactivePartitionGroups.insert(PartitionGroup);
    }
}

bool FArchetypeStorage::IsPartitionGroupActive(FPartitionGroupId PartitionGroup) const noexcept
{
    return InactivePartitionGroups.find(PartitionGroup) == InactivePartitionGroups.end();
}

std::size_t FArchetypeStorage::DestroyPartitionGroup(FPartitionGroupId PartitionGroup)
{
    std::size_t Destroyed = 0;

    for (std::unique_ptr<FArchetype>& ArchPtr : Archetypes)
    {
        FArchetype& Arch = *ArchPtr;
        std::size_t WriteIdx = 0;

        for (std::size_t ReadIdx = 0; ReadIdx < Arch.Chunks.size(); ++ReadIdx)
        {
            FChunk& Chunk        = *Arch.Chunks[ReadIdx];
            FChunkHeader* Header = Chunk.Header();

            if (Header->PartitionGroup == PartitionGroup)
            {
                const FEntity* Entities = ChunkEntities(Chunk, Arch);
                for (std::uint32_t Row = 0; Row < Header->Count; ++Row)
                {
                    const std::uint32_t SlotIdx = Entities[Row].Index;
                    FEntityLocation& Loc        = EntitySlots[SlotIdx];
                    Loc.bAlive         = false;
                    Loc.ArchetypeId    = KNoArchetype;
                    Loc.PartitionGroup = KGlobalPartitionGroup;
                    ++Loc.Generation;
                    if (Loc.Generation == 0)
                    {
                        Loc.Generation = 1;
                    }
                    FreeSlots.push_back(SlotIdx);
                    ++Destroyed;
                }
                continue;
            }

            if (WriteIdx != ReadIdx)
            {
                Arch.Chunks[WriteIdx] = std::move(Arch.Chunks[ReadIdx]);
                FChunk& Relocated = *Arch.Chunks[WriteIdx];
                const std::uint32_t Count = Relocated.Header()->Count;
                const FEntity* Entities = ChunkEntities(Relocated, Arch);
                for (std::uint32_t Row = 0; Row < Count; ++Row)
                {
                    EntitySlots[Entities[Row].Index].ChunkIndex = static_cast<std::uint32_t>(WriteIdx);
                }
            }
            ++WriteIdx;
        }
        Arch.Chunks.resize(WriteIdx);
    }

    InactivePartitionGroups.erase(PartitionGroup);
    LiveEntityCount -= Destroyed;
    return Destroyed;
}

std::size_t FArchetypeStorage::GetPartitionGroupEntityCount(FPartitionGroupId PartitionGroup) const noexcept
{
    std::size_t Count = 0;
    for (const std::unique_ptr<FArchetype>& Arch : Archetypes)
    {
        for (const std::unique_ptr<FChunk>& Chunk : Arch->Chunks)
        {
            const FChunkHeader* Header = Chunk->Header();
            if (Header->PartitionGroup == PartitionGroup)
            {
                Count += Header->Count;
            }
        }
    }
    return Count;
}

bool FArchetypeStorage::ArchetypeMatches(const FArchetype& Archetype, const FQueryKey& Key) noexcept
{
    for (const void* TypeId : Key.WithAll)
    {
        if (FindTypeIndex(Archetype, TypeId) >= Archetype.Types.size())
        {
            return false;
        }
    }
    for (const void* TypeId : Key.WithNone)
    {
        if (FindTypeIndex(Archetype, TypeId) < Archetype.Types.size())
        {
            return false;
        }
    }
    if (!Key.WithAny.empty())
    {
        bool bMatchedAny = false;
        for (const void* TypeId : Key.WithAny)
        {
            if (FindTypeIndex(Archetype, TypeId) < Archetype.Types.size())
            {
                bMatchedAny = true;
                break;
            }
        }
        if (!bMatchedAny)
        {
            return false;
        }
    }
    return true;
}

void FArchetypeStorage::InvalidateQueryCache()
{
    QueryCache.clear();
}

void FArchetypeStorage::QueryChunks(const FEntityQueryDesc& Desc,
    std::vector<FEntityChunkView>& OutChunks)
{
    OutChunks.clear();

    FQueryKey Key;
    Key.WithAll  = CanonicalizeTypes(Desc.WithAll);
    Key.WithNone = CanonicalizeTypes(Desc.WithNone);
    Key.WithAny  = CanonicalizeTypes(Desc.WithAny);

    auto Cached = QueryCache.find(Key);
    if (Cached == QueryCache.end())
    {
        std::vector<std::uint32_t> MatchedIds;
        for (const std::unique_ptr<FArchetype>& Arch : Archetypes)
        {
            if (ArchetypeMatches(*Arch, Key))
            {
                MatchedIds.push_back(Arch->Id);
            }
        }
        Cached = QueryCache.emplace(std::move(Key), std::move(MatchedIds)).first;
    }

    for (const std::uint32_t ArchId : Cached->second)
    {
        FArchetype& Arch = *Archetypes[ArchId];
        for (std::unique_ptr<FChunk>& ChunkPtr : Arch.Chunks)
        {
            FChunk& Chunk        = *ChunkPtr;
            FChunkHeader* Header = Chunk.Header();
            if (Header->Count == 0)
            {
                continue;
            }
            if (Desc.bFilterPartitionGroup && Header->PartitionGroup != Desc.PartitionGroup)
            {
                continue;
            }
            const bool bActive = IsPartitionGroupActive(Header->PartitionGroup);
            if (!Desc.bIncludeInactive && !bActive)
            {
                continue;
            }

            bool bChangedOk = true;
            for (const FChangeFilterDesc& Filter : Desc.ChangedFilters)
            {
                const std::size_t Col = FindTypeIndex(Arch, Filter.TypeId);
                if (Col >= Arch.Types.size() || Header->LastWriteFrames[Col] <= Filter.SinceFrame)
                {
                    bChangedOk = false;
                    break;
                }
            }
            if (!bChangedOk)
            {
                continue;
            }

            for (const void* WriteTypeId : Desc.WriteTypes)
            {
                const std::size_t Col = FindTypeIndex(Arch, WriteTypeId);
                if (Col < Arch.Types.size())
                {
                    Header->LastWriteFrames[Col] = WriteVersion;
                }
            }

            FEntityChunkView View{};
            View.ChunkHandle     = &Chunk;
            View.Entities        = ChunkEntities(Chunk, Arch);
            View.EntityCount     = Header->Count;
            View.ArchetypeId     = Arch.Id;
            View.PartitionGroup  = Header->PartitionGroup;
            View.bActive         = bActive;
            View.GetColumnDataFn = &FArchetypeStorage::GetColumnDataCallback;
            OutChunks.push_back(View);
        }
    }
}

} // namespace Maho::Detail
