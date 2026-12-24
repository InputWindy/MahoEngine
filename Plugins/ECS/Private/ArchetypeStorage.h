// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Private Archetype + 16 KB 64 B-aligned SoA chunk engine with Chunk Partition Groups.
#pragma once

#include <ECS/IECS.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Maho::Detail
{

inline constexpr std::uint32_t KNoArchetype = 0xFFFFFFFFu;

struct FChunkHeader
{
    std::uint32_t     Count          = 0;
    std::uint32_t     Capacity       = 0;
    const void*       Owner          = nullptr; ///< const FArchetype*
    FPartitionGroupId PartitionGroup = KGlobalPartitionGroup;
    std::array<std::uint64_t, KMaxArchetypeComponents> LastWriteFrames{};
};

struct alignas(KChunkAlignment) FChunk
{
    std::byte Storage[KChunkBytes];

    [[nodiscard]] FChunkHeader* Header() noexcept
    {
        return reinterpret_cast<FChunkHeader*>(Storage);
    }

    [[nodiscard]] const FChunkHeader* Header() const noexcept
    {
        return reinterpret_cast<const FChunkHeader*>(Storage);
    }
};

static_assert(sizeof(FChunk) == KChunkBytes, "Chunk must be exactly 16 KB");
static_assert(alignof(FChunk) == KChunkAlignment, "Chunk must be 64 B aligned");

struct FArchetype
{
    std::uint32_t              Id = 0;
    std::vector<const void*>   Types;
    std::vector<std::uint32_t> Sizes;
    std::vector<std::uint32_t> Alignments;
    std::vector<std::uint32_t> ColumnOffsets;
    std::uint32_t              Capacity       = 0;
    std::uint32_t              EntitiesOffset = 0;

    std::vector<std::unique_ptr<FChunk>> Chunks;

    std::unordered_map<const void*, std::uint32_t> AddEdges;
    std::unordered_map<const void*, std::uint32_t> RemoveEdges;
};

struct FComponentRecord
{
    std::uint32_t                 Size              = 0;
    std::uint32_t                 Alignment         = 1;
    bool                          bLayoutRegistered = false;
    std::string_view              Name;
    std::unique_ptr<std::uint8_t> LedgerToken;
};

struct FEntityLocation
{
    std::uint32_t     Generation     = 1;
    std::uint32_t     ArchetypeId    = KNoArchetype;
    std::uint32_t     ChunkIndex     = 0;
    std::uint32_t     RowIndex       = 0;
    FPartitionGroupId PartitionGroup = KGlobalPartitionGroup;
    bool              bAlive         = false;
};

class FArchetypeStorage
{
public:
    FArchetypeStorage();
    ~FArchetypeStorage();

    bool          RegisterComponent(const FComponentTypeDesc& Desc);
    std::uint8_t* GetOrCreateLedgerToken(const void* TypeId);

    [[nodiscard]] std::size_t GetRegisteredComponentCount() const noexcept { return Components.size(); }
    [[nodiscard]] std::size_t GetArchetypeCount() const noexcept { return Archetypes.size(); }
    [[nodiscard]] std::size_t GetChunkCount() const noexcept;

    FEntity CreateEntity(FPartitionGroupId PartitionGroup,
        std::span<const FComponentTypeDesc> Types,
        std::span<const void* const> InitialData);
    bool    DestroyEntity(FEntity Entity);

    [[nodiscard]] bool        IsAlive(FEntity Entity) const noexcept;
    [[nodiscard]] std::size_t GetEntityCount() const noexcept { return LiveEntityCount; }
    void                      Clear();

    bool AddComponent(FEntity Entity, const FComponentTypeDesc& Desc, const void* Data);
    bool RemoveComponent(FEntity Entity, const void* TypeId);
    [[nodiscard]] bool        HasComponent(FEntity Entity, const void* TypeId) const noexcept;
    [[nodiscard]] void*       GetComponent(FEntity Entity, const void* TypeId, bool bMarkWritten) noexcept;
    [[nodiscard]] const void* GetComponentConst(FEntity Entity, const void* TypeId) const noexcept;

    // ── Chunk Partition Group operations ──────────────────────────────────────────────────────

    bool SetEntityPartitionGroup(FEntity Entity, FPartitionGroupId PartitionGroup);
    [[nodiscard]] FPartitionGroupId GetEntityPartitionGroup(FEntity Entity) const noexcept;
    void SetPartitionGroupActive(FPartitionGroupId PartitionGroup, bool bActive);
    [[nodiscard]] bool IsPartitionGroupActive(FPartitionGroupId PartitionGroup) const noexcept;
    std::size_t DestroyPartitionGroup(FPartitionGroupId PartitionGroup);
    [[nodiscard]] std::size_t GetPartitionGroupEntityCount(FPartitionGroupId PartitionGroup) const noexcept;

    // ── Queries & write clock ─────────────────────────────────────────────────────────────────

    void QueryChunks(const FEntityQueryDesc& Desc, std::vector<FEntityChunkView>& OutChunks);

    [[nodiscard]] std::uint64_t GetWriteVersion() const noexcept { return WriteVersion; }
    void SetWriteVersion(std::uint64_t FrameNumber) noexcept
    {
        WriteVersion = (FrameNumber == 0) ? 1u : FrameNumber;
    }

private:
    struct FSignatureHash
    {
        std::size_t operator()(const std::vector<const void*>& Signature) const noexcept;
    };

    struct FQueryKey
    {
        std::vector<const void*> WithAll;
        std::vector<const void*> WithNone;
        std::vector<const void*> WithAny;

        bool operator==(const FQueryKey&) const noexcept = default;
    };

    struct FQueryKeyHash
    {
        std::size_t operator()(const FQueryKey& Key) const noexcept;
    };

    static bool ComputeLayout(std::uint32_t Capacity, const std::vector<std::uint32_t>& Sizes,
        const std::vector<std::uint32_t>& Alignments, std::vector<std::uint32_t>& OutColumnOffsets,
        std::uint32_t& OutEntitiesOffset, std::size_t& OutTotalBytes);

    static std::uint32_t ComputeCapacity(const std::vector<std::uint32_t>& Sizes,
        const std::vector<std::uint32_t>& Alignments);

    static void* GetColumnDataCallback(const void* ChunkHandle, const void* TypeId) noexcept;
    static std::size_t FindTypeIndex(const FArchetype& Archetype, const void* TypeId) noexcept;

    std::uint32_t GetOrCreateArchetype(const std::vector<const void*>& SortedTypes);
    std::uint32_t AllocateRow(FArchetype& Archetype, FPartitionGroupId PartitionGroup,
        std::uint32_t& OutChunkIndex);
    void          SwapRemoveRow(FArchetype& Archetype, std::uint32_t ChunkIndex, std::uint32_t RowIndex);
    void          MigrateEntity(FEntity Entity, std::uint32_t TargetArchetypeId,
        FPartitionGroupId TargetGroup, const void* AddedTypeId, const void* AddedData);
    void          InvalidateQueryCache();

    static bool ArchetypeMatches(const FArchetype& Archetype, const FQueryKey& Key) noexcept;

    std::unordered_map<const void*, FComponentRecord>                   Components;
    std::vector<std::unique_ptr<FArchetype>>                            Archetypes;
    std::unordered_map<std::vector<const void*>, std::uint32_t, FSignatureHash> SignatureToArchetype;
    std::unordered_map<FQueryKey, std::vector<std::uint32_t>, FQueryKeyHash>    QueryCache;

    std::vector<FEntityLocation>          EntitySlots;
    std::vector<std::uint32_t>            FreeSlots;
    std::unordered_set<FPartitionGroupId> InactivePartitionGroups;

    std::size_t   LiveEntityCount = 0;
    std::uint64_t WriteVersion    = 1;
};

} // namespace Maho::Detail
