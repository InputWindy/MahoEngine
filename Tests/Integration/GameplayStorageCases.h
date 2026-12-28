// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ECS/IECS.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>

#define MAHO_STORAGE_CASE(Expr) do { if (!(Expr)) { std::fprintf(stderr, "Storage %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

inline bool TestGameplayStorageCases(Maho::IECSRegistry& Registry)
{
    using namespace Maho;
    MAHO_STORAGE_CASE(Registry.GetEntityCount() == 0);

    struct FValue { int Number = 0; };
    struct FMarker {};
    const auto Matches = [&](FEntity E, FChunkGroupId Group, int Number)
    {
        const auto* Value = Registry.GetComponentConst<FValue>(E);
        return Value && Value->Number == Number && Registry.GetEntityPartitionGroup(E) == Group;
    };

    // Moving a sole occupant appends the destination chunk then relocates that same
    // chunk over the old one. The moved entity must retain the post-compaction index.
    const auto Solo = Registry.CreateEntityInPartition(1, FValue{11});
    MAHO_STORAGE_CASE(Solo.IsValid());
    for (int I = 0; I < 64; ++I)
    {
        const auto Group = I % 2 == 0 ? 2u : 1u;
        MAHO_STORAGE_CASE(Registry.SetEntityPartitionGroup(Solo, Group));
        MAHO_STORAGE_CASE(Matches(Solo, Group, 11) && Registry.GetChunkCount() == 1);
    }

    // Existing partially filled destination, then removal from a non-final row.
    const auto Peer = Registry.CreateEntityInPartition(2, FValue{22});
    MAHO_STORAGE_CASE(Peer.IsValid() && Registry.SetEntityPartitionGroup(Solo, 2));
    MAHO_STORAGE_CASE(Matches(Solo, 2, 11) && Matches(Peer, 2, 22));
    MAHO_STORAGE_CASE(Registry.SetEntityPartitionGroup(Peer, 3));
    MAHO_STORAGE_CASE(Matches(Solo, 2, 11) && Matches(Peer, 3, 22));

    // Changing archetype also compacts the old chunk list. Preserve the unrelated row.
    MAHO_STORAGE_CASE(Registry.AddTag<FMarker>(Solo));
    MAHO_STORAGE_CASE(Matches(Solo, 2, 11) && Matches(Peer, 3, 22));
    MAHO_STORAGE_CASE(Registry.RemoveComponent<FMarker>(Solo));
    MAHO_STORAGE_CASE(Matches(Solo, 2, 11) && Matches(Peer, 3, 22));
    Registry.SetPartitionGroupActive(3, false);
    const auto Version = Registry.GetVisibilityVersion();
    MAHO_STORAGE_CASE(Registry.SetEntityPartitionGroup(Solo, 3));
    MAHO_STORAGE_CASE(Registry.GetVisibilityVersion() > Version);
    MAHO_STORAGE_CASE(Registry.Query().WithAll<FValue>().Count() == 0);
    MAHO_STORAGE_CASE(Registry.Query().WithAll<FValue>().WithInactive().Count() == 2);
    Registry.SetPartitionGroupActive(3, true);
    MAHO_STORAGE_CASE(Matches(Solo, 3, 11) && Matches(Peer, 3, 22));
    MAHO_STORAGE_CASE(Registry.DestroyPartitionGroup(3) == 2);

    // A zero-byte component still participates in same-frame changed queries when
    // joining a chunk that was already present before the previous synchronization.
    const auto TagCount = [&](std::uint64_t Since)
    {
        return Registry.Query().WithPartitionGroup(KGlobalChunkGroup).WithChangedSinceVersion<FMarker>(Since).Count();
    };
    MAHO_STORAGE_CASE(Registry.CreateEntity(FMarker{}).IsValid());
    const auto Columns = Registry.GetComponentWriteVersion();
    const auto Global = Registry.GetWriteVersion();
    MAHO_STORAGE_CASE(Registry.SetSingleton(FValue{12}) && Registry.RemoveSingleton<FValue>());
    MAHO_STORAGE_CASE(Registry.GetWriteVersion() > Global && Registry.GetComponentWriteVersion() == Columns);
    auto Since = Registry.GetWriteVersion();
    MAHO_STORAGE_CASE(Registry.CreateEntity(FMarker{}).IsValid() && TagCount(Since) == 2);
    MAHO_STORAGE_CASE(Registry.GetComponentWriteVersion() > Since);
    const auto Empty = Registry.CreateEntity();
    Since = Registry.GetWriteVersion();
    MAHO_STORAGE_CASE(Registry.AddTag<FMarker>(Empty) && TagCount(Since) == 3);
    const auto Extra = Registry.CreateEntity(FMarker{}, FValue{31});
    Since = Registry.GetWriteVersion();
    MAHO_STORAGE_CASE(Registry.RemoveComponent<FValue>(Extra) && TagCount(Since) == 4);
    const auto Remote = Registry.CreateEntityInPartition(17, FMarker{});
    Since = Registry.GetWriteVersion();
    MAHO_STORAGE_CASE(Registry.SetEntityPartitionGroup(Remote, KGlobalChunkGroup) && TagCount(Since) == 5);
    MAHO_STORAGE_CASE(Registry.DestroyPartitionGroup(KGlobalChunkGroup) == 5);

    struct alignas(KChunkAlignment) FLeft { std::byte Data[KChunkBytes / 2]{}; };
    struct alignas(KChunkAlignment) FRight { std::byte Data[KChunkBytes / 2]{}; };
    struct alignas(KChunkAlignment) FFits { std::byte Data[KChunkBytes / 2 - KChunkAlignment]{}; };
    auto Invalid = MakeComponentDesc<FLeft>();
    Invalid.Alignment = 0;
    MAHO_STORAGE_CASE(!Registry.RegisterComponentRaw(Invalid));
    Invalid.Alignment = 3;
    MAHO_STORAGE_CASE(!Registry.RegisterComponentRaw(Invalid));
    Invalid.Alignment = KChunkAlignment;
    --Invalid.Size;
    MAHO_STORAGE_CASE(!Registry.RegisterComponentRaw(Invalid) && !Registry.IsComponentRegistered<FLeft>());

    FLeft Left{};
    Left.Data[0] = std::byte{31};
    Left.Data[sizeof(Left.Data) - 1] = std::byte{17};
    const auto Existing = Registry.CreateEntity(Left);
    MAHO_STORAGE_CASE(Existing.IsValid());
    Since = Registry.GetWriteVersion();
    const auto Layouts = Registry.GetArchetypeCount();
    const auto Sequence = Registry.GetLifecycleEventSequence();
    // Two individually legal values would displace the internal chunk header.
    MAHO_STORAGE_CASE(!Registry.CreateEntity(Left, FRight{}).IsValid());
    MAHO_STORAGE_CASE(!Registry.AddComponent(Existing, FRight{}));
    MAHO_STORAGE_CASE(!Registry.HasComponent<FRight>(Existing));

    // The raw sizes fit, but the first column needs extra padding for 64-byte alignment.
    // Use ordered addresses from the same array to keep column order deterministic.
    static constexpr char Tokens[2]{};
    const FComponentTypeDesc Padded[]{{Tokens, 8192, 64, "First"}, {Tokens + 1, 8136, 8, "Second"}};
    MAHO_STORAGE_CASE(!Registry.CreateEntityInPartitionRaw(6, Padded, {}).IsValid());
    MAHO_STORAGE_CASE(Registry.GetArchetypeCount() == Layouts && Registry.GetWriteVersion() == Since);
    MAHO_STORAGE_CASE(Registry.GetLifecycleEventSequence() == Sequence);
    MAHO_STORAGE_CASE(Registry.GetEntityCount() == 1 && Registry.GetChunkCount() == 1);
    auto* Retained = Registry.GetComponentConst<FLeft>(Existing);
    MAHO_STORAGE_CASE(Retained && Retained->Data[0] == std::byte{31}
        && Retained->Data[sizeof(Left.Data) - 1] == std::byte{17});

    // Two aligned columns ending exactly at the chunk boundary are valid.
    MAHO_STORAGE_CASE(Registry.AddComponent(Existing, FFits{}));
    const auto Other = Registry.CreateEntity(Left, FFits{});
    MAHO_STORAGE_CASE(Other.IsValid() && Registry.GetChunkCount() == 2);
    MAHO_STORAGE_CASE(Registry.DestroyEntity(Existing));
    const auto* Last = Registry.GetComponentConst<FFits>(Other);
    Retained = Registry.GetComponentConst<FLeft>(Other);
    MAHO_STORAGE_CASE(Last && reinterpret_cast<std::uintptr_t>(Last) % KChunkAlignment == 0);
    MAHO_STORAGE_CASE(Retained && Retained->Data[sizeof(Left.Data) - 1] == std::byte{17});
    MAHO_STORAGE_CASE(Registry.DestroyEntity(Other));

    // Repeated slot reuse must not revive either the oldest or the most recent
    // handle. A rejected stale destroy cannot affect its live successor.
    auto Previous = Other;
    for (int I = 0; I < 4096; ++I)
    {
        const auto Current = Registry.CreateEntity(FValue{I});
        MAHO_STORAGE_CASE(Current.IsValid() && Current.Index == Other.Index);
        MAHO_STORAGE_CASE(Current.Generation > Previous.Generation);
        MAHO_STORAGE_CASE(!Registry.IsAlive(Other) && !Registry.DestroyEntity(Previous));
        MAHO_STORAGE_CASE(Matches(Current, KGlobalChunkGroup, I) && Registry.DestroyEntity(Current));
        Previous = Current;
    }
    return Registry.GetEntityCount() == 0 && Registry.GetChunkCount() == 0;
}

#undef MAHO_STORAGE_CASE
