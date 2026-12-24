// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Generic, multi-instance Archetype + 16 KB SoA Chunk ECS contract (`ECS` logical module),
///        enhanced with Chunk-level Partition Groups (`FPartitionGroupId`) for O(Chunk) open-world
///        streaming activation, deactivation (freeze without memory churn), and bulk unloading.
///
/// Red lines:
///   - 100% generic mechanism: zero business components, zero math/scene/asset/RHI coupling.
///   - Service access uses `TServiceLease<IECSService>` (R1-10 module-level borrowing).
///   - Integrates with `Runtime/Async` (`FTaskSystem`, `FWorkerPool`, `TypeToken<T>()`).
///   - Structural changes are frame-boundary operations (run only after `FTaskSystem::Wait()`).
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Runtime/Async/Access.h>
#include <Runtime/Async/TypeToken.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief Bytes per SoA chunk (16 KB cache-friendly block).
inline constexpr std::size_t KChunkBytes = 16384;

/// @brief Chunk alignment (one 64 B cache line).
inline constexpr std::size_t KChunkAlignment = 64;

/// @brief Maximum component columns per archetype.
inline constexpr std::size_t KMaxArchetypeComponents = 32;

/// @brief Chunk partition group identifier (0 = global / roaming / always-active group).
///        Non-zero IDs bind chunks to a streaming cell or sub-scene for O(Chunk) bulk operations.
using FPartitionGroupId = std::uint64_t;
inline constexpr FPartitionGroupId KGlobalPartitionGroup = 0;

/// @brief Generational entity handle (`Generation == 0` is invalid).
struct FEntity
{
    std::uint32_t Index      = 0;
    std::uint32_t Generation = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
    [[nodiscard]] constexpr bool operator==(const FEntity&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FEntity&) const noexcept = default;
};

inline constexpr FEntity KInvalidEntity{};

/// @brief Concept for ECS components (trivially copyable POD; empty tag structs are valid).
template <typename T>
concept CComponent = std::is_trivially_copyable_v<T>
    && !std::is_reference_v<T>
    && !std::is_const_v<T>
    && !std::is_volatile_v<T>
    && !std::is_same_v<T, FEntity>;

/// @brief Cross-DLL component descriptor (pure value ABI).
struct FComponentTypeDesc
{
    const void*      TypeId    = nullptr;
    std::uint32_t    Size      = 0;
    std::uint32_t    Alignment = 1;
    std::string_view Name;
};

template <CComponent T>
[[nodiscard]] constexpr FComponentTypeDesc MakeComponentDesc() noexcept
{
    constexpr bool bIsTag = std::is_empty_v<T>;
    return FComponentTypeDesc{
        TypeToken<T>(),
        bIsTag ? 0u : static_cast<std::uint32_t>(sizeof(T)),
        bIsTag ? 1u : static_cast<std::uint32_t>(alignof(T)),
        TypeSpelling<T>()
    };
}

/// @brief Raw SoA view of one matched 16 KB chunk.
struct FEntityChunkView
{
    const void*       ChunkHandle    = nullptr;
    const FEntity*    Entities       = nullptr;
    std::uint32_t     EntityCount    = 0;
    std::uint32_t     ArchetypeId    = 0;
    FPartitionGroupId PartitionGroup = KGlobalPartitionGroup;
    bool              bActive        = true;

    void* (*GetColumnDataFn)(const void* ChunkHandle, const void* TypeId) noexcept = nullptr;

    [[nodiscard]] std::size_t Count() const noexcept { return EntityCount; }

    [[nodiscard]] std::span<const FEntity> GetEntities() const noexcept
    {
        return std::span<const FEntity>(Entities, EntityCount);
    }

    template <CComponent T>
    [[nodiscard]] TReadSpan<T> ReadColumn() const noexcept
    {
        static_assert(!std::is_empty_v<T>,
            "Tag components have no column data; filter with WithAll<T>() instead");
        const auto* Ptr = (GetColumnDataFn != nullptr)
            ? static_cast<const T*>(GetColumnDataFn(ChunkHandle, TypeToken<T>()))
            : nullptr;
        return TReadSpan<T>(std::span<const T>(Ptr, (Ptr != nullptr) ? EntityCount : 0u));
    }

