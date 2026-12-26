// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Generic, multi-instance Archetype + 16 KB SoA Chunk ECS contract (`ECS` logical module),
///        serving as the shared entity-instance data foundation for all parallel Gameplay mechanisms.
///
/// Key v2 foundation guarantees:
///   - 100% generic mechanism: zero business components, zero Scene/SpatialAccel/WorldPartition/RHI coupling.
///   - Raw 16 KB SoA chunks allocated via `FMemory::Malloc/Free` (R1-11).
///   - Generic Chunk Groups (`FChunkGroupId`) for O(Chunk) bulk activation, deactivation, and unloading.
///   - Per-registry World Singletons (`SetSingleton<T> / GetSingleton<T>`) with automatic LedgerTokens.
///   - Multi-consumer Entity Destruction & Component Removal Event Streams (Tombstones) so parallel
///     mechanisms (SpatialAccel, Physics, Navigation, AI, Audio) automatically reclaim external handles.
///   - Explicit concurrency & stop-period contract documented on `IECSService` and `IECSRegistry`.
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

inline constexpr std::size_t KChunkBytes             = 16384;
inline constexpr std::size_t KChunkAlignment         = 64;
inline constexpr std::size_t KMaxArchetypeComponents = 32;

using FChunkGroupId = std::uint64_t;
inline constexpr FChunkGroupId KGlobalChunkGroup = 0;

using FPartitionGroupId = FChunkGroupId;
inline constexpr FPartitionGroupId KGlobalPartitionGroup = KGlobalChunkGroup;

/// Runtime identity within the loaded ECS implementation. Registries draw distinct
/// generations from a shared 32-bit sequence. Never persist handles across module reloads
/// or generation wraparound. Use stable application GUIDs for saved world references.
struct FEntity
{
    std::uint32_t Index      = 0;
    std::uint32_t Generation = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
    [[nodiscard]] constexpr bool operator==(const FEntity&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FEntity&) const noexcept = default;
    [[nodiscard]] constexpr bool operator<(const FEntity& Rhs) const noexcept
    {
        return (Index != Rhs.Index) ? (Index < Rhs.Index) : (Generation < Rhs.Generation);
    }

    [[nodiscard]] constexpr std::uint64_t Pack() const noexcept
    {
        return (static_cast<std::uint64_t>(Generation) << 32) | static_cast<std::uint64_t>(Index);
    }

    [[nodiscard]] static constexpr FEntity Unpack(std::uint64_t Packed) noexcept
    {
        return FEntity{
            static_cast<std::uint32_t>(Packed & 0xFFFFFFFFull),
            static_cast<std::uint32_t>(Packed >> 32)
        };
    }
};

inline constexpr FEntity KInvalidEntity{};

struct FEntityHasher
{
    [[nodiscard]] std::size_t operator()(FEntity E) const noexcept
    {
        std::uint64_t X = E.Pack();
        X ^= X >> 30; X *= 0xBF58476D1CE4E5B9ull;
        X ^= X >> 27; X *= 0x94D049BB133111EBull;
        X ^= X >> 31;
        return static_cast<std::size_t>(X);
    }
};

template <typename T>
concept CComponent = std::is_trivially_copyable_v<T>
    && !std::is_reference_v<T>
    && !std::is_const_v<T>
    && !std::is_volatile_v<T>
    && !std::is_same_v<T, FEntity>;

struct FComponentTypeDesc
{
    const void*      TypeId    = nullptr;
    std::uint32_t    Size      = 0;
    std::uint32_t    Alignment = 1;
    std::string_view Name;
};

