// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ECS/IECS.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Maho::EcsDetail
{

struct FComponentRecord
{
    const void*   TypeId    = nullptr;
    std::uint32_t Size      = 0;
    std::uint32_t Alignment = 1;
    std::string   Name;
};

struct FChunk
{
    std::byte*                 Memory         = nullptr; ///< 16 KB aligned block from `FMemory::Malloc`
    std::uint32_t              ArchetypeId    = 0;
    std::uint32_t              Capacity       = 0;
    std::uint32_t              Count          = 0;
    FChunkGroupId              ChunkGroup     = KGlobalChunkGroup;
    bool                       bActive        = true;
    std::size_t                Index          = 0;
    FChunk*                    PrevNonFull    = nullptr;
    FChunk*                    NextNonFull    = nullptr;
    std::vector<std::size_t>   ColumnOffsets;
    std::vector<std::uint64_t> LastWriteFrames;
    std::vector<std::uint64_t> LastWriteVersions;

    FChunk() = default;
    ~FChunk();
    FChunk(const FChunk&) = delete;
    FChunk& operator=(const FChunk&) = delete;

    bool AllocateMemory() noexcept;
    void FreeMemory() noexcept;

    [[nodiscard]] std::byte* ColumnPtr(std::size_t ColIdx) noexcept
    {
        return Memory + ColumnOffsets[ColIdx];
    }

    [[nodiscard]] const std::byte* ColumnPtr(std::size_t ColIdx) const noexcept
    {
        return Memory + ColumnOffsets[ColIdx];
    }
};

// Embedded links keep swap-back and rollback allocation-free. The group entry
// is created alongside its first chunk and lives even when every chunk is full.
struct FGroupChunks
{
    std::size_t Count = 0;
    FChunk* NonFull = nullptr;

    void Link(FChunk& Chunk) noexcept
    {
        Chunk.NextNonFull = NonFull;
        if (NonFull) { NonFull->PrevNonFull = &Chunk; }
        NonFull = &Chunk;
    }

    void Unlink(FChunk& Chunk) noexcept
    {
        if (Chunk.PrevNonFull) { Chunk.PrevNonFull->NextNonFull = Chunk.NextNonFull; }
        else { NonFull = Chunk.NextNonFull; }
        if (Chunk.NextNonFull) { Chunk.NextNonFull->PrevNonFull = Chunk.PrevNonFull; }
        Chunk.PrevNonFull = Chunk.NextNonFull = nullptr;
    }
};

struct FArchetype
{
    std::uint32_t                         Id = 0;
    std::vector<const void*>              SortedTypes;
    std::vector<std::uint32_t>            Sizes;
    std::vector<std::uint32_t>            Alignments;
    std::vector<std::size_t>              ColumnOffsets;
    std::uint32_t                         ChunkCapacity = 0;
    std::unordered_map<const void*, std::size_t> TypeToColumn;

    std::vector<std::unique_ptr<FChunk>>  Chunks;
    std::unordered_map<FChunkGroupId, FGroupChunks> Groups;

    [[nodiscard]] std::size_t FindColumn(const void* TypeId) const noexcept
    {
        const auto It = TypeToColumn.find(TypeId);
        return (It != TypeToColumn.end()) ? It->second : static_cast<std::size_t>(-1);
    }

    [[nodiscard]] bool HasType(const void* TypeId) const noexcept
    {
        return TypeToColumn.find(TypeId) != TypeToColumn.end();
    }
};

struct FEntitySlot
{
    std::uint32_t Generation  = 0;
    std::uint32_t ArchetypeId = 0;
    std::size_t   ChunkIndex  = 0;
    std::uint32_t Row         = 0;
    bool          bAlive      = false;
};

struct FSingletonEntry
{
    FSingletonEntry() = default;
    FSingletonEntry(const FSingletonEntry&) = delete;
    FSingletonEntry& operator=(const FSingletonEntry&) = delete;
    ~FSingletonEntry();

    void* Bytes = nullptr;
    std::size_t Size = 0;
};

class FLifecycleEventRing
{
public:
    static constexpr std::size_t KCapacity = 4096;

    void Clear() noexcept
    {
        NextSequence = 1;
        Count        = 0;
    }

    void Push(EEcsLifecycleEventType Type, FEntity Entity, const void* CompTypeId, FChunkGroupId Group) noexcept
    {
        FEcsLifecycleEvent Ev{};
        Ev.Sequence        = NextSequence++;
        Ev.EventType       = Type;
        Ev.Entity          = Entity;
        Ev.ComponentTypeId = CompTypeId;
        Ev.ChunkGroup      = Group;

        const std::size_t Slot = static_cast<std::size_t>((Ev.Sequence - 1u) % KCapacity);
        Buffer[Slot] = Ev;
        if (Count < KCapacity)
        {
            ++Count;
        }
    }

    std::size_t ReadSince(std::uint64_t& InOutCursor,
        std::vector<FEcsLifecycleEvent>& OutEvents,
        const void* FilterComponentTypeId,
        bool* OutOverflowed) const
    {
        OutEvents.clear();
        if (OutOverflowed != nullptr) { *OutOverflowed = false; }
        if (Count == 0) { return 0; }

        const std::uint64_t LatestSeq = NextSequence - 1u;
        const std::uint64_t OldestSeq = LatestSeq - static_cast<std::uint64_t>(Count) + 1u;

        if (InOutCursor >= LatestSeq)
        {
            return 0;
        }
        // A reader bound to a fresh registry starts at zero and can miss its first batch.
        if (InOutCursor + 1u < OldestSeq)
        {
            if (OutOverflowed != nullptr) { *OutOverflowed = true; }
        }

        const std::uint64_t StartSeq = (InOutCursor + 1u < OldestSeq) ? OldestSeq : (InOutCursor + 1u);
        for (std::uint64_t Seq = StartSeq; Seq <= LatestSeq; ++Seq)
        {
            const FEcsLifecycleEvent& Ev = Buffer[static_cast<std::size_t>((Seq - 1u) % KCapacity)];
            if (FilterComponentTypeId != nullptr)
            {
                // Component-filtered reads return strictly ComponentRemoved events for that component
                // (entity destroys already emit one ComponentRemoved per component on the entity).
                if (Ev.EventType != EEcsLifecycleEventType::ComponentRemoved
                    || Ev.ComponentTypeId != FilterComponentTypeId)
                {
                    continue;
                }
            }
            OutEvents.push_back(Ev);
        }
        InOutCursor = LatestSeq;
        return OutEvents.size();
    }

    [[nodiscard]] std::uint64_t GetLatestSequence() const noexcept
    {
        return (Count == 0) ? 0u : (NextSequence - 1u);
    }

private:
    std::array<FEcsLifecycleEvent, KCapacity> Buffer{};
    std::uint64_t                             NextSequence = 1;
    std::size_t                               Count        = 0;
};

class CArchetypeStorage
{
public:
    CArchetypeStorage();
    ~CArchetypeStorage();

    bool RegisterComponent(const FComponentTypeDesc& Desc);
    [[nodiscard]] bool IsComponentRegistered(const void* TypeId) const noexcept;
    [[nodiscard]] std::string_view GetComponentName(const void* TypeId) const noexcept;
    [[nodiscard]] std::uint8_t* GetOrCreateLedgerToken(const void* TypeId);

    [[nodiscard]] std::size_t GetRegisteredComponentCount() const noexcept { return Components.size(); }
    [[nodiscard]] std::size_t GetArchetypeCount() const noexcept { return Archetypes.size(); }
    [[nodiscard]] std::size_t GetChunkCount() const noexcept { return TotalChunkCount; }
    [[nodiscard]] std::size_t GetEntityCount() const noexcept { return LiveEntityCount; }

    void EnumerateRegisteredComponents(std::vector<FComponentTypeDesc>& OutDescs) const;
    void EnumerateArchetypes(std::vector<FArchetypeInspectInfo>& OutArchetypes) const;
    void EnumerateSingletonTypes(std::vector<const void*>& OutTypeIds) const;
    bool GetEntityComponentTypes(FEntity Entity, std::vector<const void*>& OutTypeIds) const;
    [[nodiscard]] bool GetComponentDescriptor(const void* TypeId, FComponentTypeDesc& OutDesc) const noexcept;

    FEntity CreateEntity(FChunkGroupId ChunkGroup,
        std::span<const FComponentTypeDesc> Types,
        std::span<const void* const> InitialData);

    [[nodiscard]] bool ApplyBatch(std::span<const FEcsEntityEdit> Edits, std::span<FEntity> OutEntities) noexcept;

    bool DestroyEntity(FEntity Entity);
    [[nodiscard]] bool IsAlive(FEntity Entity) const noexcept;
    void Clear();

    bool AddComponent(FEntity Entity, const FComponentTypeDesc& Desc, const void* Data);
    bool RemoveComponent(FEntity Entity, const void* TypeId);
    [[nodiscard]] bool HasComponent(FEntity Entity, const void* TypeId) const noexcept;
    [[nodiscard]] void* GetComponent(FEntity Entity, const void* TypeId) noexcept;
    [[nodiscard]] const void* GetComponentConst(FEntity Entity, const void* TypeId) const noexcept;

    bool SetEntityChunkGroup(FEntity Entity, FChunkGroupId ChunkGroup);
    [[nodiscard]] FChunkGroupId GetEntityChunkGroup(FEntity Entity) const noexcept;
    void SetChunkGroupActive(FChunkGroupId ChunkGroup, bool bActive);
    [[nodiscard]] bool IsChunkGroupActive(FChunkGroupId ChunkGroup) const noexcept;
    std::size_t DestroyChunkGroup(FChunkGroupId ChunkGroup);
    [[nodiscard]] std::size_t GetChunkGroupEntityCount(FChunkGroupId ChunkGroup) const noexcept;

    bool SetSingleton(const FComponentTypeDesc& Desc, const void* Data);
    bool RemoveSingleton(const void* TypeId);
    [[nodiscard]] bool HasSingleton(const void* TypeId) const noexcept;
    [[nodiscard]] void* GetSingleton(const void* TypeId) noexcept;
    [[nodiscard]] const void* GetSingletonConst(const void* TypeId) const noexcept;

    std::size_t ReadLifecycleEvents(std::uint64_t& InOutCursor,
        std::vector<FEcsLifecycleEvent>& OutEvents,
        const void* FilterComponentTypeId,
        bool* OutOverflowed) const;

    [[nodiscard]] std::uint64_t GetLifecycleEventSequence() const noexcept
    {
        return LifecycleRing.GetLatestSequence();
    }

    void QueryChunks(const FEntityQueryDesc& Desc, std::vector<FEntityChunkView>& OutChunks);
    void QueryChunksConst(const FEntityQueryDesc& Desc, std::vector<FEntityChunkView>& OutChunks) const;

    [[nodiscard]] std::uint64_t GetCurrentFrame() const noexcept { return CurrentFrame; }
    [[nodiscard]] std::uint64_t GetVisibilityVersion() const noexcept { return VisibilityVersion; }
    [[nodiscard]] std::uint64_t GetWriteVersion() const noexcept { return WriteVersion; }
    [[nodiscard]] std::uint64_t GetComponentWriteVersion() const noexcept { return ComponentWriteVersion; }
    void BeginFrame(std::uint64_t FrameNumber) noexcept { CurrentFrame = FrameNumber; }

    static void* GetColumnDataStatic(const void* ChunkHandle, const void* TypeId, std::uint32_t Mask) noexcept;

private:
    struct FEditBatch;

    struct FChunkHandleInfo
    {
        const FArchetype* Archetype = nullptr;
        FChunk*           Chunk     = nullptr;
    };

    [[nodiscard]] FArchetype* GetOrCreateArchetype(const std::vector<const void*>& SortedTypes);
    [[nodiscard]] bool AllocateRow(FArchetype& Arch, FChunkGroupId Group,
        std::size_t& OutChunkIdx, std::uint32_t& OutRow);
    void RemoveRowSwapBack(FArchetype& Arch, std::size_t ChunkIdx, std::uint32_t Row) noexcept;
    void EmitEntityDestroyEvents(const FArchetype& Arch, FEntity Entity, FChunkGroupId Group) noexcept;
    void MatchArchetypes(const FEntityQueryDesc& Desc, std::vector<std::uint32_t>& OutIds) const;

    std::unordered_map<const void*, FComponentRecord> Components;
    std::vector<std::unique_ptr<FArchetype>>          Archetypes;
    std::uint32_t                                     CurrentGeneration = 0;
    std::vector<FEntitySlot>                          EntitySlots;
    std::vector<std::uint32_t>                        FreeEntityIndices;
    std::unordered_set<FChunkGroupId>                 InactiveGroups;
    // Pointers to mapped values survive rehash. Querying a token must not register
    // a placeholder with a fake component size or alignment.
    std::unordered_map<const void*, std::uint8_t>     LedgerTokens;
    std::unordered_map<const void*, FSingletonEntry>  Singletons;
    FLifecycleEventRing                               LifecycleRing;

    std::size_t   LiveEntityCount = 0;
    std::size_t   TotalChunkCount = 0;
    std::uint64_t CurrentFrame    = 1;
    // Zero remains the unobserved cursor, even in an empty world.
    std::uint64_t WriteVersion    = 1;
    std::uint64_t ComponentWriteVersion = 1;
    std::uint64_t MarkColumns() noexcept { return ComponentWriteVersion = ++WriteVersion; }
    std::uint64_t VisibilityVersion = 0;
};

} // namespace Maho::EcsDetail
