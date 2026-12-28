// Copyright (c) 2026 Maho Engine contributors.
#include <Core/Module/ServiceRegistry.h>
#include <ECS/IECS.h>
#include <ECS/IECSRegistryFactory.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

namespace
{
using namespace Maho;

#define REQUIRE(Expr) do { if (!(Expr)) { std::fprintf(stderr, "ECS batch %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

struct FHealth { int Value; };
struct FLocal { int Value; };
struct FVisible {};
struct FNewTag {};
struct alignas(KChunkAlignment) FBigA { std::byte Bytes[KChunkBytes / 2]; };
struct alignas(KChunkAlignment) FBigB { std::byte Bytes[KChunkBytes / 2]; };

template <CComponent T>
FEcsComponentWrite Value(const T& Data)
{
    return {MakeComponentDesc<T>(), std::as_bytes(std::span(&Data, 1))};
}

bool MixedEdits(IECSRegistry& R)
{
    const auto A = R.CreateEntityInPartition(7, FHealth{10}, FLocal{20}, FVisible{});
    const auto B = R.CreateEntityInPartition(7, FHealth{30}, FLocal{40});
    const auto C = R.CreateEntity(FHealth{50}, FLocal{60});
    const auto D = R.CreateEntity(FHealth{70}, FLocal{80});
    const auto E = R.CreateEntity(FHealth{90});
    REQUIRE(A.IsValid() && B.IsValid() && C.IsValid() && D.IsValid() && E.IsValid());
    R.SetPartitionGroupActive(7, false);
    const auto Visibility = R.GetVisibilityVersion();
    const auto Before = R.GetComponentWriteVersion();
    auto Cursor = R.GetLifecycleEventSequence();

    const auto* OldC = R.GetComponentConst<FHealth>(C);
    const auto* OldD = R.GetComponentConst<FHealth>(D);
    const auto* OldE = R.GetComponentConst<FHealth>(E);
    REQUIRE(OldC && OldD && OldE);
    const void* Unset[] = {TypeToken<FVisible>()};
    const FEcsComponentWrite Set[] = {{MakeComponentDesc<FVisible>(), {}}};
    const FEcsComponentWrite FromC[] = {Value(*OldC)};
    const FEcsComponentWrite FromD[] = {Value(*OldD)};
    const FEcsComponentWrite FromE[] = {Value(*OldE)};
    // Swap archetypes in an inactive group, swap live columns in place, read
    // from a destroyed entity and create both an empty and a populated row.
    const FEcsEntityEdit Edits[] = {
        {E, {}, {}, true}, {A, FromE, Unset}, {B, Set}, {C, FromD}, {D, FromC},
        {{}, FromC, {}, false, 7}, {}
    };
    FEntity Out[std::size(Edits)]{};
    REQUIRE(R.ApplyBatchRaw(Edits, Out));
    REQUIRE(Out[0] == KInvalidEntity && !R.IsAlive(E));
    REQUIRE(Out[1] == A && Out[2] == B && Out[3] == C && Out[4] == D);
    REQUIRE(R.IsAlive(Out[5]) && R.IsAlive(Out[6]) && !R.HasComponent<FHealth>(Out[6]));
    REQUIRE(R.GetEntityCount() == 6 && R.GetVisibilityVersion() == Visibility);
    REQUIRE(R.GetEntityPartitionGroup(A) == 7 && R.GetEntityPartitionGroup(B) == 7);
    REQUIRE(R.GetEntityPartitionGroup(Out[5]) == 7 && !R.IsPartitionGroupActive(7));
    REQUIRE(!R.HasComponent<FVisible>(A) && R.HasComponent<FVisible>(B));
    const auto CheckValues = [&](FEntity Target, int Health, int Local)
    {
        const auto* H = R.GetComponentConst<FHealth>(Target);
        const auto* L = R.GetComponentConst<FLocal>(Target);
        return H && L && H->Value == Health && L->Value == Local;
    };
    REQUIRE(CheckValues(A, 90, 20) && CheckValues(B, 30, 40));
    REQUIRE(CheckValues(C, 70, 60) && CheckValues(D, 50, 80));
    const auto* Copied = R.GetComponentConst<FHealth>(Out[5]);
    REQUIRE(Copied && Copied->Value == 50);
    REQUIRE(R.Query().WithChangedSinceVersion<FHealth>(Before).Count() == 2);
    REQUIRE(R.Query().WithChangedSinceVersion<FLocal>(Before).Count() == 0);
    REQUIRE(R.Query().WithChangedSinceVersion<FVisible>(Before).WithInactive().Count() == 1);

    std::vector<FEcsLifecycleEvent> Events;
    REQUIRE(R.ReadLifecycleEvents(Cursor, Events) == 3);
    REQUIRE(Events[0].Entity == E && Events[0].ComponentTypeId == TypeToken<FHealth>());
    REQUIRE(Events[1].Entity == E && Events[1].EventType == EEcsLifecycleEventType::EntityDestroyed);
    REQUIRE(Events[2].Entity == A && Events[2].ComponentTypeId == TypeToken<FVisible>() && Events[2].ChunkGroup == 7);
    const auto After = R.GetWriteVersion();
    const FEcsEntityEdit NoChange[] = {{A}};
    REQUIRE(R.ApplyBatchRaw({}, {}) && R.ApplyBatchRaw(NoChange, std::span(Out, 1)));
    REQUIRE(Out[0] == A && R.GetWriteVersion() == After && R.GetLifecycleEventSequence() == Cursor);
    const FEcsEntityEdit Create[] = {{}};
    REQUIRE(R.ApplyBatchRaw(Create, std::span(Out, 1)));
    REQUIRE(Out[0].Index == E.Index && Out[0].Generation != E.Generation && !R.IsAlive(E));
    return true;
}

bool RejectAtomically(IECSRegistry& R, FEntity Foreign)
{
    const auto A = R.CreateEntity(FHealth{11});
    const auto B = R.CreateEntity(FLocal{22});
    const auto C = R.CreateEntity(FHealth{33});
    const auto Stale = R.CreateEntity();
    REQUIRE(A.IsValid() && B.IsValid() && C.IsValid() && R.DestroyEntity(Stale));
    const auto Before = R.GetWriteVersion();
    const auto Cursor = R.GetLifecycleEventSequence();
    const auto Registered = R.GetRegisteredComponentCount();
    const auto Layouts = R.GetArchetypeCount();
    const auto Chunks = R.GetChunkCount();
    const auto* Original = R.GetComponentConst<FHealth>(A);
    const FHealth Health{111};
    const FEcsComponentWrite Patch[] = {Value(Health)};
    const FEcsComponentWrite New[] = {{MakeComponentDesc<FNewTag>(), {}}};
    const void* RemoveLocal[] = {TypeToken<FLocal>()};
    const auto Reject = [&](FEcsEntityEdit Tail)
    {
        // A write in place, a move to a new layout, a pending tombstone and an
        // append into a partially occupied chunk must all remain invisible.
        const FEcsEntityEdit Edits[] = {{A, Patch}, {B, New, RemoveLocal}, {C, {}, {}, true}, {{}, Patch}, Tail};
        std::array<FEntity, std::size(Edits)> Out;
        Out.fill(Stale);
        REQUIRE(!R.ApplyBatchRaw(Edits, Out));
        REQUIRE(std::all_of(Out.begin(), Out.end(), [Stale](FEntity E) { return E == Stale; }));
        REQUIRE(R.GetEntityCount() == 3 && R.GetWriteVersion() == Before && R.GetLifecycleEventSequence() == Cursor);
        REQUIRE(R.GetRegisteredComponentCount() == Registered && R.GetArchetypeCount() == Layouts);
        REQUIRE(R.GetChunkCount() == Chunks && R.IsAlive(C) && !R.IsAlive(Stale));
        REQUIRE(!R.IsComponentRegistered<FNewTag>() && !R.HasComponent<FNewTag>(B));
        REQUIRE(R.GetComponentConst<FHealth>(A) == Original && Original && Original->Value == 11);
        const auto* Local = R.GetComponentConst<FLocal>(B);
        const auto* Retained = R.GetComponentConst<FHealth>(C);
        REQUIRE(Local && Local->Value == 22 && Retained && Retained->Value == 33);
        return true;
    };
    REQUIRE(Reject({A, {}, {}, true}) && Reject({Stale}) && Reject({Foreign}) && Reject({{42, 0}}));
    REQUIRE(Reject({{}, {}, {}, true}) && Reject({{}, {}, RemoveLocal}));
    const FEcsComponentWrite Duplicate[] = {Patch[0], Patch[0]};
    REQUIRE(Reject({{}, Duplicate}));
    FEcsComponentWrite Bad = Patch[0];
    Bad.Bytes = Bad.Bytes.first(1);
    REQUIRE(Reject({{}, std::span(&Bad, 1)}));
    Bad = Patch[0];
    Bad.Desc.Alignment = 1;
    REQUIRE(Reject({{}, std::span(&Bad, 1)}));
    Bad.Desc.TypeId = nullptr;
    REQUIRE(Reject({{}, std::span(&Bad, 1)}));
    Bad = Patch[0];
    Bad.Desc.TypeId = TypeToken<FNewTag>();
    REQUIRE(Reject({{}, std::span(&Bad, 1)}));
    static const FBigA BigA{};
    static const FBigB BigB{};
    const FEcsComponentWrite Oversize[] = {Value(BigA), Value(BigB)};
    REQUIRE(Reject({{}, Oversize}));
    REQUIRE(!R.IsComponentRegistered<FBigA>() && !R.IsComponentRegistered<FBigB>());

    const void* RemoveHealth[] = {TypeToken<FHealth>(), TypeToken<FHealth>()};
    const FEcsEntityEdit Invalid[] = {
        {A, Patch, std::span(RemoveHealth, 1)}, {A, {}, RemoveHealth}, {A, {}, RemoveLocal},
        {A, Patch, {}, true}, {A, {}, {}, false, 7}
    };
    FEntity Out = B;
    for (const auto& Edit : Invalid)
    {
        REQUIRE(!R.ApplyBatchRaw(std::span(&Edit, 1), std::span(&Out, 1)) && Out == B);
    }
    const FEcsEntityEdit Retry[] = {{{}, Patch}};
    REQUIRE(!R.ApplyBatchRaw(Retry, {}) && R.GetWriteVersion() == Before && R.GetLifecycleEventSequence() == Cursor);
    REQUIRE(R.ApplyBatchRaw(Retry, std::span(&Out, 1)) && Out.Index == Stale.Index && Out.Generation != Stale.Generation);
    const auto* Applied = R.GetComponentConst<FHealth>(Out);
    REQUIRE(Applied && Applied->Value == 111 && R.GetChunkCount() == Chunks);
    return true;
}

bool ComponentLimit(IECSRegistry& R)
{
    constexpr auto Limit = KMaxArchetypeComponents;
    static constexpr char Tokens[Limit + 1]{};
    FEcsComponentWrite Tags[Limit + 1]{};
    for (std::size_t I = 0; I <= Limit; ++I) { Tags[I].Desc = {&Tokens[I], 0, 1, "Tag"}; }
    const auto Registered = R.GetRegisteredComponentCount();
    FEntity Out[1]{};
    const FEcsEntityEdit TooMany[] = {{{}, Tags}};
    REQUIRE(!R.ApplyBatchRaw(TooMany, Out) && R.GetRegisteredComponentCount() == Registered);
    const FEcsEntityEdit Full[] = {{{}, std::span(Tags).first(Limit)}};
    REQUIRE(R.ApplyBatchRaw(Full, Out) && R.IsAlive(Out[0]));
    const auto Target = Out[0];
    const auto Before = R.GetWriteVersion();
    const auto Cursor = R.GetLifecycleEventSequence();
    const auto Add = std::span(Tags).last(1);
    const FEcsEntityEdit Overflow[] = {{Target, Add}};
    REQUIRE(!R.ApplyBatchRaw(Overflow, Out) && !R.IsComponentRegisteredRaw(&Tokens[Limit]));
    REQUIRE(R.GetWriteVersion() == Before && R.GetLifecycleEventSequence() == Cursor);
    const void* Drop[] = {&Tokens[0]};
    const FEcsEntityEdit Replace[] = {{Target, Add, Drop}};
    REQUIRE(R.ApplyBatchRaw(Replace, Out) && Out[0] == Target);
    REQUIRE(!R.HasComponentRaw(Target, &Tokens[0]) && R.HasComponentRaw(Target, &Tokens[Limit]));
    REQUIRE(R.GetLifecycleEventSequence() == Cursor + 1);
    return true;
}

bool ManyRows(IECSRegistry& R)
{
    constexpr std::size_t Count = 12000;
    std::vector<FLocal> Values(Count);
    std::vector<std::array<FEcsComponentWrite, 2>> Data(Count);
    std::vector<FEcsEntityEdit> Edits(Count);
    std::vector<FEntity> Entities(Count), Out(Count);
    const FEcsComponentWrite Tag{MakeComponentDesc<FVisible>(), {}};
    for (std::size_t I = 0; I < Count; ++I)
    {
        Values[I].Value = static_cast<int>(I);
        Data[I] = {Value(Values[I]), Tag};
        Edits[I] = {{}, std::span(Data[I]).first(1 + I % 2), {}, false, I % 3};
    }
    REQUIRE(R.ApplyBatchRaw(Edits, Entities) && R.GetEntityCount() == Count);
    const auto InitialChunks = R.GetChunkCount();
    const void* Unset[] = {TypeToken<FVisible>()};
    for (std::size_t I = 0; I < Count; ++I)
    {
        if (I % 5 == 0) { Edits[I] = {Entities[I], {}, {}, true}; }
        else if (I % 2 == 0) { Edits[I] = {Entities[I], std::span(&Tag, 1)}; }
        else { Edits[I] = {Entities[I], {}, Unset}; }
    }
    const auto Version = R.GetWriteVersion();
    const auto Cursor = R.GetLifecycleEventSequence();
    const auto Last = Edits.back();
    const void* Missing[] = {TypeToken<FHealth>()};
    Edits.back().RemoveTypes = Missing;
    REQUIRE(!R.ApplyBatchRaw(Edits, Out) && R.GetChunkCount() == InitialChunks);
    REQUIRE(R.GetEntityCount() == Count && R.GetWriteVersion() == Version && R.GetLifecycleEventSequence() == Cursor);
    Edits.back() = Last;
    REQUIRE(R.ApplyBatchRaw(Edits, Out) && R.GetEntityCount() == Count * 4 / 5);
    for (std::size_t I = 0; I < Count; ++I)
    {
        if (I % 5 == 0)
        {
            REQUIRE(!R.IsAlive(Entities[I]) && Out[I] == KInvalidEntity);
            continue;
        }
        REQUIRE(Out[I] == Entities[I] && R.IsAlive(Out[I]) && R.GetEntityPartitionGroup(Out[I]) == I % 3);
        REQUIRE(R.HasComponent<FVisible>(Out[I]) == (I % 2 == 0));
        const auto* Local = R.GetComponentConst<FLocal>(Out[I]);
        REQUIRE(Local && Local->Value == static_cast<int>(I));
    }
    REQUIRE(R.DestroyPartitionGroup(1) == Count * 4 / 15);
    for (std::size_t I = 0; I < Count; ++I)
    {
        if (I % 3 == 1 || I % 5 == 0) { continue; }
        REQUIRE(R.DestroyEntity(Entities[I]));
    }
    REQUIRE(R.GetChunkCount() == 0 && R.GetEntityCount() == 0);
    // Reuse free indices from multiple groups and from the preceding batch.
    std::fill(Edits.begin(), Edits.end(), FEcsEntityEdit{});
    REQUIRE(R.ApplyBatchRaw(Edits, Out));
    for (std::size_t I = 0; I < Count; ++I)
    {
        REQUIRE(!R.IsAlive(Entities[I]) && R.IsAlive(Out[I]));
    }
    return true;
}

struct FBatchHost final : FEngineBase
{
    int OnRun() override
    {
        auto Factory = GetService<IECSRegistryFactory>();
        if (!Factory) { return 1; }
        auto* Foreign = Factory->CreateRegistry("Foreign");
        auto* Registry = Factory->CreateRegistry("Batch");
        bool Passed = Foreign && Registry;
        if (Passed)
        {
            const FEntity Other = Foreign->CreateEntity();
            Passed = Other.IsValid() && RejectAtomically(*Registry, Other);
            Registry->Clear();
            Passed = Passed && MixedEdits(*Registry);
            Registry->Clear();
            Passed = Passed && ComponentLimit(*Registry);
            Registry->Clear();
            Passed = Passed && ManyRows(*Registry);
        }
        if (Registry && !Factory->DestroyRegistry(Registry)) { Passed = false; }
        if (Foreign && !Factory->DestroyRegistry(Foreign)) { Passed = false; }
        return Passed && !Factory->GetRegistryCount() ? 0 : 1;
    }
};
} // namespace

MAHO_IMPLEMENT_ENGINE(FBatchHost)