/// @brief Read-only summary of one ECS Archetype for runtime introspection.
struct FArchetypeInspectInfo
{
    std::uint32_t            ArchetypeId    = 0;
    std::uint32_t            ChunkCapacity  = 0;
    std::size_t              ChunkCount     = 0;
    std::size_t              EntityCount    = 0;
    std::vector<const void*> ComponentTypes;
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

enum class EEcsLifecycleEventType : std::uint8_t
{
    EntityDestroyed  = 0,
    ComponentRemoved = 1,
};

struct FEcsLifecycleEvent
{
    std::uint64_t          Sequence        = 0;
    EEcsLifecycleEventType EventType       = EEcsLifecycleEventType::EntityDestroyed;
    FEntity                Entity{};
    const void*            ComponentTypeId = nullptr;
    FChunkGroupId          ChunkGroup      = KGlobalChunkGroup;
};

struct FEntityChunkView
{
    const void*    ChunkHandle    = nullptr;
    const FEntity* Entities       = nullptr;
    std::uint32_t  EntityCount    = 0;
    std::uint32_t  ArchetypeId    = 0;
    FChunkGroupId  PartitionGroup = KGlobalChunkGroup;
    bool           bActive        = true;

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
    const void*   TypeId       = nullptr;
    std::uint64_t SinceFrame   = 0;
    /// @brief When `true`, compares `SinceFrame` against the monotonic chunk `LastWriteVersions`
    ///        instead of `CurrentFrame` (handles mutations between ticks or multiple syncs in the same frame).
    bool          bUseVersion  = false;
};

struct FEntityQueryDesc
{
    std::span<const void* const>       WithAll;
    std::span<const void* const>       WithNone;
    std::span<const void* const>       WithAny;
    std::span<const FChangeFilterDesc> ChangedFilters;
    std::span<const void* const>       WriteTypes;
    bool                               bFilterPartitionGroup = false;
    FChunkGroupId                      PartitionGroup        = KGlobalChunkGroup;
    bool                               bIncludeInactive      = false;
};

class IECSRegistry;
class FEntityQueryBuilder;
class FEntityCommandBuffer;

class IECSRegistry
{
public:
    virtual ~IECSRegistry() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

    virtual bool RegisterComponentRaw(const FComponentTypeDesc& Desc) = 0;
    [[nodiscard]] virtual bool IsComponentRegisteredRaw(const void* TypeId) const noexcept = 0;
    [[nodiscard]] virtual std::string_view GetComponentNameRaw(const void* TypeId) const noexcept = 0;
    [[nodiscard]] virtual std::uint8_t* GetOrCreateComponentLedgerTokenRaw(const void* TypeId) = 0;

    [[nodiscard]] virtual std::size_t GetRegisteredComponentCount() const noexcept = 0;
    [[nodiscard]] virtual std::size_t GetArchetypeCount() const noexcept = 0;
    [[nodiscard]] virtual std::size_t GetChunkCount() const noexcept = 0;

    // ── Read-only introspection (for diagnostics / Agent inspection) ──────────────────────────

    virtual void EnumerateRegisteredComponents(std::vector<FComponentTypeDesc>& OutDescs) const = 0;
    virtual void EnumerateArchetypes(std::vector<FArchetypeInspectInfo>& OutArchetypes) const = 0;
    virtual void EnumerateSingletonTypes(std::vector<const void*>& OutTypeIds) const = 0;
    virtual bool GetEntityComponentTypes(FEntity Entity, std::vector<const void*>& OutTypeIds) const = 0;
    [[nodiscard]] virtual bool GetComponentDescriptorRaw(const void* TypeId, FComponentTypeDesc& OutDesc) const noexcept = 0;