    template <CComponent T>
    [[nodiscard]] TWriteSpan<T> WriteColumn() const noexcept
    {
        static_assert(!std::is_empty_v<T>,
            "Tag components have no column data; filter with WithAll<T>() instead");
        auto* Ptr = (GetColumnDataFn != nullptr)
            ? static_cast<T*>(GetColumnDataFn(ChunkHandle, TypeToken<T>()))
            : nullptr;
        return TWriteSpan<T>(std::span<T>(Ptr, (Ptr != nullptr) ? EntityCount : 0u));
    }
};

struct FChangeFilterDesc
{
    const void*   TypeId     = nullptr;
    std::uint64_t SinceFrame = 0;
};

struct FEntityQueryDesc
{
    std::span<const void* const>       WithAll;
    std::span<const void* const>       WithNone;
    std::span<const void* const>       WithAny;
    std::span<const FChangeFilterDesc> ChangedFilters;
    std::span<const void* const>       WriteTypes;
    bool                               bFilterPartitionGroup = false;
    FPartitionGroupId                  PartitionGroup        = KGlobalPartitionGroup;
    bool                               bIncludeInactive      = false;
};

class IECSRegistry;
class FEntityQueryBuilder;
class FEntityCommandBuffer;

/// @brief Independent Archetype SoA data container owned by `IECSService`.
class IECSRegistry
{
public:
    virtual ~IECSRegistry() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

    // ── Component registration & ledger tokens ────────────────────────────────────────────────

    virtual bool RegisterComponentRaw(const FComponentTypeDesc& Desc) = 0;
    [[nodiscard]] virtual std::uint8_t* GetOrCreateComponentLedgerTokenRaw(const void* TypeId) = 0;

    [[nodiscard]] virtual std::size_t GetRegisteredComponentCount() const noexcept = 0;
    [[nodiscard]] virtual std::size_t GetArchetypeCount() const noexcept = 0;
    [[nodiscard]] virtual std::size_t GetChunkCount() const noexcept = 0;

    // ── Entity & component structural operations (frame boundary only) ────────────────────────

    virtual FEntity CreateEntityInPartitionRaw(FPartitionGroupId PartitionGroup,
        std::span<const FComponentTypeDesc> Types,
        std::span<const void* const> InitialData) = 0;

    virtual bool DestroyEntity(FEntity Entity) = 0;
    [[nodiscard]] virtual bool IsAlive(FEntity Entity) const noexcept = 0;
    [[nodiscard]] virtual std::size_t GetEntityCount() const noexcept = 0;
    virtual void Clear() = 0;

    virtual bool AddComponentRaw(FEntity Entity, const FComponentTypeDesc& Desc, const void* Data) = 0;
    virtual bool RemoveComponentRaw(FEntity Entity, const void* TypeId) = 0;
    [[nodiscard]] virtual bool HasComponentRaw(FEntity Entity, const void* TypeId) const noexcept = 0;
    [[nodiscard]] virtual void* GetComponentRaw(FEntity Entity, const void* TypeId, bool bMarkWritten) noexcept = 0;
    [[nodiscard]] virtual const void* GetComponentConstRaw(FEntity Entity, const void* TypeId) const noexcept = 0;

    // ── Chunk-level Partition Group operations (O(Chunk) open-world streaming) ────────────────

    /// @brief Moves an entity to another partition group (e.g. cell-scoped -> global roaming).
    virtual bool SetEntityPartitionGroup(FEntity Entity, FPartitionGroupId PartitionGroup) = 0;

    [[nodiscard]] virtual FPartitionGroupId GetEntityPartitionGroup(FEntity Entity) const noexcept = 0;

    /// @brief Toggles chunk-level active state for an entire partition group without moving bytes.
    ///        Default queries skip inactive partition groups; `WithInactive()` still sees them.
    virtual void SetPartitionGroupActive(FPartitionGroupId PartitionGroup, bool bActive) = 0;

    [[nodiscard]] virtual bool IsPartitionGroupActive(FPartitionGroupId PartitionGroup) const noexcept = 0;

    /// @brief Bulk-destroys every entity & chunk belonging to `PartitionGroup` in O(ChunkCount).
    /// @return Number of entities destroyed.
    virtual std::size_t DestroyPartitionGroup(FPartitionGroupId PartitionGroup) = 0;

    /// @brief Number of live entities currently stored in `PartitionGroup`.
    [[nodiscard]] virtual std::size_t GetPartitionGroupEntityCount(FPartitionGroupId PartitionGroup) const noexcept = 0;

    // ── Queries, change clock & ECB playback ──────────────────────────────────────────────────

    virtual void QueryChunksRaw(const FEntityQueryDesc& Desc,
        std::vector<FEntityChunkView>& OutChunks) = 0;

    [[nodiscard]] virtual std::uint64_t GetCurrentFrame() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t GetWriteVersion() const noexcept = 0;
    virtual void BeginFrame(std::uint64_t FrameNumber) = 0;

    virtual void Playback(FEntityCommandBuffer& Buffer) = 0;

    // ── Inline typed convenience wrappers ─────────────────────────────────────────────────────

    template <CComponent T>
    bool RegisterComponent()
    {
        return RegisterComponentRaw(MakeComponentDesc<T>());
    }

    template <CComponent T>
    [[nodiscard]] std::uint8_t* GetComponentLedgerToken()
    {
        return GetOrCreateComponentLedgerTokenRaw(TypeToken<T>());
    }

    [[nodiscard]] FEntity CreateEntity()
    {
        return CreateEntityInPartitionRaw(KGlobalPartitionGroup, {}, {});
    }

    template <CComponent... Ts>
    [[nodiscard]] FEntity CreateEntity(const Ts&... Values)
    {
        return CreateEntityInPartition(KGlobalPartitionGroup, Values...);
    }

    [[nodiscard]] FEntity CreateEntityInPartition(FPartitionGroupId PartitionGroup)
    {
        return CreateEntityInPartitionRaw(PartitionGroup, {}, {});
    }

    template <CComponent... Ts>
    [[nodiscard]] FEntity CreateEntityInPartition(FPartitionGroupId PartitionGroup, const Ts&... Values)
    {
        const std::array<FComponentTypeDesc, sizeof...(Ts)> Descs{ MakeComponentDesc<Ts>()... };
        const std::array<const void*, sizeof...(Ts)>        Data{ MakeInitialDataPointer(Values)... };
        return CreateEntityInPartitionRaw(PartitionGroup, Descs, Data);
    }

    template <CComponent T>
    bool AddComponent(FEntity Entity, const T& Value)
    {
        return AddComponentRaw(Entity, MakeComponentDesc<T>(), static_cast<const void*>(&Value));
    }

    template <CComponent T>
    bool AddTag(FEntity Entity)
    {
        static_assert(std::is_empty_v<T>, "AddTag<T> requires an empty (tag) component struct");
        return AddComponentRaw(Entity, MakeComponentDesc<T>(), nullptr);
    }

    template <CComponent T>
    bool RemoveComponent(FEntity Entity)
    {
        return RemoveComponentRaw(Entity, TypeToken<T>());
    }

    template <CComponent T>
    [[nodiscard]] bool HasComponent(FEntity Entity) const noexcept
    {
        return HasComponentRaw(Entity, TypeToken<T>());
    }

    template <CComponent T>
    [[nodiscard]] T* GetComponent(FEntity Entity) noexcept
    {
        static_assert(!std::is_empty_v<T>, "Tag components have no data; use HasComponent<T>()");
        return static_cast<T*>(GetComponentRaw(Entity, TypeToken<T>(), true));
    }

    template <CComponent T>
    [[nodiscard]] const T* GetComponent(FEntity Entity) const noexcept
    {
        static_assert(!std::is_empty_v<T>, "Tag components have no data; use HasComponent<T>()");
        return static_cast<const T*>(GetComponentConstRaw(Entity, TypeToken<T>()));
    }

    [[nodiscard]] FEntityQueryBuilder Query();

private:
    template <CComponent T>
    [[nodiscard]] static const void* MakeInitialDataPointer(const T& Value) noexcept
    {
        return std::is_empty_v<T> ? nullptr : static_cast<const void*>(&Value);
    }
};

/// @brief Multi-instance ECS container factory service (logical module `"ECS"`).
///
/// Thread safety: `CreateRegistry` / `DestroyRegistry` / `GetRegistryCount` are thread-safe.
/// Individual `IECSRegistry` instances follow the frame-boundary / parallel-query contract.
/// During module stop (`RequestStop`), `CreateRegistry` returns `nullptr` while existing registries
/// remain usable until their consumers release their `TServiceLease<IECSService>`.
class IECSService
{
public:
    virtual ~IECSService() = default;

    [[nodiscard]] virtual IECSRegistry* CreateRegistry(std::string_view Name = {}) = 0;
    virtual bool DestroyRegistry(IECSRegistry* Registry) = 0;
    [[nodiscard]] virtual std::size_t GetRegistryCount() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<IECSService> GetECSService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IECSService>();
}

} // namespace Maho

#include <ECS/EntityCommandBuffer.h>
#include <ECS/EntityQuery.h>