    virtual FEntity CreateEntityInPartitionRaw(FChunkGroupId ChunkGroup,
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

    virtual bool SetEntityPartitionGroup(FEntity Entity, FChunkGroupId ChunkGroup) = 0;
    [[nodiscard]] virtual FChunkGroupId GetEntityPartitionGroup(FEntity Entity) const noexcept = 0;
    virtual void SetPartitionGroupActive(FChunkGroupId ChunkGroup, bool bActive) = 0;
    [[nodiscard]] virtual bool IsPartitionGroupActive(FChunkGroupId ChunkGroup) const noexcept = 0;
    virtual std::size_t DestroyPartitionGroup(FChunkGroupId ChunkGroup) = 0;
    [[nodiscard]] virtual std::size_t GetPartitionGroupEntityCount(FChunkGroupId ChunkGroup) const noexcept = 0;

    virtual bool SetSingletonRaw(const FComponentTypeDesc& Desc, const void* Data) = 0;
    virtual bool RemoveSingletonRaw(const void* TypeId) = 0;
    [[nodiscard]] virtual bool HasSingletonRaw(const void* TypeId) const noexcept = 0;
    [[nodiscard]] virtual void* GetSingletonRaw(const void* TypeId) noexcept = 0;
    [[nodiscard]] virtual const void* GetSingletonConstRaw(const void* TypeId) const noexcept = 0;

    virtual std::size_t ReadLifecycleEvents(std::uint64_t& InOutCursor,
        std::vector<FEcsLifecycleEvent>& OutEvents,
        const void* FilterComponentTypeId = nullptr,
        bool* OutOverflowed = nullptr) const = 0;

    [[nodiscard]] virtual std::uint64_t GetLifecycleEventSequence() const noexcept = 0;

    virtual void QueryChunksRaw(const FEntityQueryDesc& Desc,
        std::vector<FEntityChunkView>& OutChunks) = 0;

    virtual void QueryChunksConstRaw(const FEntityQueryDesc& Desc,
        std::vector<FEntityChunkView>& OutChunks) const = 0;

    [[nodiscard]] virtual std::uint64_t GetCurrentFrame() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t GetWriteVersion() const noexcept = 0;
    virtual void BeginFrame(std::uint64_t FrameNumber) = 0;

    virtual void Playback(FEntityCommandBuffer& Buffer) = 0;

    template <CComponent T>
    bool RegisterComponent() { return RegisterComponentRaw(MakeComponentDesc<T>()); }

    template <CComponent T>
    [[nodiscard]] bool IsComponentRegistered() const noexcept { return IsComponentRegisteredRaw(TypeToken<T>()); }

    template <CComponent T>
    [[nodiscard]] std::uint8_t* GetComponentLedgerToken() { return GetOrCreateComponentLedgerTokenRaw(TypeToken<T>()); }

    [[nodiscard]] FEntity CreateEntity() { return CreateEntityInPartitionRaw(KGlobalChunkGroup, {}, {}); }

    template <CComponent... Ts>
    [[nodiscard]] FEntity CreateEntity(const Ts&... Values) { return CreateEntityInPartition(KGlobalChunkGroup, Values...); }

    [[nodiscard]] FEntity CreateEntityInPartition(FChunkGroupId ChunkGroup)
    {
        return CreateEntityInPartitionRaw(ChunkGroup, {}, {});
    }

    template <CComponent... Ts>
    [[nodiscard]] FEntity CreateEntityInPartition(FChunkGroupId ChunkGroup, const Ts&... Values)
    {
        const std::array<FComponentTypeDesc, sizeof...(Ts)> Descs{ MakeComponentDesc<Ts>()... };
        const std::array<const void*, sizeof...(Ts)>        Data{ MakeInitialDataPointer(Values)... };
        return CreateEntityInPartitionRaw(ChunkGroup, Descs, Data);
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
    bool RemoveComponent(FEntity Entity) { return RemoveComponentRaw(Entity, TypeToken<T>()); }

    template <CComponent T>
    [[nodiscard]] bool HasComponent(FEntity Entity) const noexcept { return HasComponentRaw(Entity, TypeToken<T>()); }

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

    template <CComponent T>
    [[nodiscard]] const T* GetComponentConst(FEntity Entity) const noexcept
    {
        static_assert(!std::is_empty_v<T>, "Tag components have no data; use HasComponent<T>()");
        return static_cast<const T*>(GetComponentConstRaw(Entity, TypeToken<T>()));
    }

    template <CComponent T>
    bool SetSingleton(const T& Value)
    {
        static_assert(!std::is_empty_v<T>, "Singletons must carry data");
        return SetSingletonRaw(MakeComponentDesc<T>(), static_cast<const void*>(&Value));
    }

    template <CComponent T>
    bool RemoveSingleton() { return RemoveSingletonRaw(TypeToken<T>()); }

    template <CComponent T>
    [[nodiscard]] bool HasSingleton() const noexcept { return HasSingletonRaw(TypeToken<T>()); }

    template <CComponent T>
    [[nodiscard]] T* GetSingleton() noexcept
    {
        static_assert(!std::is_empty_v<T>, "Singletons must carry data");
        return static_cast<T*>(GetSingletonRaw(TypeToken<T>()));
    }

    template <CComponent T>
    [[nodiscard]] const T* GetSingleton() const noexcept
    {
        static_assert(!std::is_empty_v<T>, "Singletons must carry data");
        return static_cast<const T*>(GetSingletonConstRaw(TypeToken<T>()));
    }

    template <CComponent T>
    std::size_t ReadComponentRemovals(std::uint64_t& InOutCursor,
        std::vector<FEcsLifecycleEvent>& OutEvents,
        bool* OutOverflowed = nullptr) const
    {
        return ReadLifecycleEvents(InOutCursor, OutEvents, TypeToken<T>(), OutOverflowed);
    }

    [[nodiscard]] FEntityQueryBuilder Query();
    [[nodiscard]] FEntityQueryBuilder Query() const;

private:
    template <CComponent T>
    [[nodiscard]] static const void* MakeInitialDataPointer(const T& Value) noexcept
    {
        return std::is_empty_v<T> ? nullptr : static_cast<const void*>(&Value);
    }
};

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
